/*
 * Call, continuation, intrinsic-sink, and row-extern expansion for the trace
 * compiler's template walker, invoked by trace/expand.c.
 *
 * Emits pre/post-call finalizer and frame-validity guards, tracks pending
 * owned SSA values across intrinsic sinks, and guarantees that every unfollowed
 * edge after a Python-running or finalizer-draining call exits through a
 * concrete continuation snapshot. Span ops live in expand_spans.c and core
 * operand/case walking lives in expand.c.
 */

#include "Python.h"
#include "pycore_ceval.h"           // _PY_EVAL_LOOP_SWITCH_BIT
#include "pycore_dict.h"
#include "pycore_finalizer_queue.h" // _PY_FINALIZERS_PENDING_BIT
#include "pycore_interpframe.h"     // _PyFrame_NumSlotsForCodeObject()
#include "pycore_pyhash.h"          // _Py_HashPointerInline()
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_typeobject.h"      // _Py_PRIMARY_SUPERS_DEPTH
#include "pycore_unicodeobject.h"   // _Py_COMPACT_ASCII_OBJECT
#include "jit_intrinsic_emit.h"
#include "jit_intrinsics.h"
#include "jit_trace.h"           // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING

#define PYJIT_ALLOW_TRACE_BUILD_IMPL 1
#include "build_impl.h"

/* The most blocks of a template that a continuation walks */
#define MAX_CONT_BLOCKS 512

/* What a continuation reads: the template values used on its paths and
   not defined on them.  known: the values that the word's operands fix
   (word_consts()), which settle a branch on one. */
typedef struct {
    compiler *c;
    uint8_t used[_PyJIT_TPL_MAX_VALUES];
    uint8_t defined[_PyJIT_TPL_MAX_VALUES];
    uint8_t seen[MAX_CONT_BLOCKS];
    uint8_t known[_PyJIT_TPL_MAX_VALUES];
    int64_t kval[_PyJIT_TPL_MAX_VALUES];
    /* The exit binds an edge's second payload word itself (RETURNED
       with the call's out slot) */
    uint8_t second;
} cont_walk;

/* The value of template argument a if the word fixes it, in *out */
static int
static_arg(const cont_walk *w, const _PyJitTplArg *a, int64_t *out)
{
    switch (a->kind) {
        case _PyJIT_TPLARG_CONST:
            *out = w->c->consts[a->index];
            return 1;
        case _PyJIT_TPLARG_IMM:
            *out = (int64_t)w->c->w.opd[a->index];
            return 1;
        case _PyJIT_TPLARG_VALUE:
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
    const _PyJitTpl *t = w->c->w.tpl;
    for (int changed = 1, round = 0; changed && round < t->nvalues + 1; round++) {
        changed = 0;
        for (int bi = 0; bi < t->nblocks; bi++) {
            const _PyJitTplBlock *b = TPL_BLOCK(t, bi);
            for (int i = 0; i < b->nops; i++) {
                const _PyJitTplOp *op = TPL_OP(t, b->ops + i);
                int64_t x, y, out;
                if (op->code != _PyJIT_TPL_OP || op->nargs != 2 ||
                    op->dst == _PyJIT_TPL_NO_VALUE || w->known[op->dst] ||
                    !static_arg(w, TPL_ARG(t, op, 0), &x) ||
                    !static_arg(w, TPL_ARG(t, op, 1), &y) ||
                    !_PyJitFold_Builtin(op->op, x, y, &out)) {
                    continue;
                }
                w->known[op->dst] = 1;
                w->kval[op->dst] = out;
                changed = 1;
            }
        }
        for (int bi = 0; bi < t->nblocks; bi++) {
            const _PyJitTplBlock *b = TPL_BLOCK(t, bi);
            for (int p = 0; p < b->nparams; p++) {
                int v = TPL_PARAM(t, b, p);
                if (w->known[v]) {
                    continue;
                }
                int n = 0, same = 1;
                int64_t first = 0;
                for (int from = 0; from < t->nblocks && same; from++) {
                    const _PyJitTplBlock *fb = TPL_BLOCK(t, from);
                    const _PyJitTplOp *term = TPL_OP(t, fb->ops + fb->nops - 1);
                    int nedges = term->code == _PyJIT_TPL_BRANCH ? 2
                               : term->code == _PyJIT_TPL_CASES ? term->flags
                               : term->code == _PyJIT_TPL_GOTO ? 1 : 0;
                    for (int j = 0; j < nedges && same; j++) {
                        const _PyJitTplEdge *e = TPL_EDGE(t, term->aux + j);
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
cont_use(cont_walk *w, const _PyJitTplArg *a)
{
    if (a->kind == _PyJIT_TPLARG_VALUE) {
        w->used[a->index] = 1;
    }
}

static int cont_block(cont_walk *w, int block, int first);

static int
cont_edge(cont_walk *w, int edge)
{
    const _PyJitTpl *t = w->c->w.tpl;
    const _PyJitTplEdge *e = TPL_EDGE(t, edge);
    if (e->block == _PyJIT_TPL_NO_BLOCK) {
        if (e->implicit) {
            return 0;       // allocation failure in the generic arm: not taken here
        }
        return refuse(w->c, "a continuation reaches the generic arm");
    }
    for (int i = 0; i < e->nargs; i++) {
        cont_use(w, TPL_EDGE_ARG(t, e, i));
    }
    const _PyJitTplBlock *b = TPL_BLOCK(t, e->block);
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
    const _PyJitTpl *t = w->c->w.tpl;
    const _PyJitTplBlock *b = TPL_BLOCK(t, block);
    for (int i = first; i < b->nops; i++) {
        const _PyJitTplOp *op = TPL_OP(t, b->ops + i);
        switch (op->code) {
            case _PyJIT_TPL_UNSUPPORTED:
                return refuse(w->c, "a continuation reaches: %s", _PyJit_TplStrings[op->aux]);
            case _PyJIT_TPL_MISS:
                return refuse(w->c, "a continuation reaches the generic arm");
            case _PyJIT_TPL_CHECK:
                return refuse(w->c, "a continuation reaches a check (a restart after "
                              "the word's effects)");
            case _PyJIT_TPL_EXIT:
                if (op->aux == 2) {
                    return refuse(w->c, "a continuation reaches %s", _PyJit_TplStrings[op->flags]);
                }
                break;
            case _PyJIT_TPL_OP:
            case _PyJIT_TPL_CASES:
                if (!_PyTraceEval_CanRunRow(op)) {
                    return refuse(w->c, "a continuation reaches %s, which the evaluation "
                                  "mode cannot run", _PyJit_Ops[op->op].name);
                }
                break;
        }
        for (int j = 0; j < op->nargs; j++) {
            cont_use(w, TPL_ARG(t, op, j));
        }
        if (op->dst != _PyJIT_TPL_NO_VALUE) {
            w->defined[op->dst] = 1;
        }
        int status = 0;
        switch (op->code) {
            case _PyJIT_TPL_BRANCH: {
                int64_t cond;
                if (static_arg(w, TPL_ARG(t, op, 0), &cond)) {
                    return cont_edge(w, op->aux + (cond ? 0 : 1));
                }
                status = cont_edge(w, op->aux) < 0 || cont_edge(w, op->aux + 1) < 0 ? -1 : 0;
                return status;
            }
            case _PyJIT_TPL_CASES:
                for (int j = 0; j < op->flags && status == 0; j++) {
                    status = cont_edge(w, op->aux + j);
                }
                return status;
            case _PyJIT_TPL_GOTO:
                return cont_edge(w, op->aux);
            case _PyJIT_TPL_EXIT:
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
        const _PyJitTplEdge *e = TPL_EDGE(c->w.tpl, first + i);
        if (i != chosen && e->block != _PyJIT_TPL_NO_BLOCK &&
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
    const _PyJitTpl *t = c->w.tpl;
    ptrdiff_t tidx = t - _PyJit_Templates;
    if (tidx < 0 || tidx >= _PyJIT_TPL_NTEMPLATES) {
        /* A continuation names its template by index in _PyJit_Templates. */
        (void)refuse(c, "a continuation in an unknown template");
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
        const _PyJitTplOp *o = TPL_OP(t, TPL_BLOCK(t, block)->ops + op);
        w.second = _PyTraceExpand_SecondUnfollowed(c, o->aux, o->flags, ncase);
    }
    word_consts(&w);
    int status = 0;
    if (start == _PyTRACE_CONT_AT) {
        status = cont_block(&w, block, op);
    }
    else {
        const _PyJitTplOp *o = TPL_OP(t, TPL_BLOCK(t, block)->ops + op);
        for (int j = 0; j < o->flags && status == 0; j++) {
            if ((start == _PyTRACE_CONT_CASE) == (j == ncase)) {
                status = cont_edge(&w, o->aux + j);
            }
        }
    }
    if (status < 0) {
        return _PyJIT_NO_SNAP;
    }
    _PyTraceContValue values[_PyJIT_TPL_MAX_VALUES];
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
    uint32_t snap_word = (c->w.returned && !c->w.return_delivered)
        ? _PyTraceState_ReturnedLFrame(c)->call_word
        : c->w.entry->word;
    uint16_t snap = _PyTraceState_SnapshotOf(c, _PyJIT_SNAP_AT, snap_word, 0);
    if (failed(c)) {
        return _PyJIT_NO_SNAP;
    }
    _PyTraceCont cont = {
        .handler = (uint16_t)(ROP_FIRST_HANDLER + (t - _PyJit_Templates)),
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
        c, _PyJitB_thread_Load(c->thread, _PyJIT_NO_REF,
                               _PyJIT_FIELD_Thread_eval_breaker, -1),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    uint8_t rep = _PyJitIR_Span(c->ir).ins[breaker].rep;
    _PyJitRef bit = konst(c, rep,
                          _PY_FINALIZERS_PENDING_BIT | _PY_EVAL_LOOP_SWITCH_BIT);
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
    if (!_PyJitOp_EntersPythonDirectly(&_PyJit_Ops[row])) {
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
_PyTraceExpand_GuardExactType(compiler *c, _PyJitRef v, const PyTypeObject *type)
{
    int known = _PyJitFacts_Decide(_PyTraceEmit_Facts(c->em),
                                   _PyJIT_FACT_EXACT, type, v, _PyJitIR_NIns(c->ir));
    if (known == 1) {
        return 0;
    }
    if (known == 0) {
        return refuse(c, "operand fails required exact type %s", type->tp_name);
    }
    if (c->w.effect || _PyJitIR_Span(c->ir).ins[v].rep != _PyJIT_REP_WORD ||
        !_PyJitType_HasImmutableClass(type) ||
        (type->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0)
    {
        return 0;
    }
    if (_PyTraceExpand_KindGuard(c, v, _PyJIT_KIND_OBJECT,
                                 c->w.entry->word) < 0)
    {
        return -1;
    }
    _PyJitRef obj = emit_node(c, _PyJitB_val_AsObject(v),
                              _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                              _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef tp = emit_node(
        c, _PyJitB_obj_LoadField(obj, _PyJIT_NO_REF,
                                   _PyJIT_FIELD_Object_type, -1),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE,
        _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef want = konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)type);
    _PyJitRef eq = emit_node(c, _PyJitB_arith_Eq(tp, want),
                             _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                             _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, eq, 1, 0) < 0) {
        return -1;
    }
    return 0;
}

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
                                         info->requires[i].type, v, _PyJitIR_NIns(c->ir));
        if (known == 1) {
            continue;
        }
        if (known == 0) {
            return refuse(c, "%s's operand fails a fact it requires", info->name);
        }
        if (fact == _PyJIT_FACT_EXACT && info->requires[i].type != NULL) {
            if (_PyTraceExpand_GuardExactType(
                    c, v, (const PyTypeObject *)info->requires[i].type) < 0)
            {
                return -1;
            }
            continue;
        }
        int kind = fact == _PyJIT_FACT_INLINE_INT ? _PyJIT_KIND_INT
                   : fact == _PyJIT_FACT_INLINE_FLOAT ? _PyJIT_KIND_FLOAT
                   : fact == _PyJIT_FACT_TAGGED_INDEX ? _PyJIT_KIND_INDEX
                   : fact == _PyJIT_FACT_OBJECT ? _PyJIT_KIND_OBJECT : _PyJIT_KIND_ANY;
        if (kind == _PyJIT_KIND_ANY || c->w.effect) {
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
    _PyJitRef base = emit_node(c, _PyJitB_frame_SlotAddr(c->act.frame),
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
 * that _PyJitIR_VerifyPasses() proves (_PyTraceDep) */
int
_PyTraceExpand_Witness(compiler *c, const _PyJitTplOp *op, _PyJitRef r)
{
    int need = _PyJit_Ops[op->op].nwitness;
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (need == 0 || r == _PyJIT_NO_REF || (uint32_t)r + 1 != sp.n ||
        sp.ins[r].op != op->op) {
        /* No instruction of the row: nothing depends */
        return 0;
    }
    uint16_t index = (uint16_t)(op - TPL_OP(c->w.tpl, 0));
    int have = 0;
    for (int i = 0; i < c->w.tpl->nwitnesses; i++) {
        const _PyJitTplWitness *w = TPL_WITNESS(c->w.tpl, i);
        if (w->op != index) {
            continue;
        }
        _PyJitRef by = _PyJIT_NO_REF;
        if (w->by_case) {
            for (int j = c->w.ncase_refs - 1; j >= 0; j--) {
                if (c->w.case_ref_op[j] == w->by.index) {
                    by = c->w.case_ref_val[j];
                    break;
                }
            }
        }
        else {
            by = _PyTraceExpand_ArgRef(c, &w->by, _PyJIT_REP_BOOL);
        }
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

/* Deduplicate pre-effect trace.CStackOk checks within a single trace: the
 * trace's C stack pointer stays fixed for the whole trace, so one dominating
 * trace.CStackOk guard covers every subsequent C-call recursion check. */
static int
next_is_check_of(compiler *c, int dst)
{
    const _PyJitTpl *t = c->w.tpl;
    const _PyJitTplBlock *b = TPL_BLOCK(t, c->w.cur_block);
    if (c->w.cur_op + 1 >= b->nops) {
        return 0;
    }
    const _PyJitTplOp *next = TPL_OP(t, b->ops + c->w.cur_op + 1);
    if (next->code != _PyJIT_TPL_CHECK) {
        return 0;
    }
    const _PyJitTplArg *a = TPL_ARG(t, next, 0);
    return a->kind == _PyJIT_TPLARG_VALUE && a->index == dst;
}

/* Inline call-operand slot reads (frame.SelfOperand, frame.CallArg) and
 * deduplicate pre-effect trace.CStackOk checks within a single trace. */
static int
try_expand_call_op(compiler *c, const _PyJitTplOp *op,
                   const _PyJitRef *args, int n)
{
    if (op->dst == _PyJIT_TPL_NO_VALUE) {
        return 0;
    }
    if (op->op == _PyJIT_OP_val_NullBorrow && n == 0) {
        c->w.val[op->dst] = konst(c, _PyJIT_REP_WORD, 0);
        return failed(c) ? -1 : 1;
    }
    if (op->op == _PyJIT_OP_val_MaybeBorrow && n == 1) {
        c->w.val[op->dst] = args[0];
        return 1;
    }
    if (op->op == _PyJIT_OP_frame_SelfOperand && n == 2 &&
        args[0] == c->act.frame && is_const(c, args[1]) &&
        (uintptr_t)const_value(c, args[1]) == (uintptr_t)&c->act.words[c->w.entry->word] &&
        _PyIR_CallHasSelf(c->act.words[c->w.entry->word]))
    {
        int slot = _PyIR_CallOperand(&c->act.words[c->w.entry->word], 0);
        c->w.val[op->dst] = _PyTraceState_ReadSlot(c, slot, 0);
        return failed(c) ? -1 : 1;
    }
    if (op->op == _PyJIT_OP_frame_CallArg && n == 3 &&
        args[0] == c->act.frame && is_const(c, args[1]) &&
        (uintptr_t)const_value(c, args[1]) == (uintptr_t)&c->act.words[c->w.entry->word] &&
        is_const(c, args[2]))
    {
        int64_t idx = const_value(c, args[2]);
        const _PyIRWord *head = &c->act.words[c->w.entry->word];
        if (idx >= 0 && idx < (int64_t)IR_C(head[0])) {
            int slot = _PyIR_CallOperand(head, (int)idx);
            c->w.val[op->dst] = _PyTraceState_ReadSlot(c, slot, 0);
            return failed(c) ? -1 : 1;
        }
    }
    if (op->op != _PyJIT_OP_core_CStackOk || c->w.effect ||
        !next_is_check_of(c, op->dst))
    {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (c->cstack_guard_ins > 0 && c->cstack_guard_ins <= sp.n &&
        sp.ins[c->cstack_guard_ins - 1].op == _PyJIT_OP_core_CStackOk)
    {
        c->w.val[op->dst] = konst(c, _PyJIT_REP_BOOL, 1);
        return failed(c) ? -1 : 1;
    }
    _PyJitRef ok = emit_node(c, _PyJitB_core_CStackOk(),
                             _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF,
                             _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
        return -1;
    }
    sp = _PyJitIR_Span(c->ir);
    if (ok < sp.n && sp.ins[ok].op == _PyJIT_OP_core_CStackOk) {
        c->cstack_guard_ins = (uint32_t)ok + 1;
    }
    c->w.val[op->dst] = konst(c, _PyJIT_REP_BOOL, 1);
    return failed(c) ? -1 : 1;
}

int
_PyTraceExpand_Op(compiler *c, const _PyJitTplOp *op)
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
    int handled = try_expand_call_op(c, op, args, n);
    if (handled < 0) {
        return -1;
    }
    if (handled > 0) {
        return 0;
    }
    _PyJitRef r = _PyJIT_NO_REF;
    int ruled = _PyTraceState_FrameRule(c, op, args, n, imm, &r);
    if (ruled < 0) {
        return -1;
    }
    if (ruled) {
        if (op->dst != _PyJIT_TPL_NO_VALUE) {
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
            rep = n ? _PyJitIR_Span(c->ir).ins[args[0]].rep : _PyJIT_REP_I64;
        }
        /* The rules that read only the operands answer an impure op before
         * its preparation (a flush, a snapshot): a test its operands' facts
         * decide, the init field its allocator set */
        _PyJitIns probe = {
            .op = op->op, .rep = _PyJIT_REP_NONE, .nargs = (uint8_t)n,
            .snap = _PyJIT_NO_SNAP, .keeper = _PyJIT_NO_REF,
            .field = _PyJitOp_IsFieldOp(op->op) ? op->aux : 0, .imm = imm};
        if (_PyJit_Ops[op->op].pure && !_PyJitOp_IsFieldOp(op->op)) {
            if ((op->op == _PyJIT_OP_val_IsObject ||
                 op->op == _PyJIT_OP_val_IsUncounted) &&
                n >= 1 && !c->w.effect &&
                !_PyJitFacts_Has(_PyTraceEmit_Facts(c->em), args[0],
                                 _PyJIT_FACT_BIT(_PyJIT_FACT_PRESENT),
                                 _PyJitIR_NIns(c->ir)))
            {
                _PyJitRef pres = emit_pure(
                    c, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL,
                    _PyJIT_OWN_NONE, 0, 0, &args[0], 1);
                if (failed(c) || _PyTraceExpand_GuardWith(c, pres, 1, 0) < 0) {
                    return -1;
                }
            }
            _PyJitRef keeper;
            uint8_t own = _PyTraceExpand_OwnOf(c, op->dst, rep, &keeper);
            if (own == _PyJIT_OWN_BORROWED && n &&
                _PyJitIR_Span(c->ir).ins[args[0]].rep == _PyJIT_REP_PTR) {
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
            if (own == _PyJIT_OWN_BORROWED &&
                _PyJitOp_IsFieldOp(op->op) && _PyJitOp_IsLoad(op->op) &&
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
                snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE, c->w.entry->word);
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
    if (op->dst != _PyJIT_TPL_NO_VALUE) {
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
_PyTraceExpand_View(compiler *c, const _PyJitTplOp *op)
{
    _PyJitRef r = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, 0), _PyJIT_REP_WORD);
    if (r == _PyJIT_NO_REF) {
        return -1;
    }
    if (!is_vframe(r) && op->rep == _PyJIT_REP_PTR &&
        _PyJitIR_Span(c->ir).ins[r].rep == _PyJIT_REP_WORD) {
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
    return emit_node(c, _PyJitB_core_Const(w), _PyJIT_REP_WORD,
                     w == 0 ? _PyJIT_OWN_UNCOUNTED : _PyJIT_OWN_BORROWED, _PyJIT_NO_REF,
                     _PyJIT_NO_SNAP);
}

int
_PyTraceExpand_FbLoad(compiler *c, const _PyJitTplOp *op)
{
    const _PyJitTplArg *a = TPL_ARG(c->w.tpl, op, 0);
    int guarded = op->flags & _PyJIT_TPL_FB_GUARDED;
    const char *base = NULL;
    if (a->kind == _PyJIT_TPLARG_FB) {
        base = (const char *)_PyTraceExpand_FbEntry(c);
    }
    else if (a->kind == _PyJIT_TPLARG_VALUE && is_recipe_ref(c->w.val[a->index])) {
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
    else if (a->kind == _PyJIT_TPLARG_VALUE && is_const(c, c->w.val[a->index])) {
        base = (const char *)(uintptr_t)const_value(c, c->w.val[a->index]);
    }
    else if (a->kind == _PyJIT_TPLARG_VALUE && c->w.val[a->index] != _PyJIT_NO_REF &&
             !is_vframe(c->w.val[a->index]) && c->w.val[a->index] < _PyJitIR_NIns(c->ir) &&
             _PyJitIR_Span(c->ir).ins[c->w.val[a->index]].rep == _PyJIT_REP_PTR) {
        /* A recipe that a row wrote to a slot: its field, loaded; a guarded
         * field is the word, borrowed while the recipe's guards hold */
        _PyJitRef slot = c->w.val[a->index];
        const _PyJitFieldInfo *f = &_PyJit_Fields[op->aux];
        uint8_t rep = guarded ? _PyJIT_REP_WORD : op->rep;
        c->w.val[op->dst] = emit_node(
            c, _PyJitB_FieldLoad(slot, _PyJIT_NO_REF, jit_field_from_raw((uint16_t)(op->aux)),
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
_PyTraceExpand_Recipe(compiler *c, const _PyJitTplOp *op)
{
    if (c->w.nrecipes == MAX_RECIPES || op->nargs / 2 > MAX_RECIPE_FIELDS) {
        return refuse(c, "too many recipes in one word");
    }
    tpl_recipe *rec = &c->w.recipes[c->w.nrecipes];
    rec->n = 0;
    for (int i = 0; i + 1 < op->nargs; i += 2) {
        const _PyJitTplArg *f = TPL_ARG(c->w.tpl, op, i);
        int field = (int)c->consts[f->index];
        _PyJitRef v = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, i + 1),
                                              _PyJit_Fields[field].rep);
        rec->field[rec->n] = (uint16_t)field;
        rec->value[rec->n++] = v;
    }
    c->w.val[op->dst] = (_PyJitRef)(REF_RECIPE + c->w.nrecipes++);
    return failed(c) ? -1 : 0;
}

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
static _PyJitRef
trace_sink_emit_op(void *ctx, uint16_t op, uint8_t rep, uint16_t field,
                   int64_t imm, const _PyJitRef *args, int nargs)
{
    compiler *c = (compiler *)ctx;
    uint8_t own = _PyJIT_OWN_NONE;
    _PyJitRef keeper = _PyJIT_NO_REF;
    if (rep == _PyJIT_REP_WORD) {
        if (op == _PyJIT_OP_val_TruthObject ||
            op == _PyJIT_OP_val_FromInlineInt ||
            op == _PyJIT_OP_val_FromIntScaled ||
            op == _PyJIT_OP_val_FloatWord) {
            own = _PyJIT_OWN_UNCOUNTED;
        }
        else if ((op == _PyJIT_OP_mem_Load64 ||
                  (_PyJitOp_IsFieldOp(op) && _PyJitOp_IsLoad(op))) &&
                 nargs >= 1) {
            own = _PyJIT_OWN_BORROWED;
            keeper = args[0];
        }
        else if (op == _PyJIT_OP_arith_Xor && nargs == 2) {
            JitInsSpan sp = _PyJitIR_Span(c->ir);
            if (args[0] < sp.n &&
                sp.ins[args[0]].own == _PyJIT_OWN_BORROWED) {
                own = _PyJIT_OWN_BORROWED;
                keeper = sp.ins[args[0]].keeper;
            }
            else if (args[1] < sp.n &&
                     sp.ins[args[1]].own == _PyJIT_OWN_BORROWED) {
                own = _PyJIT_OWN_BORROWED;
                keeper = sp.ins[args[1]].keeper;
            }
        }
    }
#ifndef NDEBUG
    {
        _PyJitRef exp_keeper = _PyJIT_NO_REF;
        uint8_t exp_own = _PyJitOp_SinkOwn(op, rep, c->ir, args, nargs, &exp_keeper);
        assert(own == exp_own && keeper == exp_keeper);
    }
#endif
    _PyJitRef r = emit(c, op, rep, own, keeper, _PyJIT_NO_SNAP,
                       field, imm, args, nargs);
    uint8_t spends = _PyJit_Ops[op].spends;
    if (spends != 0) {
        for (int i = 0; i < nargs && i < 8; i++) {
            if (spends & (1u << i)) {
                pending_remove(c, args[i]);
            }
        }
    }
    return r;
}

static _PyJitRef
trace_sink_emit_const(void *ctx, uint8_t rep, int64_t val)
{
    return konst((compiler *)ctx, rep, val);
}

static int
trace_sink_emit_guard(void *ctx, _PyJitRef cond)
{
    return _PyTraceExpand_GuardWith((compiler *)ctx, cond, 1, 0);
}

static _PyJitRef
trace_sink_emit_dup(void *ctx, _PyJitRef val)
{
    compiler *c = (compiler *)ctx;
    if (failed(c) || val == _PyJIT_NO_REF || val >= _PyJitIR_NIns(c->ir)) {
        return _PyJIT_NO_REF;
    }
    if (uncounted(c, val)) {
        return val;
    }
    _PyJitRef r = emit_node(c, _PyJitB_own_Dup(val), _PyJIT_REP_WORD,
                            _PyJIT_OWN_OWNED, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (r != _PyJIT_NO_REF) {
        pending_add(c, r);
    }
    return r;
}

static _PyJitRef
trace_sink_emit_load_owned(void *ctx, _PyJitRef base_ptr, int64_t byte_off)
{
    compiler *c = (compiler *)ctx;
    _PyJitRef r = emit_node(c, _PyJitB_mem_Load64(base_ptr, byte_off),
                            _PyJIT_REP_WORD, _PyJIT_OWN_OWNED,
                            _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (r != _PyJIT_NO_REF) {
        pending_add(c, r);
    }
    return r;
}

/* Consume a pending owned SSA value from the current word's release set.
 * When owned_val is a val.AsObject projection of an owned word, also remove
 * its underlying word operand so both representations are retired together. */
static void
pending_consume_owned(compiler *c, _PyJitRef owned_val)
{
    pending_remove(c, owned_val);
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (owned_val < sp.n &&
        sp.ins[owned_val].op == _PyJIT_OP_val_AsObject &&
        sp.ins[owned_val].nargs == 1)
    {
        pending_remove(c, _PyJitSpan_Operands(sp, &sp.ins[owned_val])[0]);
    }
}

static void
trace_sink_emit_store_owned(void *ctx, _PyJitRef base_ptr, int64_t byte_off,
                            _PyJitRef owned_val)
{
    compiler *c = (compiler *)ctx;
    if (failed(c) || base_ptr == _PyJIT_NO_REF ||
        owned_val == _PyJIT_NO_REF || owned_val >= _PyJitIR_NIns(c->ir))
    {
        return;
    }
    uint8_t own = uncounted(c, owned_val) ? _PyJIT_OWN_NONE : _PyJIT_OWN_OWNED;
    (void)emit_node(c, _PyJitB_mem_Store64(base_ptr, owned_val, byte_off),
                    _PyJIT_REP_NONE, own,
                    _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    pending_consume_owned(c, owned_val);
}

static int
trace_sink_emit_close(void *ctx, _PyJitRef owned_val)
{
    compiler *c = (compiler *)ctx;
    if (failed(c) || owned_val == _PyJIT_NO_REF || owned_val >= _PyJitIR_NIns(c->ir)) {
        return -1;
    }
    if (uncounted(c, owned_val)) {
        pending_consume_owned(c, owned_val);
        return 0;
    }
    /* Before publication, a counted close must defer into retired_span so an
     * intervening guard exit still observes the pre-word owner; removing it
     * from pending here would leak it on a guard abort. */
    if (!c->w.published) {
        if (c->w.nretired_span >= MAX_PENDING) {
            return refuse(c, "too many deferred closes in intrinsic");
        }
        c->w.retired_span[c->w.nretired_span++] = owned_val;
        return 0;
    }
    return _PyTraceExpand_CloseOwner(c, owned_val);
}

static _PyJitRef
trace_sink_emit_checked_op(void *ctx, uint16_t op, uint8_t rep,
                           const _PyJitRef *args, int nargs)
{
    compiler *c = (compiler *)ctx;
    uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE,
                                           c->w.entry->word);
    if (failed(c)) {
        return _PyJIT_NO_REF;
    }
    uint8_t own = (rep == _PyJIT_REP_WORD) ? _PyJIT_OWN_UNCOUNTED : _PyJIT_OWN_NONE;
    return emit(c, op, rep, own, _PyJIT_NO_REF, snap, 0, 0, args, nargs);
}

static _PyJitEmitSink
trace_make_intrinsic_sink(compiler *c)
{
    return (_PyJitEmitSink){
        .ctx = c,
        .emit_op = trace_sink_emit_op,
        .emit_const = trace_sink_emit_const,
        .emit_guard = trace_sink_emit_guard,
        .emit_dup = trace_sink_emit_dup,
        .emit_load_owned = trace_sink_emit_load_owned,
        .emit_store_owned = trace_sink_emit_store_owned,
        .emit_close = trace_sink_emit_close,
        .emit_checked_op = trace_sink_emit_checked_op,
    };
}
static int
try_inline_int_call(compiler *c, const _PyJitRef *args, _PyJitRef *out_payload)
{
    const _PyIRWord *wp = &c->act.words[c->w.entry->word];
    int has_self = _PyIR_CallHasSelf(wp[0]);
    if ((int)IR_C(wp[0]) != has_self + 1) {
        return 0;
    }
    const _PyFbHeader *fh = _PyTraceExpand_FbEntry(c);
    if (fh == NULL && IR_D(wp[0]) != IR_FB_SHARED) {
        fh = _PyIR_FbEntry(c->act.words, (uint32_t)IR_D(wp[0]));
    }
    const _PyFbCall *cfb = (fh != NULL && fh->kind == FB_CALL)
        ? (const _PyFbCall *)fh : NULL;
    _PyJitIntrinsicMatch match;
    if (!_PyJitIntrinsic_Match(_PyInterpreterState_GET(), _PyJIT_INTRIN_TRACE,
                               _PyJIT_INTRIN_TYPE_CALL, 1, c->ir, args[2],
                               cfb, &match) ||
        match.desc->id != _PyJIT_INTRIN_INT_CALL) {
        return 0;
    }

    int arg_slot = _PyIR_CallOperand(wp, has_self);
    _PyJitRef x = _PyTraceState_Home(c, arg_slot);
    if (x == _PyJIT_NO_REF) {
        x = _PyTraceState_ReadSlot(c, arg_slot, _PyTrace_TAG_ABSENT);
    }
    if (x == _PyJIT_NO_REF || failed(c)) {
        return failed(c) ? -1 : 0;
    }

    uint8_t xrep = _PyJitIR_Span(c->ir).ins[x].rep;
    int is_int = 0;
    if (xrep == _PyJIT_REP_F64) {
        /* Raw double: convert directly via TruncDoubleToInt51 */
    }
    else if (xrep == _PyJIT_REP_SCALED) {
        is_int = 1;
    }
    else if (xrep == _PyJIT_REP_WORD) {
        if (is_const(c, x)) {
            PyValueBorrow cv = {(uint64_t)const_value(c, x)};
            if (PyValue_IsInlineInt(cv)) {
                is_int = 1;
            }
            else if (!PyValue_IsInlineFloat(cv)) {
                return 0;
            }
        }
        else {
            uint8_t k = kind_of(c, x);
            if (k == _PyJIT_KIND_INT) {
                is_int = 1;
            }
            else if (k == _PyJIT_KIND_OBJECT || k == _PyJIT_KIND_IMMORTAL) {
                return 0;
            }
            /* _PyJIT_KIND_FLOAT or unknown: speculate inline float; a side
             * trace on guard failure enters with c->w.k == 0 and falls back. */
        }
    }
    else {
        return 0;
    }

    if (has_self) {
        _PyJitRef self_v = _PyTraceState_Home(c, _PyIR_CallOperand(wp, 0));
        if (self_v == _PyJIT_NO_REF) {
            self_v = _PyTraceState_ReadSlot(c, _PyIR_CallOperand(wp, 0),
                                            _PyTrace_TAG_ABSENT);
        }
        if (self_v == _PyJIT_NO_REF || failed(c)) {
            return failed(c) ? -1 : 0;
        }
        _PyJitRef sp = emit_pure(c, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL,
                                 _PyJIT_OWN_NONE, 0, 0, &self_v, 1);
        if (failed(c) || _PyTraceExpand_GuardWith(c, sp, 0, 0) < 0) {
            return -1;
        }
    }

    /* Guard exact &PyLong_Type callee (call.IsBuiltinClass already proved
     * args[2] is an object). */
    _PyJitRef fn_obj = emit_pure(c, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
                                 _PyJIT_OWN_NONE, 0, 0, &args[2], 1);
    _PyJitRef want_tp = konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyLong_Type);
    _PyJitRef tp_ok = emit_node(c, _PyJitB_arith_Eq(fn_obj, want_tp),
                                _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                                _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, tp_ok, 1, 0) < 0) {
        return -1;
    }

    if (is_int) {
        if (xrep == _PyJIT_REP_SCALED) {
            *out_payload = word_of(c, x);
            return failed(c) ? -1 : 1;
        }
        if (kind_of(c, x) != _PyJIT_KIND_INT &&
            _PyTraceExpand_KindGuard(c, x, _PyJIT_KIND_INT,
                                     c->w.entry->word) < 0) {
            return -1;
        }
        *out_payload = x;
        return failed(c) ? -1 : 1;
    }

    _PyJitRef d = x;
    if (xrep == _PyJIT_REP_WORD) {
        if (kind_of(c, x) != _PyJIT_KIND_FLOAT &&
            _PyTraceExpand_KindGuard(c, x, _PyJIT_KIND_FLOAT,
                                     c->w.entry->word) < 0) {
            return -1;
        }
        d = emit_pure(c, _PyJIT_OP_val_AsDouble, _PyJIT_REP_F64,
                      _PyJIT_OWN_NONE, 0, 0, &x, 1);
        if (failed(c)) {
            return -1;
        }
    }
    uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE,
                                           c->w.entry->word);
    if (failed(c)) {
        return -1;
    }
    _PyJitRef scaled = emit_node(c, _PyJitB_arith_TruncDoubleToInt51(d, 0),
                                 _PyJIT_REP_SCALED, _PyJIT_OWN_NONE,
                                 _PyJIT_NO_REF, snap);
    if (failed(c)) {
        return -1;
    }
    _PyJitRef res = emit_pure(c, _PyJIT_OP_val_FromIntScaled, _PyJIT_REP_WORD,
                              _PyJIT_OWN_UNCOUNTED, 0, 0, &scaled, 1);
    if (failed(c)) {
        return -1;
    }
    *out_payload = res;
    return 1;
}

static int
trace_guard_expected_meth(compiler *c, _PyJitRef meth_ref, PyCFunction meth)
{
    _PyJitRef want = konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)meth);
    _PyJitRef ok = emit_node(c, _PyJitB_arith_Eq(meth_ref, want),
                             _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                             _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
        return -1;
    }
    return 0;
}

static int
trace_guard_present(compiler *c, _PyJitRef val)
{
    _PyJitRef ok = emit_pure(c, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL,
                             _PyJIT_OWN_NONE, 0, 0, &val, 1);
    if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
        return -1;
    }
    return 0;
}

static int
trace_resolve_const_word(compiler *c, _PyJitRef ref, int64_t *out_word)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    for (int hops = 0; hops < 4 && ref < sp.n; hops++) {
        const _PyJitIns *ins = &sp.ins[ref];
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            ref = _PyJitSpan_Operands(sp, ins)[0];
            continue;
        }
        if (ins->op == _PyJIT_OP_core_Const && ins->rep == _PyJIT_REP_WORD) {
            *out_word = ins->imm;
            return 1;
        }
        if (ins->op == _PyJIT_OP_frame_LoadSlot &&
            ins->nargs == 1 && ins->imm >= 0 &&
            _PyJitSpan_Operands(sp, ins)[0] == c->act.frame &&
            c->act.code != NULL && c->act.code->_co_exec != NULL)
        {
            const _PyCodeExec *exec = c->act.code->_co_exec;
            uint32_t slot = (uint32_t)ins->imm;
            if (exec->const_image != NULL &&
                slot >= exec->const_first &&
                slot < exec->const_first + exec->nconst)
            {
                *out_word = (int64_t)_PyValue_Word(
                    exec->const_image[slot - exec->const_first]);
                return 1;
            }
        }
        if (ins->op == _PyJIT_OP_obj_LoadField &&
            ins->field == _PyJIT_FIELD_Tuple_items &&
            ins->nargs == 1 && ins->imm >= 0)
        {
            _PyJitRef tup_ref = _PyJitSpan_Operands(sp, ins)[0];
            if (tup_ref >= sp.n) {
                return 0;
            }
            const _PyJitIns *tins = &sp.ins[tup_ref];
            if (tins->op != _PyJIT_OP_obj_LoadField ||
                tins->field != _PyJIT_FIELD_Code_consts ||
                tins->nargs != 1) {
                return 0;
            }
            _PyJitRef code_ref = _PyJitSpan_Operands(sp, tins)[0];
            if (code_ref >= sp.n) {
                return 0;
            }
            PyCodeObject *co = NULL;
            const _PyJitIns *cins = &sp.ins[code_ref];
            if (cins->op == _PyJIT_OP_core_Const) {
                co = (PyCodeObject *)(uintptr_t)cins->imm;
            }
            else if (cins->op == _PyJIT_OP_frame_LoadHdr &&
                     cins->field == _PyJIT_FIELD_Frame_executable &&
                     cins->nargs == 1 &&
                     _PyJitSpan_Operands(sp, cins)[0] == c->act.frame) {
                co = c->act.code;
            }
            if (co != NULL && co->co_consts != NULL &&
                PyTuple_CheckExact(co->co_consts) &&
                ins->imm < PyTuple_GET_SIZE(co->co_consts)) {
                *out_word = (int64_t)_PyValue_Word(
                    PyTuple_GET_VALUE(co->co_consts, ins->imm));
                return 1;
            }
        }
        break;
    }
    return 0;
}

static int
trace_classify_dict_key(compiler *c, _PyJitRef dict_val, _PyJitRef key_val,
                        PyObject **out_ko, Py_hash_t *out_hash)
{
    *out_ko = NULL;
    *out_hash = -1;
    int64_t kword = 0;
    if (trace_resolve_const_word(c, key_val, &kword)) {
        PyValueBorrow kv = { (uintptr_t)kword };
        if (PyValue_IsInlineInt(kv)) {
            int64_t iv = PyValue_InlineInt64(kv);
            *out_hash = (iv == -1) ? -2 : (Py_hash_t)iv;
            return _PyJIT_DICT_KEY_CONST_INT;
        }
        if (PyValue_IsObject(kv)) {
            PyObject *ko = PyValue_AsKnownObjectBorrow(kv);
            if (PyUnicode_CheckExact(ko)) {
                *out_ko = ko;
                *out_hash = PyUnstable_Unicode_GET_CACHED_HASH(ko);
                return _PyJIT_DICT_KEY_CONST_STR;
            }
            if (_PyJit_ConstHasImmutableIdentityHash(ko)) {
                *out_ko = ko;
                *out_hash = _Py_HashPointerInline(ko);
                return _PyJIT_DICT_KEY_CONST_PTR;
            }
        }
        return -1;
    }
    const _PyJitFacts *facts = _PyTraceEmit_Facts(c->em);
    uint32_t at = _PyJitIR_NIns(c->ir);
    if (_PyJitFacts_Decide(facts, _PyJIT_FACT_INLINE_INT, NULL,
                           key_val, at) == 1 ||
        kind_of(c, key_val) == _PyJIT_KIND_INT) {
        return _PyJIT_DICT_KEY_DYN_INT;
    }
    if (_PyJitFacts_Decide(facts, _PyJIT_FACT_EXACT, &PyUnicode_Type,
                           key_val, at) == 1) {
        return _PyJIT_DICT_KEY_DYN_STR;
    }
    const _PyFbHeader *fh = _PyTraceExpand_FbEntry(c);
    if (fh == NULL) {
        const _PyIRWord *wp = &c->act.words[c->w.entry->word];
        if (IR_D(wp[0]) != IR_FB_SHARED) {
            fh = _PyIR_FbEntry(c->act.words, (uint32_t)IR_D(wp[0]));
        }
    }
    if (fh != NULL && fh->kind == FB_BINARY) {
        const _PyFbBinary *fb = (const _PyFbBinary *)fh;
        if (fb->rhs_version != 0) {
            PyTypeObject *ktp = _PyType_LookupByVersion(fb->rhs_version);
            if (ktp == &PyLong_Type && ktp->tp_version_tag == fb->rhs_version) {
                return _PyJIT_DICT_KEY_DYN_INT;
            }
            if (ktp == &PyUnicode_Type && ktp->tp_version_tag == fb->rhs_version) {
                return _PyJIT_DICT_KEY_DYN_STR;
            }
        }
    }
    int64_t dword = 0;
    if (trace_resolve_const_word(c, dict_val, &dword)) {
        PyValueBorrow dv = { (uintptr_t)dword };
        if (PyValue_IsObject(dv)) {
            PyObject *do_ = PyValue_AsKnownObjectBorrow(dv);
            if (PyDict_CheckExact(do_)) {
                PyDictObject *mp = (PyDictObject *)do_;
                if (mp->ma_used == 0) {
                    return -1;
                }
                if (mp->ma_keys->dk_kind == DICT_KEYS_GENERAL) {
                    return _PyJIT_DICT_KEY_DYN_INT;
                }
            }
        }
    }
    return _PyJIT_DICT_KEY_DYN_STR;
}

static int
trace_isinstance_x_kind(compiler *c, _PyJitRef x_val)
{
    const _PyJitFacts *facts = _PyTraceEmit_Facts(c->em);
    uint32_t at = _PyJitIR_NIns(c->ir);
    if (_PyJitFacts_Decide(facts, _PyJIT_FACT_INLINE_NUMBER, NULL,
                           x_val, at) == 1) {
        return _PyJIT_ISINSTANCE_X_NONOBJ;
    }
    if (_PyJitFacts_Decide(facts, _PyJIT_FACT_OBJECT, NULL,
                           x_val, at) == 1) {
        return _PyJIT_ISINSTANCE_X_OBJ;
    }
    int64_t xword = 0;
    if (trace_resolve_const_word(c, x_val, &xword)) {
        PyValueBorrow xv = {(uintptr_t)xword};
        if (PyValue_IsInlineInt(xv) || PyValue_IsInlineFloat(xv)) {
            return _PyJIT_ISINSTANCE_X_NONOBJ;
        }
        return _PyJIT_ISINSTANCE_X_OBJ;
    }
    for (int m = 0; m < c->w.entry->nfacts; m++) {
        const _PyTraceFact *f = &c->w.entry->facts[m];
        if (f->operand == ROP_LOG_CALL_ELEMENT) {
            if (f->tag == _PyTrace_TAG_INT || f->tag == _PyTrace_TAG_FLOAT) {
                return _PyJIT_ISINSTANCE_X_NONOBJ;
            }
            if (f->type != 0) {
                return _PyJIT_ISINSTANCE_X_OBJ;
            }
        }
    }
    return _PyJIT_ISINSTANCE_X_OBJ;
}

static int
trace_dict_val_gc_state(compiler *c, _PyJitRef val_val)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    _PyJitRef cur = val_val;
    for (int hops = 0; hops < 4 && cur < sp.n; hops++) {
        const _PyJitIns *ins = &sp.ins[cur];
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            cur = _PyJitSpan_Operands(sp, ins)[0];
            continue;
        }
        if (ins->op == _PyJIT_OP_val_None ||
            ins->op == _PyJIT_OP_val_TruthObject) {
            return _PyJIT_DICT_VAL_NON_GC;
        }
        break;
    }
    const _PyJitFacts *facts = _PyTraceEmit_Facts(c->em);
    uint32_t at = sp.n;
    int64_t vword = 0;
    if (trace_resolve_const_word(c, val_val, &vword)) {
        PyValueBorrow vv = { (uintptr_t)vword };
        if (!PyValue_IsObject(vv)) {
            return _PyJIT_DICT_VAL_NON_GC;
        }
        PyObject *vo = PyValue_AsKnownObjectBorrow(vv);
        if ((vo->ob_flags & _Py_OBJ_HAVE_GC) == 0) {
            return _PyJIT_DICT_VAL_NON_GC;
        }
        if (_PyJitFacts_Decide(facts, _PyJIT_FACT_OBJECT, NULL,
                               val_val, at) == 1) {
            return _PyJIT_DICT_VAL_KNOWN_OBJ;
        }
        return _PyJIT_DICT_VAL_UNKNOWN;
    }
    uint8_t k = kind_of(c, val_val);
    if (k == _PyJIT_KIND_INT || k == _PyJIT_KIND_FLOAT) {
        return _PyJIT_DICT_VAL_NON_GC;
    }
    if (_PyJitFacts_Decide(facts, _PyJIT_FACT_INLINE_NUMBER, NULL,
                           val_val, at) == 1 ||
        _PyJitFacts_Decide(facts, _PyJIT_FACT_EXACT, &PyUnicode_Type,
                           val_val, at) == 1 ||
        _PyJitFacts_Decide(facts, _PyJIT_FACT_EXACT, &PyBytes_Type,
                           val_val, at) == 1 ||
        _PyJitFacts_Decide(facts, _PyJIT_FACT_EXACT, &PyBool_Type,
                           val_val, at) == 1 ||
        _PyJitFacts_Decide(facts, _PyJIT_FACT_EXACT, &_PyNone_Type,
                           val_val, at) == 1) {
        return _PyJIT_DICT_VAL_NON_GC;
    }
    if (_PyJitFacts_Decide(facts, _PyJIT_FACT_OBJECT, NULL,
                           val_val, at) == 1) {
        return _PyJIT_DICT_VAL_KNOWN_OBJ;
    }
    int root_pos = _PyTraceExpand_RootOf(c, val_val);
    if (root_pos >= 0) {
        for (int m = 0; m < c->w.entry->nfacts; m++) {
            const _PyTraceFact *f = &c->w.entry->facts[m];
            if (f->operand == root_pos && f->type != 0 &&
                f->tag != _PyTrace_TAG_INT && f->tag != _PyTrace_TAG_FLOAT)
            {
                _PyJitRef pres = emit_pure(
                    c, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL,
                    _PyJIT_OWN_NONE, 0, 0, &val_val, 1);
                if (failed(c) ||
                    _PyTraceExpand_GuardWith(c, pres, 1, 0) < 0) {
                    break;
                }
                _PyJitRef is_obj = emit_pure(
                    c, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL,
                    _PyJIT_OWN_NONE, 0, 0, &val_val, 1);
                if (!failed(c) &&
                    _PyTraceExpand_GuardWith(c, is_obj, 1, 0) == 0) {
                    return _PyJIT_DICT_VAL_KNOWN_OBJ;
                }
                break;
            }
        }
    }
    return _PyJIT_DICT_VAL_UNKNOWN;
}

static int
trace_is_nonempty_build_map(compiler *c, _PyJitRef ref)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    for (int hops = 0; hops < 4 && ref < sp.n; hops++) {
        const _PyJitIns *ins = &sp.ins[ref];
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            ref = _PyJitSpan_Operands(sp, ins)[0];
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_BuildMap && ins->nargs == 2) {
            _PyJitRef cnt = _PyJitSpan_Operands(sp, ins)[1];
            return is_const(c, cnt) && const_value(c, cnt) >= 2;
        }
        break;
    }
    return 0;
}

static int
trace_dict_wants_subclass(compiler *c, _PyJitRef dict_val)
{
    int root_pos = _PyTraceExpand_RootOf(c, dict_val);
    if (root_pos < 0 || c->w.entry == NULL) {
        return 0;
    }
    for (int m = 0; m < c->w.entry->nfacts; m++) {
        const _PyTraceFact *f = &c->w.entry->facts[m];
        if (f->operand == root_pos && f->type != 0 &&
            f->tag != _PyTrace_TAG_INT && f->tag != _PyTrace_TAG_FLOAT)
        {
            return (f->type_flags & _PyTrace_TF_DICT_SUBCLASS) != 0;
        }
    }
    return 0;
}

static int
trace_try_inline_dict_store(compiler *c, _PyJitRef dict_val,
                            _PyJitRef key_val, _PyJitRef val_val,
                            int allow_sub, _PyJitRef *out_payload)
{
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    int kkind = trace_classify_dict_key(c, dict_val, key_val,
                                        &const_ko, &const_hash);
    if (kkind < 0) {
        return 0;
    }
    int gc_state = trace_dict_val_gc_state(c, val_val);
    _PyJitEmitSink sink = trace_make_intrinsic_sink(c);
    int rc;
    if (trace_is_nonempty_build_map(c, dict_val) &&
        kkind != _PyJIT_DICT_KEY_CONST_PTR) {
        rc = _PyJitIntrinsic_EmitDictSetItemEmpty(
            &sink, kkind, 0, 0, gc_state, allow_sub,
            dict_val, key_val, val_val, const_ko, const_hash);
    }
    else {
        rc = _PyJitIntrinsic_EmitDictSetItemOverwrite(
            &sink, kkind, 0, gc_state, allow_sub,
            dict_val, key_val, val_val, const_ko, const_hash);
    }
    if (rc < 0 || failed(c)) {
        return -1;
    }
    c->w.effect = 1;
    *out_payload = _PyJIT_NO_REF;
    return 1;
}

static int
trace_classify_const_mv_fmt(compiler *c, _PyJitRef mv_val)
{
    int64_t word = 0;
    if (!trace_resolve_const_word(c, mv_val, &word)) {
        return _PyJIT_BUF_FMT_ANY;
    }
    PyValueBorrow v = { (uintptr_t)word };
    if (!PyValue_IsObject(v)) {
        return _PyJIT_BUF_FMT_ANY;
    }
    return _PyJitIntrinsic_ClassifyMemViewFormat(
        PyValue_AsKnownObjectBorrow(v), 0);
}

static int
trace_val_is_float(compiler *c, _PyJitRef v)
{
    int64_t word = 0;
    if (trace_resolve_const_word(c, v, &word)) {
        PyValueBorrow cv = { (uintptr_t)word };
        return PyValue_IsInlineFloat(cv);
    }
    if (kind_of(c, v) == _PyJIT_KIND_FLOAT) {
        return 1;
    }
    return _PyJitFacts_Decide(_PyTraceEmit_Facts(c->em),
                              _PyJIT_FACT_INLINE_FLOAT, NULL,
                              v, _PyJitIR_NIns(c->ir)) == 1;
}

static int
trace_aux_to_buf_fmt(uint8_t aux)
{
    switch (aux) {
        case _PyTrace_AUX_MV_F64: return _PyJIT_BUF_FMT_F64;
        case _PyTrace_AUX_MV_I64: return _PyJIT_BUF_FMT_I64;
        case _PyTrace_AUX_MV_I32: return _PyJIT_BUF_FMT_I32;
        case _PyTrace_AUX_MV_U8:  return _PyJIT_BUF_FMT_U8;
        default:                  return _PyJIT_BUF_FMT_ANY;
    }
}

static int
trace_logged_mv_fmt(compiler *c, _PyJitRef mv_val, int fallback_operand)
{
    int rpos = _PyTraceExpand_RootOf(c, mv_val);
    int want = (rpos >= 0) ? rpos : fallback_operand;
    for (int m = 0; m < c->w.entry->nfacts; m++) {
        const _PyTraceFact *f = &c->w.entry->facts[m];
        if ((int)f->operand == want &&
            f->type == (uintptr_t)&PyMemoryView_Type &&
            f->aux != _PyTrace_AUX_NONE) {
            return trace_aux_to_buf_fmt(f->aux);
        }
    }
    return _PyJIT_BUF_FMT_ANY;
}

static PyTypeObject *
trace_logged_operand_type(compiler *c, _PyJitRef val, int fallback_operand)
{
    int rpos = _PyTraceExpand_RootOf(c, val);
    int want = (rpos >= 0) ? rpos : fallback_operand;
    for (int m = 0; m < c->w.entry->nfacts; m++) {
        const _PyTraceFact *f = &c->w.entry->facts[m];
        if ((int)f->operand != want) {
            continue;
        }
        switch (f->tag) {
            case _PyTrace_TAG_INT:
            case _PyTrace_TAG_INDEX:
                return &PyLong_Type;
            case _PyTrace_TAG_FLOAT:
                return &PyFloat_Type;
            case _PyTrace_TAG_OBJECT:
            case _PyTrace_TAG_IMMORTAL:
                return _PyTrace_ResolveFactType(f);
            default:
                return NULL;
        }
    }
    return NULL;
}

static int
trace_try_inline_indexed_step(compiler *c, _PyJitRef iter_v, _PyJitRef cur_v,
                              int chosen, _PyJitRef *out_payload,
                              _PyJitRef *out_second)
{
    if (chosen != 0 && chosen != 1) {
        return 0;
    }
    int is_bytes = 0;
    int is_ascii = 0;
    const _PyJitFacts *facts = _PyTraceEmit_Facts(c->em);
    uint32_t at = _PyJitIR_NIns(c->ir);
    if (_PyJitFacts_Decide(facts, _PyJIT_FACT_EXACT, &PyBytes_Type,
                           iter_v, at) == 1) {
        is_bytes = 1;
    }
#ifdef _Py_COMPACT_ASCII_OBJECT
    else if (_PyJitFacts_Decide(facts, _PyJIT_FACT_COMPACT_ASCII, NULL,
                                iter_v, at) == 1) {
        is_ascii = 1;
    }
#endif
    else {
        int64_t word = 0;
        if (trace_resolve_const_word(c, iter_v, &word)) {
            PyObject *o = _PyValue_BitsAsObjectBorrow((uintptr_t)word);
            if (o != NULL) {
                if (PyBytes_CheckExact(o)) {
                    is_bytes = 1;
                }
#ifdef _Py_COMPACT_ASCII_OBJECT
                else if (PyUnicode_CheckExact(o) &&
                         PyUnicode_IS_COMPACT_ASCII(o)) {
                    is_ascii = 1;
                }
#endif
            }
        }
        else {
            int rpos = _PyTraceExpand_RootOf(c, iter_v);
            int want = (rpos >= 0) ? rpos : 1;
            for (int m = 0; m < c->w.entry->nfacts; m++) {
                const _PyTraceFact *f = &c->w.entry->facts[m];
                if ((int)f->operand != want) {
                    continue;
                }
                if (f->type == (uintptr_t)&PyBytes_Type) {
                    is_bytes = 1;
                }
#ifdef _Py_COMPACT_ASCII_OBJECT
                else if (f->type == (uintptr_t)&PyUnicode_Type &&
                         f->aux == _PyTrace_AUX_ASCII_STR) {
                    is_ascii = 1;
                }
#endif
                break;
            }
        }
    }
    if (!is_bytes && !is_ascii) {
        return 0;
    }

    _PyJitRef obj = emit_node(c, _PyJitB_val_AsObject(iter_v),
                              _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                              _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef tp = emit_node(
        c, _PyJitB_obj_LoadField(obj, _PyJIT_NO_REF, _PyJIT_FIELD_Object_type, 0),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    PyTypeObject *want_type = is_bytes ? &PyBytes_Type : &PyUnicode_Type;
    _PyJitRef want_tp = konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)want_type);
    _PyJitRef is_tp = emit_node(c, _PyJitB_arith_Eq(tp, want_tp),
                                _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                                _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_tp, 1, 0) < 0) {
        return -1;
    }
#ifdef _Py_COMPACT_ASCII_OBJECT
    if (is_ascii) {
        _PyJitRef flags = emit_node(
            c, _PyJitB_obj_LoadField(obj, _PyJIT_NO_REF,
                                     _PyJIT_FIELD_Unicode_flags, 0),
            _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef mask = konst(c, _PyJIT_REP_I64,
                               (int64_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
        _PyJitRef masked = emit_node(c, _PyJitB_arith_And(flags, mask),
                                     _PyJIT_REP_I64, _PyJIT_OWN_NONE,
                                     _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef is_ca = emit_node(c, _PyJitB_arith_Eq(masked, mask),
                                    _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                                    _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, is_ca, 1, 0) < 0) {
            return -1;
        }
    }
#endif

    _PyJitRef idx = emit_node(c, _PyJitB_val_UntagIndex(cur_v),
                              _PyJIT_REP_SIZE, _PyJIT_OWN_NONE,
                              _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    uint16_t len_field = is_bytes ? _PyJIT_FIELD_Bytes_size
                                  : _PyJIT_FIELD_Unicode_length;
    _PyJitRef sz = emit_node(
        c, _PyJitB_obj_LoadField(obj, _PyJIT_NO_REF, len_field, 0),
        _PyJIT_REP_SIZE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef in = emit_node(c, _PyJitB_arith_LtU(idx, sz),
                             _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                             _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, in, chosen == 0, 0) < 0) {
        return -1;
    }

    if (chosen == 1) {
        *out_payload = konst(c, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_None));
        *out_second = _PyJIT_NO_REF;
        return failed(c) ? -1 : 1;
    }

    _PyJitRef item = _PyJIT_NO_REF;
    if (is_bytes) {
        _PyJitRef bval = emit_node(
            c, _PyJitB_obj_LoadField(obj, idx, _PyJIT_FIELD_Bytes_sval, 0),
            _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        item = emit_node(c, _PyJitB_val_FromInlineInt(bval),
                         _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED,
                         _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    }
#ifdef _Py_COMPACT_ASCII_OBJECT
    else {
        item = emit_node(c, _PyJitB_obj_AsciiCharAt(obj, idx),
                         _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED,
                         _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    }
#endif
    _PyJitRef one = konst(c, _PyJIT_REP_SIZE, 1);
    _PyJitRef next_i = emit_node(c, _PyJitB_arith_Add(idx, one),
                                 _PyJIT_REP_SIZE, _PyJIT_OWN_NONE,
                                 _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef next_c = emit_node(c, _PyJitB_val_TagIndex(next_i),
                                 _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED,
                                 _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    *out_payload = item;
    *out_second = next_c;
    return 1;
}

static int
trace_try_inline_buffer_setitem(compiler *c, PyTypeObject *ltp,
                                PyTypeObject *rtp, _PyJitRef obj_val,
                                _PyJitRef key_val, _PyJitRef val_val,
                                _PyJitRef *out_payload)
{
    if (ltp == &PyByteArray_Type && rtp == &PyLong_Type) {
        int r1d = _PyTraceExpand_EmitBuffer1DSet(
            c, ltp, _PyJIT_BUF_FMT_U8, obj_val, key_val, val_val);
        if (r1d <= 0 || failed(c)) {
            return r1d < 0 ? -1 : 0;
        }
        c->w.effect = 1;
        *out_payload = _PyJIT_NO_REF;
        return 1;
    }
    if (ltp == &PyMemoryView_Type &&
        (rtp == &PyLong_Type || rtp == &PyTuple_Type)) {
        int scalar_fmt = trace_classify_const_mv_fmt(c, obj_val);
        if (scalar_fmt == _PyJIT_BUF_FMT_ANY) {
            scalar_fmt = trace_logged_mv_fmt(c, obj_val, 0);
        }
        if (scalar_fmt == _PyJIT_BUF_FMT_ANY && trace_val_is_float(c, val_val)) {
            scalar_fmt = _PyJIT_BUF_FMT_F64;
        }
        if (scalar_fmt != _PyJIT_BUF_FMT_ANY) {
            if (rtp == &PyLong_Type) {
                int r1d = _PyTraceExpand_EmitBuffer1DSet(
                    c, ltp, scalar_fmt, obj_val, key_val, val_val);
                if (r1d <= 0 || failed(c)) {
                    return r1d < 0 ? -1 : 0;
                }
            }
            else {
                _PyJitEmitSink sink = trace_make_intrinsic_sink(c);
                if (_PyJitIntrinsic_EmitBufferScalarSet(
                        &sink, _PyJIT_BUF_KIND_MEMVIEW_2D, scalar_fmt,
                        obj_val, key_val, val_val,
                        _PyJIT_NO_REF, _PyJIT_NO_REF, -1, -1) < 0 || failed(c)) {
                    return -1;
                }
            }
            c->w.effect = 1;
            *out_payload = _PyJIT_NO_REF;
            return 1;
        }
        return 0;
    }
    if (_PyType_IsNativeBufferStoreEligible(ltp) && rtp == &PyLong_Type &&
        ltp->tp_version_tag != 0)
    {
        int r1d = _PyTraceExpand_EmitBuffer1DSet(
            c, ltp, _PyJIT_BUF_FMT_ANY, obj_val, key_val, val_val);
        if (r1d < 0 || failed(c)) {
            return -1;
        }
        if (r1d > 0) {
            c->w.effect = 1;
            *out_payload = _PyJIT_NO_REF;
            return 1;
        }
        /* Guard exact receiver type/version before calling obj.BufferSet1D so
         * pure-C buffer subclasses overriding __setitem__ are never bypassed. */
        if (_PyTraceExpand_KindGuard(c, obj_val, _PyJIT_KIND_OBJECT,
                                     c->w.entry->word) < 0)
        {
            return -1;
        }
        _PyJitRef obj_p = emit_node(c, _PyJitB_val_AsObject(obj_val),
                                    _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                                    _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef tp = emit_node(
            c, _PyJitB_obj_LoadField(obj_p, _PyJIT_NO_REF,
                                     _PyJIT_FIELD_Object_type, -1),
            _PyJIT_REP_NONE, _PyJIT_OWN_NONE,
            _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef ver = emit_node(
            c, _PyJitB_obj_LoadField(tp, _PyJIT_NO_REF,
                                     _PyJIT_FIELD_Type_version, -1),
            _PyJIT_REP_NONE, _PyJIT_OWN_NONE,
            _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        uint8_t vrep = _PyJitIR_Span(c->ir).ins[ver].rep;
        _PyJitRef tp_ok = emit_node(
            c, _PyJitB_arith_Eq(ver, konst(c, vrep, (int64_t)ltp->tp_version_tag)),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
            _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, tp_ok, 1, 0) < 0) {
            return -1;
        }
        uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE,
                                               c->w.entry->word);
        if (failed(c)) {
            return -1;
        }
        _PyJitRef bargs[3] = { obj_val, key_val, val_val };
        (void)emit(c, _PyJIT_OP_obj_BufferSet1D, _PyJIT_REP_NONE,
                   _PyJIT_OWN_NONE, _PyJIT_NO_REF, snap, 0, 0, bargs, 3);
        if (failed(c)) {
            return -1;
        }
        c->w.effect = 1;
        *out_payload = _PyJIT_NO_REF;
        return 1;
    }
    return 0;
}

static int
trace_try_inline_buffer_getitem(compiler *c, PyTypeObject *ltp,
                                PyTypeObject *rtp, _PyJitRef obj_val,
                                _PyJitRef key_val, _PyJitRef *out_payload)
{
    if ((ltp == &PyBytes_Type || ltp == &PyByteArray_Type) &&
        rtp == &PyLong_Type) {
        _PyJitRef res = _PyJIT_NO_REF;
        int r1d = _PyTraceExpand_EmitBuffer1DGet(
            c, ltp, _PyJIT_BUF_FMT_U8, obj_val, key_val, -1, &res);
        if (r1d <= 0 || failed(c)) {
            return r1d < 0 ? -1 : 0;
        }
        *out_payload = res;
        return 1;
    }
    if (ltp == &PyMemoryView_Type &&
        (rtp == &PyLong_Type || rtp == &PyTuple_Type)) {
        int scalar_fmt = trace_classify_const_mv_fmt(c, obj_val);
        if (scalar_fmt == _PyJIT_BUF_FMT_ANY) {
            scalar_fmt = trace_logged_mv_fmt(c, obj_val, 1);
        }
        if (scalar_fmt != _PyJIT_BUF_FMT_ANY) {
            _PyJitRef res = _PyJIT_NO_REF;
            if (rtp == &PyLong_Type) {
                int r1d = _PyTraceExpand_EmitBuffer1DGet(
                    c, ltp, scalar_fmt, obj_val, key_val, -1, &res);
                if (r1d <= 0 || failed(c)) {
                    return r1d < 0 ? -1 : 0;
                }
            }
            else {
                _PyJitEmitSink sink = trace_make_intrinsic_sink(c);
                if (_PyJitIntrinsic_EmitBufferScalarGet(
                        &sink, _PyJIT_BUF_KIND_MEMVIEW_2D, scalar_fmt,
                        obj_val, key_val, -1, -1, -1, &res) < 0 || failed(c)) {
                    return -1;
                }
            }
            *out_payload = res;
            return 1;
        }
    }
    if (rtp == &PyLong_Type && ltp->tp_version_tag != 0 &&
        _PyType_IsNativeBufferLoadEligible(ltp))
    {
        int dst = (int)IR_A(c->act.words[c->w.entry->word]);
        _PyJitRef res = _PyJIT_NO_REF;
        int r1d = _PyTraceExpand_EmitBuffer1DGet(
            c, ltp, _PyJIT_BUF_FMT_ANY, obj_val, key_val, dst, &res);
        if (r1d < 0 || failed(c)) {
            return -1;
        }
        if (r1d > 0) {
            *out_payload = res;
            return 1;
        }
    }
    return 0;
}

static int
trace_classify_set_add_key(compiler *c, _PyJitRef key_val)
{
    int64_t kword = 0;
    if (trace_resolve_const_word(c, key_val, &kword)) {
        PyValueBorrow kv = { (uintptr_t)kword };
        if (PyValue_IsInlineInt(kv)) {
            return PyValue_InlineInt64(kv) >= 0 ? 1 : -1;
        }
        if (PyValue_IsObject(kv) &&
            PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(kv))) {
            return 0;
        }
        return -1;
    }
    const _PyJitFacts *facts = _PyTraceEmit_Facts(c->em);
    uint32_t at = _PyJitIR_NIns(c->ir);
    if (_PyJitFacts_Decide(facts, _PyJIT_FACT_INLINE_INT, NULL,
                           key_val, at) == 1 ||
        kind_of(c, key_val) == _PyJIT_KIND_INT) {
        return 1;
    }
    if (_PyJitFacts_Decide(facts, _PyJIT_FACT_EXACT, &PyUnicode_Type,
                           key_val, at) == 1) {
        return 0;
    }
    for (int m = 0; m < c->w.entry->nfacts; m++) {
        const _PyTraceFact *f = &c->w.entry->facts[m];
        if (f->operand == ROP_LOG_CALL_ELEMENT) {
            if (f->tag == _PyTrace_TAG_INT) {
                return 1;
            }
            if (f->type == (uintptr_t)&PyUnicode_Type) {
                return 0;
            }
        }
    }
    return -1;
}

static int
trace_emit_matched_intrinsic(compiler *c, const _PyJitIntrinsicMatch *match,
                             const _PyJitRef *args, int arg_n,
                             int is_bound_cfunc, int is_bound2,
                             _PyJitRef *out_payload)
{
    _PyJitEmitSink sink = trace_make_intrinsic_sink(c);
    _PyJitRef res = _PyJIT_NO_REF;
    switch (match->desc->id) {
        case _PyJIT_INTRIN_SET_ADD: {
            int is_int51 = trace_classify_set_add_key(c, args[2]);
            if (is_int51 < 0) {
                return 0;
            }
            if (trace_guard_expected_meth(c, args[0], match->meth) < 0 ||
                (is_bound_cfunc && trace_guard_present(c, args[1]) < 0) ||
                _PyJitIntrinsic_EmitSetAdd(&sink, is_int51,
                                           args[1], args[2], &res) < 0) {
                return -1;
            }
            c->w.effect = 1;
            break;
        }
        case _PyJIT_INTRIN_DEQUE_APPEND:
            if (trace_guard_expected_meth(c, args[0], match->meth) < 0 ||
                (is_bound_cfunc && trace_guard_present(c, args[1]) < 0) ||
                _PyJitIntrinsic_EmitDequeAppend(&sink, &match->deque_append,
                                                args[1], args[2], &res) < 0) {
                return -1;
            }
            c->w.effect = 1;
            break;
        case _PyJIT_INTRIN_LIST_APPEND:
            if (trace_guard_expected_meth(c, args[0], match->meth) < 0 ||
                (is_bound_cfunc && trace_guard_present(c, args[1]) < 0) ||
                _PyJitIntrinsic_EmitListAppend(&sink, args[1], args[2],
                                               &res) < 0) {
                return -1;
            }
            c->w.effect = 1;
            break;
        case _PyJIT_INTRIN_LIST_POP0:
            if (trace_guard_expected_meth(c, args[0], match->meth) < 0 ||
                (is_bound_cfunc && trace_guard_present(c, args[1]) < 0) ||
                _PyJitIntrinsic_EmitListPop0(&sink, args[1], &res) < 0) {
                return -1;
            }
            c->w.effect = 1;
            break;
        case _PyJIT_INTRIN_DICT_GET: {
            PyObject *const_ko = NULL;
            Py_hash_t const_hash = -1;
            int kkind = trace_classify_dict_key(c, args[1], args[2],
                                                &const_ko, &const_hash);
            if (kkind < 0) {
                return 0;
            }
            _PyJitRef def_val = (arg_n == 2)
                ? args[3]
                : konst(c, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None));
            int allow_sub = trace_dict_wants_subclass(c, args[1]);
            if (trace_guard_expected_meth(c, args[0], match->meth) < 0 ||
                (is_bound_cfunc && trace_guard_present(c, args[1]) < 0) ||
                _PyJitIntrinsic_EmitDictGetHit(&sink, kkind, allow_sub,
                                               args[1], args[2],
                                               def_val, const_ko, const_hash,
                                               &res) < 0) {
                return -1;
            }
            break;
        }
#ifdef _Py_COMPACT_ASCII_OBJECT
        case _PyJIT_INTRIN_STR_STARTSWITH:
        case _PyJIT_INTRIN_STR_ENDSWITH: {
            const uint8_t *const_pat = NULL;
            Py_ssize_t const_pat_len = -1;
            int64_t pword = 0;
            if (trace_resolve_const_word(c, args[2], &pword)) {
                PyValueBorrow pv = { (uintptr_t)pword };
                if (!PyValue_IsObject(pv)) {
                    return 0;
                }
                PyObject *po = PyValue_AsKnownObjectBorrow(pv);
                if (!PyUnicode_CheckExact(po) ||
                    !PyUnicode_IS_COMPACT_ASCII(po)) {
                    return 0;
                }
                Py_ssize_t plen = PyUnicode_GET_LENGTH(po);
                if (plen > 16) {
                    return 0;
                }
                const_pat = (const uint8_t *)((const PyASCIIObject *)po + 1);
                const_pat_len = plen;
            }
            int is_suffix = (match->desc->id == _PyJIT_INTRIN_STR_ENDSWITH);
            if (trace_guard_expected_meth(c, args[0], match->meth) < 0 ||
                (is_bound_cfunc && trace_guard_present(c, args[1]) < 0) ||
                _PyJitIntrinsic_EmitStrAffix(&sink, NULL, is_suffix, args[1], args[2],
                                             const_pat, const_pat_len,
                                             &res) < 0) {
                return -1;
            }
            break;
        }
#endif
        case _PyJIT_INTRIN_ISINSTANCE: {
            _PyJitRef x_val = is_bound2 ? args[1] : args[2];
            _PyJitRef cls_val = is_bound2 ? args[2] : args[3];
            const PyTypeObject *expected_types[4] = {NULL, NULL, NULL, NULL};
            int ntypes = 0;
            int cls_known = 0;
            int use_tuple2 = 0;
            int64_t cword = 0;
            if (trace_resolve_const_word(c, cls_val, &cword)) {
                PyValueBorrow cv = {(uintptr_t)cword};
                if (!PyValue_IsObject(cv)) {
                    return 0;
                }
                PyObject *co = PyValue_AsKnownObjectBorrow(cv);
                if (Py_IS_TYPE(co, &PyType_Type)) {
                    const PyTypeObject *ctp = (const PyTypeObject *)co;
                    if (ctp->tp_primary_depth < 1 ||
                        ctp->tp_primary_depth > _Py_PRIMARY_SUPERS_DEPTH) {
                        return 0;
                    }
                    if (_PyJitType_HasImmutableClass(ctp) &&
                        _Py_IsImmortal(co)) {
                        expected_types[0] = ctp;
                        ntypes = 1;
                        cls_known = 1;
                    }
                }
                else if (PyType_Check(co) &&
                         _PyType_HasPlainInstanceCheckFast(Py_TYPE(co)))
                {
                    const PyTypeObject *ctp = (const PyTypeObject *)co;
                    if (ctp->tp_primary_depth < 1 ||
                        ctp->tp_primary_depth > _Py_PRIMARY_SUPERS_DEPTH) {
                        return 0;
                    }
                }
                else if (PyTuple_CheckExact(co)) {
                    Py_ssize_t n = PyTuple_GET_SIZE(co);
                    int all_const = (n >= 1 && n <= 4);
                    for (Py_ssize_t i = 0; all_const && i < n; i++) {
                        PyValueBorrow iv = PyTuple_GET_VALUE(co, i);
                        if (!PyValue_IsObject(iv)) {
                            all_const = 0;
                            break;
                        }
                        PyObject *io = PyValue_AsKnownObjectBorrow(iv);
                        if (!Py_IS_TYPE(io, &PyType_Type)) {
                            all_const = 0;
                            break;
                        }
                        const PyTypeObject *ctp = (const PyTypeObject *)io;
                        if (!_PyJitType_HasImmutableClass(ctp) ||
                            !_Py_IsImmortal(io) ||
                            ctp->tp_primary_depth < 1 ||
                            ctp->tp_primary_depth > _Py_PRIMARY_SUPERS_DEPTH) {
                            all_const = 0;
                            break;
                        }
                        expected_types[i] = ctp;
                    }
                    if (all_const) {
                        ntypes = (int)n;
                        cls_known = 1;
                    }
                    else if (n == 2) {
                        use_tuple2 = 1;
                    }
                    else {
                        return 0;
                    }
                }
                else {
                    return 0;
                }
            }
            else {
                const _PyJitFacts *facts = _PyTraceEmit_Facts(c->em);
                uint32_t at = _PyJitIR_NIns(c->ir);
                const PyTypeObject *kt =
                    (const PyTypeObject *)_PyJitFacts_Type(facts, cls_val, at);
                if (kt == &PyTuple_Type) {
                    use_tuple2 = 1;
                }
                else if (kt != NULL && kt != &PyType_Type &&
                         (kt->tp_flags & Py_TPFLAGS_TYPE_SUBCLASS) == 0)
                {
                    return 0;
                }
                else if (kt == NULL &&
                         _PyJitFacts_Decide(facts, _PyJIT_FACT_OBJECT,
                                            NULL, cls_val, at) == 0)
                {
                    return 0;
                }
            }
            if (!is_bound2 &&
                trace_guard_expected_meth(c, args[0], match->meth) < 0) {
                return -1;
            }
            int x_kind = trace_isinstance_x_kind(c, x_val);
            if (use_tuple2) {
                if (_PyJitIntrinsic_EmitIsInstanceTuple2(
                        &sink, x_kind, x_val, cls_val, &res) < 0) {
                    return -1;
                }
            }
            else if (_PyJitIntrinsic_EmitIsInstance(
                         &sink, x_kind, x_val, cls_val,
                         expected_types, ntypes, cls_known, &res) < 0) {
                return -1;
            }
            break;
        }
        default:
            return 0;
    }
    if (failed(c)) {
        return -1;
    }
    *out_payload = res;
    return 1;
}
#endif

int
_PyTraceExpand_TryInlineCallCases(compiler *c, const _PyJitTplOp *op,
                                  const _PyJitRef *args, int n,
                                  int chosen, _PyJitRef *out_payload,
                                  _PyJitRef *out_second)
{
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    *out_second = _PyJIT_NO_REF;
    if (c->w.effect || (c->lp.side && c->w.k == 0)) {
        return 0;
    }
    if (c->w.tpl - _PyJit_Templates >= ROP_NUM_ARMS) {
        return 0;
    }
    int handler = (int)(ROP_FIRST_HANDLER + (c->w.tpl - _PyJit_Templates));
    int arm = _PyIR_DeclaredArm(handler);
    if (op->op == _PyJIT_OP_obj_IndexedStep && n >= 2 &&
        arm == ROP_HANDLER_ForIter_Indexed) {
        return trace_try_inline_indexed_step(c, args[0], args[1], chosen,
                                             out_payload, out_second);
    }
    if (chosen != 0) {
        return 0;
    }
    if (op->op == _PyJIT_OP_call_PushPlan && c->w.inlining) {
        return _PyTraceVFrame_TryPushPlan(c, op, args, n, out_payload);
    }
    if (op->op == _PyJIT_OP_obj_DictStore && n == 3 &&
        arm == ROP_HANDLER_SetItem_Dict) {
        int allow_sub = trace_dict_wants_subclass(c, args[0]);
        return trace_try_inline_dict_store(c, args[0], args[1], args[2],
                                           allow_sub, out_payload);
    }
    if ((op->op == _PyJIT_OP_obj_ValueSetItem && n == 3 &&
         arm == ROP_HANDLER_SetItem_Generic) ||
        (op->op == _PyJIT_OP_obj_Subscript && n == 2 &&
         arm == ROP_HANDLER_GetItem_Generic)) {
        const _PyFbHeader *fh = _PyTraceExpand_FbEntry(c);
        if (fh == NULL) {
            const _PyIRWord *wp = &c->act.words[c->w.entry->word];
            if (IR_D(wp[0]) != IR_FB_SHARED) {
                fh = _PyIR_FbEntry(c->act.words, (uint32_t)IR_D(wp[0]));
            }
        }
        PyTypeObject *ltp = NULL;
        PyTypeObject *rtp = NULL;
        if (fh != NULL && fh->kind == FB_BINARY) {
            const _PyFbBinary *fb = (const _PyFbBinary *)fh;
            ltp = fb->lhs_version != 0
                ? _PyType_LookupByVersion(fb->lhs_version) : NULL;
            if (ltp != NULL && ltp->tp_version_tag != fb->lhs_version) {
                ltp = NULL;
            }
            rtp = fb->rhs_version != 0
                ? _PyType_LookupByVersion(fb->rhs_version) : NULL;
            if (rtp != NULL && rtp->tp_version_tag != fb->rhs_version) {
                rtp = NULL;
            }
        }
        int obj_fallback = (op->op == _PyJIT_OP_obj_ValueSetItem) ? 0 : 1;
        int key_fallback = (op->op == _PyJIT_OP_obj_ValueSetItem) ? 1 : 2;
        if (ltp == NULL) {
            ltp = trace_logged_operand_type(c, args[0], obj_fallback);
        }
        if (rtp == NULL) {
            rtp = trace_logged_operand_type(c, args[1], key_fallback);
        }
        if (op->op == _PyJIT_OP_obj_ValueSetItem) {
            if (ltp == &PyDict_Type && !trace_dict_wants_subclass(c, args[0])) {
                /* SetItem.Generic has not checked DictAssignSlot, so never
                 * widen to dict subclasses on stale feedback during cooldown. */
                return trace_try_inline_dict_store(
                    c, args[0], args[1], args[2], 0, out_payload);
            }
            if (ltp != NULL && rtp != NULL) {
                return trace_try_inline_buffer_setitem(
                    c, ltp, rtp, args[0], args[1], args[2], out_payload);
            }
        }
        else if (ltp != NULL && rtp != NULL) {
            return trace_try_inline_buffer_getitem(
                c, ltp, rtp, args[0], args[1], out_payload);
        }
        return 0;
    }
    if (op->op == _PyJIT_OP_call_ClassValues && n == 4 &&
        arm == ROP_HANDLER_Call_BuiltinClass) {
        return try_inline_int_call(c, args, out_payload);
    }
    if (op->op == _PyJIT_OP_call_Bound2 && n == 3 &&
        arm == ROP_HANDLER_Call_Bound2) {
        const _PyFbHeader *fh = _PyTraceExpand_FbEntry(c);
        if (fh == NULL) {
            const _PyIRWord *wp = &c->act.words[c->w.entry->word];
            if (IR_D(wp[0]) != IR_FB_SHARED) {
                fh = _PyIR_FbEntry(c->act.words, (uint32_t)IR_D(wp[0]));
            }
        }
        const _PyFbCall *cfb = (fh != NULL && fh->kind == FB_CALL)
            ? (const _PyFbCall *)fh : NULL;
        PyInterpreterState *interp = _PyInterpreterState_GET();
        _PyJitIntrinsicMatch match;
        if (_PyJitIntrinsic_Match(interp, _PyJIT_INTRIN_TRACE,
                                  _PyJIT_INTRIN_BOUND2, 2, c->ir, args[0],
                                  cfb, &match)) {
            return trace_emit_matched_intrinsic(c, &match, args, 2,
                                                0, 1, out_payload);
        }
        return 0;
    }
    if (op->op < _PyJIT_OP_call_CValue0 || op->op > _PyJIT_OP_call_CValue2) {
        return 0;
    }
    int arg_n = (int)(op->op - _PyJIT_OP_call_CValue0);
    if (n != arg_n + 2) {
        return 0;
    }
    int is_descr = (arm == ROP_HANDLER_Call_DescriptorFast ||
                    arm == ROP_HANDLER_Call_DescriptorFastKeywords);
    int is_bound_cfunc = (arm == ROP_HANDLER_Call_BuiltinFast ||
                          arm == ROP_HANDLER_Call_BuiltinFastKeywords);
    if (!is_descr && !is_bound_cfunc) {
        return 0;
    }
    const _PyFbHeader *fh = _PyTraceExpand_FbEntry(c);
    const _PyIRWord *wp = &c->act.words[c->w.entry->word];
    if (fh == NULL) {
        if (IR_D(wp[0]) != IR_FB_SHARED) {
            fh = _PyIR_FbEntry(c->act.words, (uint32_t)IR_D(wp[0]));
        }
    }
    const _PyFbCall *cfb = (fh != NULL && fh->kind == FB_CALL)
        ? (const _PyFbCall *)fh : NULL;
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyJitIntrinsicMatch match;
    if (is_descr) {
        if (!_PyJitIntrinsic_Match(interp, _PyJIT_INTRIN_TRACE,
                                   _PyJIT_INTRIN_DESCR_FAST, arg_n, c->ir, args[0],
                                   cfb, &match) &&
            !(arg_n == 1 &&
              _PyJitIntrinsic_Match(interp, _PyJIT_INTRIN_TRACE,
                                    _PyJIT_INTRIN_DESCR_EXT, 1, c->ir, args[0],
                                    cfb, &match))) {
            return 0;
        }
    }
    else {
        int allow_builtin = !_PyIR_CallHasSelf(wp[0]);
        if (allow_builtin &&
            _PyJitIntrinsic_Match(interp, _PyJIT_INTRIN_TRACE,
                                  _PyJIT_INTRIN_BUILTIN_FAST, arg_n, c->ir, args[0],
                                  cfb, &match)) {
            return trace_emit_matched_intrinsic(c, &match, args, arg_n,
                                                0, 0, out_payload);
        }
        if (!_PyJitIntrinsic_Match(interp, _PyJIT_INTRIN_TRACE,
                                   _PyJIT_INTRIN_BOUND_CFUNC, arg_n, c->ir, args[0],
                                   cfb, &match)) {
            return 0;
        }
    }
    return trace_emit_matched_intrinsic(c, &match, args, arg_n,
                                        is_bound_cfunc, 0, out_payload);
#else
    (void)c; (void)op; (void)args; (void)n; (void)chosen; (void)out_payload;
    *out_second = _PyJIT_NO_REF;
    return 0;
#endif
}

#endif
