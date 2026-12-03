/* The template walker of the log compiler (pyjit/design/jit.md §6.3).

   A word's template (Python/generated_trace_templates.h, which
   Tools/cases_generator/rop_templates.py writes from the arm's own .rop
   body) is expanded with abstract values.  An op whose operands are
   constants folds; a test whose facts the trace knows folds; every other op
   becomes a trace instruction (Include/internal/pycore_trace_ir.h) through
   the emitter.  At each case edge the walker follows the edge the log took,
   and the edges it did not take become guards whose snapshot resumes before
   the word, or inside it through a continuation.  Homes, snapshots and the
   frames of inlined calls are the frame model's (Python/trace_state.c). */

#include "Python.h"
#include "pycore_ceval.h"         // _PyEval_StaticWords
#include "pycore_finalizer_queue.h" // _PY_FINALIZERS_PENDING_BIT
#include "pycore_frame.h"
#include "pycore_object.h"

#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject()
#include "pycore_trace.h"        // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING && defined(_PY_JIT_SUPPORTED)

#define _PyTRACE_TPL_TABLES   // the template tables are defined here
#include "trace_build.h"

static uint16_t cont_snapshot(compiler *c, int start, int block, int op, int ncase,
                              _PyTraceRef payload);
static const _PyTraceFact *logged_fact_of(compiler *c, _PyTraceRef r);

/* ---- Guards ----------------------------------------------------------- */

/* Per-operand admission (jit.md 6.8): a test row with sufficient(...) sets,
 * one of which the logged operands satisfy, is admitted by a kind guard per
 * operand, its logged tag's, whose fact implies (lib/facts.rop) what the set
 * requires of it and is one the sets name for that operand.  An operand
 * whose facts the trace knows gets none.  The set then holds by facts, so
 * the guard rule drops the joint guard, and the row's joint test is dead:
 * val.FloatOperands of two inline floats becomes two float guards, or one
 * when the other operand is a known float.  An inline int, which no set
 * names, keeps the joint test, which admits an int or a float there.  Of
 * the sets the log satisfies, the one that needs the fewest guards.  Before
 * the word's effects only, as require() admits.  0, or -1 */
static int
admit_operands(compiler *c, _PyTraceRef cond)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[c->ir->ins[cond].op];
    int nargs = c->ir->ins[cond].nargs;
    if (info->nsufficient == 0 || c->w.effect || nargs > _PyTRACE_MAX_ARGS) {
        return 0;
    }
    /* Emission may move the operand pool */
    _PyTraceRef args[_PyTRACE_MAX_ARGS];
    memcpy(args, _PyTraceIR_Operands(c->ir, &c->ir->ins[cond]), nargs * sizeof(args[0]));
    const _PyTraceFacts *facts = _PyTraceEmit_Facts(c->em);
    uint32_t at = c->ir->nins;
    int best_guards = nargs + 1;
    int need[_PyTRACE_MAX_ARGS] = {0};
    uint32_t named[_PyTRACE_MAX_ARGS] = {0};
    for (int i = 0; i < info->nsufficient; i++) {
        if (info->sufficient[i].arg < nargs) {
            named[info->sufficient[i].arg] |= info->sufficient[i].facts;
        }
    }
    for (int i = 0; i < info->nsufficient;) {
        int set = info->sufficient[i].set, ok = 1, guards = 0;
        int set_need[_PyTRACE_MAX_ARGS] = {0};
        for (; i < info->nsufficient && info->sufficient[i].set == set; i++) {
            int arg = info->sufficient[i].arg;
            for (int b = 0; ok && arg < nargs && b < _PyTRACE_FACT_COUNT; b++) {
                if (!(info->sufficient[i].facts & _PyTRACE_FACT_BIT(b)) ||
                    _PyTraceFacts_Decide(facts, b, NULL, args[arg], at) == 1) {
                    continue;
                }
                const _PyTraceFact *f = logged_fact_of(c, args[arg]);
                int fact = kind_fact(f == NULL ? _PyTRACE_KIND_ANY : tag_kind(f->tag));
                if (fact < 0 || !(named[arg] & _PyTRACE_FACT_BIT(fact)) ||
                    !(_PyTrace_Facts[fact].implies & _PyTRACE_FACT_BIT(b))) {
                    ok = 0;
                    break;
                }
                guards += set_need[arg] == 0;
                set_need[arg] = tag_kind(f->tag);
            }
        }
        if (ok && guards < best_guards) {
            best_guards = guards;
            memcpy(need, set_need, sizeof(need));
        }
    }
    for (int a = 0; best_guards <= nargs && a < nargs; a++) {
        if (need[a] != 0 && _PyTraceExpand_KindGuard(c, args[a], need[a], c->w.entry->word) < 0) {
            return -1;
        }
    }
    return 0;
}

/* Guard that Bool cond is want; the guard resumes before the word, or with
   cont inside it, from the template op being expanded */
int
_PyTraceExpand_GuardWith(compiler *c, _PyTraceRef cond, int want, int cont)
{
    if (is_const(c, cond)) {
        if ((const_value(c, cond) != 0) != want) {
            return refuse(c, "the logged path fails a test that folds");
        }
        return 0;
    }
    int truth = truth_of(c, cond);
    if (truth >= 0 && truth != want) {
        return refuse(c, "the logged path fails a test the trace has passed");
    }
    /* The guard rule's elision, before the guard's snapshot */
    if (_PyTraceEmit_GuardKnown(c->em, cond) == want) {
        if (_PyTraceIR_Elide(c->ir, cond, want) < 0) {
            return refuse(c, "no memory");
        }
        return 0;
    }
    if (want && !cont && admit_operands(c, cond) < 0) {
        return -1;
    }
    /* After an inlined return has delivered, the word's one test is the
     * finalizer queue's (Return.Empty's frame.FinalizersPending), whose cold
     * edge drains and ends the return: an exit at the caller's next word,
     * which drains after it writes the homes, does both */
    int delivered = c->w.returned && c->w.published;
    if (c->w.effect && !cont && !delivered) {
        return refuse(c, "a guard after the word's effects needs an out-of-line path");
    }
    _PyTraceRef test = cond;
    if (!want && c->ir->ins[cond].op == _PyTRACE_OP_arith_Ne) {
        /* The inverse compare, which the backend fuses with the guard */
        _PyTraceV_arith_Ne ne = _PyTraceV_arith_Ne_of(c->ir, cond);
        test = emit_node(c, _PyTraceB_arith_Eq(ne.a, ne.b), _PyTRACE_REP_NONE, 0,
                         _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    }
    else if (!want) {
        _PyTraceRef zero = konst(c, _PyTRACE_REP_BOOL, 0);
        test = emit_node(c, _PyTraceB_arith_Eq(cond, zero), _PyTRACE_REP_NONE, 0,
                         _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    }
    uint16_t snap = cont ? cont_snapshot(c, _PyTRACE_CONT_AT, c->w.cur_block, c->w.cur_op, -1,
                                         _PyTRACE_NO_REF)
                    : delivered ? _PyTraceState_Snapshot(c, _PyTRACE_SNAP_AT, c->w.next)
                    : _PyTraceState_Snapshot(c, _PyTRACE_SNAP_BEFORE, c->w.entry->word);
    if (failed(c)) {
        return -1;
    }
    /* The guard establishes cond's truth, and its tests' facts */
    emit_guard(c, test, snap);
    return failed(c) ? -1 : 0;
}

/* A guard of the word's tests: after a row that ran Python, its exit runs
   the template from the op that tests */
static int
guard(compiler *c, _PyTraceRef cond, int want)
{
    return _PyTraceExpand_GuardWith(c, cond, want, c->w.python && c->w.effect);
}

int
_PyTraceExpand_KindGuard(compiler *c, _PyTraceRef r, int kind, uint32_t word)
{
    int op, nargs;
    switch (kind) {
        case _PyTRACE_KIND_INT:
            op = _PyTRACE_TPL_GUARD_INT;
            nargs = _PyTRACE_TPL_GUARD_INT_ARGS;
            break;
        case _PyTRACE_KIND_FLOAT:
            op = _PyTRACE_TPL_GUARD_FLOAT;
            nargs = _PyTRACE_TPL_GUARD_FLOAT_ARGS;
            break;
        case _PyTRACE_KIND_INDEX:
            op = _PyTRACE_TPL_GUARD_INDEX;
            nargs = _PyTRACE_TPL_GUARD_INDEX_ARGS;
            break;
        case _PyTRACE_KIND_OBJECT:
            op = _PyTRACE_TPL_GUARD_OBJECT;
            nargs = _PyTRACE_TPL_GUARD_OBJECT_ARGS;
            break;
        default:
            return 0;
    }
    if (nargs == 0) {
        return 0;
    }
    _PyTraceRef args[2] = {r, r};
    if (kind == _PyTRACE_KIND_OBJECT) {
        /* val.IsObject tests a B, which is never NULL, but a home may be
         * (an unbound local): the word is guarded present first, so the
         * guarded word is an object as lib/facts.rop states the fact */
        _PyTraceRef present = emit_pure(c, _PyTRACE_OP_val_Present, _PyTRACE_REP_NONE, 0, 0,
                                        0, args, 1);
        uint16_t snap = _PyTraceState_Snapshot(c, _PyTRACE_SNAP_BEFORE, word);
        if (failed(c)) {
            return -1;
        }
        emit_guard(c, present, snap);
        if (failed(c)) {
            return -1;
        }
    }
    _PyTraceRef cond = emit_pure(c, op, _PyTRACE_REP_NONE, 0, 0, 0, args, nargs);
    uint16_t snap = _PyTraceState_Snapshot(c, _PyTRACE_SNAP_BEFORE, word);
    if (failed(c)) {
        return -1;
    }
    emit_guard(c, cond, snap);
    return failed(c) ? -1 : 0;
}


/* The logged tag of the operand at position, or 0 */
static int
logged_tag(compiler *c, int position)
{
    for (int i = 0; i < c->w.entry->nfacts; i++) {
        if (c->w.entry->facts[i].operand == position) {
            return c->w.entry->facts[i].tag;
        }
    }
    return 0;
}

static const _PyTraceFact *
logged_fact_of(compiler *c, _PyTraceRef r)
{
    for (int i = 0; i < c->w.nroots; i++) {
        if (c->w.root_ref[i] != r) {
            continue;
        }
        for (int j = 0; j < c->w.entry->nfacts; j++) {
            if (c->w.entry->facts[j].operand == c->w.root_pos[i]) {
                return &c->w.entry->facts[j];
            }
        }
    }
    return NULL;
}

static void
add_root(compiler *c, _PyTraceRef r, int position)
{
    if (c->w.nroots < MAX_ROOTS) {
        c->w.root_ref[c->w.nroots] = r;
        c->w.root_pos[c->w.nroots++] = (uint8_t)position;
    }
}

static int
root_of(compiler *c, _PyTraceRef r)
{
    for (int i = 0; i < c->w.nroots; i++) {
        if (c->w.root_ref[i] == r) {
            return c->w.root_pos[i];
        }
    }
    return -1;
}


/* The value of the home that operand i names */
static _PyTraceRef
read_home(compiler *c, int i)
{
    const _PyTraceTplOperand *o = TPL_OPERAND(c->w.tpl, i);
    /* A fact is of an operand's first home: a group's later parts have no
       logged tag */
    return _PyTraceState_ReadSlot(c, (int)c->w.opd[i], o->part == 0 ? logged_tag(c, o->position) : 0);
}

/* ---- Operands --------------------------------------------------------- */

void
_PyTraceExpand_DecodeOperands(compiler *c)
{
    const _PyIRWord *w = &c->act.words[c->w.entry->word];
    for (int i = 0; i < c->w.tpl->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(c->w.tpl, i);
        uint64_t v = field_bits(w, o->offset, o->bits);
        switch (o->kind) {
            case _PyTRACE_TPLOPD_HOME:
                c->w.opd[i] = v + o->part;
                c->w.opd_local[i] = o->local == 1 ||
                                  (o->local == 0 && ((w[0] >> o->flag) & 1));
                break;
            case _PyTRACE_TPLOPD_TARGET: {
                int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, (int64_t)(v << (64 - o->bits)),
                                                      64 - o->bits);
                c->w.opd[i] = (uint64_t)((int64_t)c->w.entry->word + 1 + d);
                break;
            }
            case _PyTRACE_TPLOPD_CALL_HOME:
                /* An element of a refined call list: borrowed only */
                c->w.opd[i] = (uint64_t)_PyIR_CallOperand(w, _PyIR_CallHasSelf(w[0]) + (int)o->offset - 1);
                c->w.opd_local[i] = 0;
                break;
            default:
                c->w.opd[i] = v;
        }
    }
}

static int
operand_of_kind(compiler *c, int kind)
{
    for (int i = 0; i < c->w.tpl->noperands; i++) {
        if (TPL_OPERAND(c->w.tpl, i)->kind == kind) {
            return i;
        }
    }
    return -1;
}

const _PyFbHeader *
_PyTraceExpand_FbEntry(compiler *c)
{
    int i = operand_of_kind(c, _PyTRACE_TPLOPD_FB);
    if (i < 0) {
        return NULL;
    }
    /* A generic call word whose log entered its callee has the record of
     * that callee in place of the site's entry */
    if (c->w.entry->callee != 0) {
        return &c->rd.callees[c->w.entry->callee - 1].h;
    }
    return _PyIR_FbEntry(c->act.words, (uint32_t)c->w.opd[i]);
}

/* A template operand as a trace value of rep */
static _PyTraceRef
arg_ref(compiler *c, const _PyTraceTplArg *a, uint8_t rep)
{
    switch (a->kind) {
        case _PyTRACE_TPLARG_VALUE: {
            _PyTraceRef r = c->w.val[a->index];
            /* A virtual frame's marker is its pointer to the frame rules
             * (Python/trace_vframe.c), which no instruction takes */
            if (r == _PyTRACE_NO_REF || (r >= REF_RECIPE && !is_vframe(r))) {
                (void)refuse(c, "value %u is not a trace value", a->index);
                return _PyTRACE_NO_REF;
            }
            return r;
        }
        case _PyTRACE_TPLARG_CONST:
            return konst(c, rep, c->consts[a->index]);
        case _PyTRACE_TPLARG_IMM:
            return konst(c, rep, (int64_t)c->w.opd[a->index]);
        case _PyTRACE_TPLARG_TARGET:
            return konst(c, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&c->act.words[c->w.opd[a->index]]);
        case _PyTRACE_TPLARG_FB:
            return konst(c, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)_PyTraceExpand_FbEntry(c));
        case _PyTRACE_TPLARG_THREAD:
            return c->thread;
        case _PyTRACE_TPLARG_FRAME:
            return c->act.frame;
        case _PyTRACE_TPLARG_SITE:
            return konst(c, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&c->act.words[c->w.entry->word]);
        case _PyTRACE_TPLARG_NEXT:
            return konst(c, _PyTRACE_REP_PTR,
                         (int64_t)(uintptr_t)&c->act.words[c->w.entry->word + _PyTraceExpand_WordLength(c)]);
        case _PyTRACE_TPLARG_HOME: {
            /* The callable's home of a binder that spends it (push_plan's
             * Src), which reads the frame: the flush before the row
             * stores the home there.  Only a failed call's path, which a
             * trace leaves by a continuation, closes other homes by
             * address */
            if (!c->w.inlining) {
                (void)refuse(c, "a retiring leaf's home");
                return _PyTRACE_NO_REF;
            }
            if (is_vframe(c->act.frame) && _PyTraceVFrame_Materialize(c) < 0) {
                return _PyTRACE_NO_REF;
            }
            _PyTraceRef base = emit_node(
                c, _PyTraceB_obj_LoadField(c->act.frame, _PyTRACE_NO_REF, _PyTRACE_FIELD_Frame_slots, -1),
                _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
            return emit_node(
                c, _PyTraceB_obj_AddressAt(base, konst(c, _PyTRACE_REP_I64,
                                                       (int64_t)(c->w.opd[a->index] * sizeof(PyValue)))),
                _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        }
        case _PyTRACE_TPLARG_NULL:
            return konst(c, _PyTRACE_REP_WORD, 0);
        case _PyTRACE_TPLARG_NAME:
            /* The code keeps its names while the trace runs it */
            return konst(c, _PyTRACE_REP_PTR,
                         (int64_t)(uintptr_t)_PyTrace_NameAt(c->act.code, c->w.opd[a->index]));
    }
    (void)refuse(c, "an operand of kind %u", a->kind);
    return _PyTRACE_NO_REF;
}

/* The ownership of a template value defined by a row: an owner, a word
 * that owns no count (its row ensures an inline kind), or a borrow */
static uint8_t
own_of(compiler *c, int value, uint8_t rep, _PyTraceRef *keeper)
{
    *keeper = _PyTRACE_NO_REF;
    if (rep != _PyTRACE_REP_WORD) {
        return _PyTRACE_OWN_NONE;
    }
    uint16_t v = value == _PyTRACE_TPL_NO_VALUE ? 0 : TPL_VALUE(c->w.tpl, value);
    int kind = _PyTRACE_TPLV_KIND(v);
    if (kind == _PyTRACE_KIND_INT || kind == _PyTRACE_KIND_FLOAT ||
        kind == _PyTRACE_KIND_INDEX) {
        return _PyTRACE_OWN_UNCOUNTED;
    }
    if (_PyTRACE_TPLV_OWNED(v)) {
        return _PyTRACE_OWN_OWNED;
    }
    *keeper = c->act.frame;
    return _PyTRACE_OWN_BORROWED;
}

/* ---- Spans ------------------------------------------------------------ */

/* A span operand's count is a constant of the word, so the compiler
 * expands a span's ops once per element, with the homes the word names
 * (jit.md §6.3) */

/* The index of span operand i's first element among the word's spans */
static int
span_first(compiler *c, int i)
{
    int first = 0;
    for (int p = TPL_OPERAND(c->w.tpl, i)->prior; p != _PyTRACE_TPL_NO_OPERAND;
         p = TPL_OPERAND(c->w.tpl, p)->prior) {
        first += (int)c->w.opd[p];
    }
    return first;
}

/* The slot of element j of span operand i (_PyRopSpan_Slot) */
static int
span_slot(compiler *c, int i, int j)
{
    const _PyTraceTplOperand *o = TPL_OPERAND(c->w.tpl, i);
    return _PyIR_SpanElementAt(&c->act.words[c->w.entry->word], o->nhead, o->fixed,
                               span_first(c, i) + j);
}

/* A constant operand of a span op */
static int
span_const(compiler *c, const _PyTraceTplOp *op, int k, int64_t *v)
{
    _PyTraceRef r = arg_ref(c, TPL_ARG(c->w.tpl, op, k), _PyTRACE_REP_SIZE);
    if (failed(c)) {
        return -1;
    }
    if (!is_const(c, r)) {
        return refuse(c, "a span op's index or count is not a constant");
    }
    *v = const_value(c, r);
    return 0;
}

/* The owner of a span's home, which the word takes: a local keeps its
 * binding and the word takes a count of its own, a temporary gives its own
 * and its home is cleared (_PyEval_rop_take_items) */
static _PyTraceRef
take_slot(compiler *c, int slot)
{
    _PyTraceRef r = _PyTraceState_ReadSlot(c, slot, 0);
    if (failed(c)) {
        return _PyTRACE_NO_REF;
    }
    if (slot < _PyCode_IRFixed(c->act.code)) {
        if (!uncounted(c, r)) {
            _PyTraceRef h = r;
            r = emit_node(c, _PyTraceB_own_Dup(h), _PyTRACE_REP_WORD, _PyTRACE_OWN_OWNED,
                          _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        }
    }
    else {
        if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
            (void)refuse(c, "a take of a home the trace does not own");
            return _PyTRACE_NO_REF;
        }
        _PyTraceState_SetHome(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
    }
    pending_add(c, r);
    c->w.effect = 1;
    return failed(c) ? _PyTRACE_NO_REF : r;
}

/* A binder (push_plan) moved the call's temporaries into the frame it
 * pushed, the callable's home and the operands that are not locals, and
 * counted the locals: the temporaries' homes are empty, as it leaves them */
static void
binder_took_operands(compiler *c)
{
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    if (!(head[0] & IR_F_LOCAL_B)) {
        _PyTraceState_SetHome(c, (int)IR_B(head[0]), konst(c, _PyTRACE_REP_WORD, 0));
    }
    int n = _PyIR_CallSlotOperands(head[0]);
    for (int i = 0; i < n; i++) {
        if (!_PyIR_CallOperandIsLocal(head, i)) {
            _PyTraceState_SetHome(c, _PyIR_CallOperand(head, i), konst(c, _PyTRACE_REP_WORD, 0));
        }
    }
}

/* own.TakeRange %o, L.f[%d], s[%first], %n: the owners of n elements of
 * span s, each into an element of the new object's array */
/* The slot of operand i of the call word, and whether it is a local's
 * (_PyRop_TakeRange's reading of the operand words) */
static int
call_operand_slot(compiler *c, int i, int *local)
{
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    _PyIRWord ops = head[1 + i / IR_OPERANDS_PER_WORD];
    int k = i % IR_OPERANDS_PER_WORD;
    *local = (ops & (IR_F_LOCAL_A << k)) != 0;
    return (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
}

/* The owner of a call operand's home, which the word takes: a local keeps
 * its binding and the word takes a count of its own, a temporary gives its
 * own and its home is cleared (own.Take) */
static _PyTraceRef
take_call_operand(compiler *c, int slot, int local)
{
    _PyTraceRef r = _PyTraceState_ReadSlot(c, slot, 0);
    if (failed(c)) {
        return _PyTRACE_NO_REF;
    }
    if (local) {
        if (!uncounted(c, r)) {
            _PyTraceRef h = r;
            r = emit_node(c, _PyTraceB_own_Dup(h), _PyTRACE_REP_WORD, _PyTRACE_OWN_OWNED,
                          _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        }
    }
    else {
        if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
            (void)refuse(c, "a take of a home the trace does not own");
            return _PyTRACE_NO_REF;
        }
        _PyTraceState_SetHome(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
    }
    pending_add(c, r);
    c->w.effect = 1;
    return failed(c) ? _PyTRACE_NO_REF : r;
}

static int
expand_take_range(compiler *c, const _PyTraceTplOp *op)
{
    _PyTraceRef o = arg_ref(c, TPL_ARG(c->w.tpl, op, 0), _PyTRACE_REP_PTR);
    int64_t d, first, n;
    if (failed(c) || span_const(c, op, 1, &d) < 0 || span_const(c, op, 2, &first) < 0 ||
        span_const(c, op, 3, &n) < 0) {
        return -1;
    }
    if (op->flags == _PyTRACE_TPL_NO_OPERAND) {
        /* The call's operands first .. first + n - 1 (an Args) */
        int operands = _PyIR_CallSlotOperands(c->act.words[c->w.entry->word]);
        if (first < 0 || n < 0 || first + n > operands) {
            return refuse(c, "own.TakeRange of operands %lld..%lld of a call of %d",
                          (long long)first, (long long)(first + n), operands);
        }
        for (int64_t i = 0; i < n; i++) {
            int local;
            int slot = call_operand_slot(c, (int)(first + i), &local);
            _PyTraceRef r = take_call_operand(c, slot, local);
            if (r == _PyTRACE_NO_REF) {
                return -1;
            }
            if (op->aux == _PyTRACE_FIELD_Frame_slots && o == _PyTraceState_PushFrame(c)) {
                /* An argument of the callee: a home write (frame_rule) */
                _PyTraceState_PushArg(c, o, d + i, r);
            }
            else {
                pending_remove(c, r);
                emit_node(c, _PyTraceB_obj_InitField(o, _PyTRACE_NO_REF, r, op->aux, d + i),
                          _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
            }
            if (failed(c)) {
                return -1;
            }
        }
        return 0;
    }
    if (first < 0 || n < 0 || first + n > (int64_t)c->w.opd[op->flags]) {
        return refuse(c, "own.TakeRange of elements %lld..%lld of a span of %d",
                      (long long)first, (long long)(first + n), (int)c->w.opd[op->flags]);
    }
    for (int64_t i = 0; i < n; i++) {
        _PyTraceRef r = take_slot(c, span_slot(c, op->flags, (int)(first + i)));
        if (r == _PyTRACE_NO_REF) {
            return -1;
        }
        emit_node(c, _PyTraceB_obj_InitField(o, _PyTRACE_NO_REF, r, op->aux, d + i),
                  _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        if (_PyTrace_Fields[op->aux].owned) {
            pending_remove(c, r);
        }
        if (failed(c)) {
            return -1;
        }
    }
    return 0;
}

/* frame.Publish {d[] = %v} of a Span<O>: element by element, as
 * _PyRop_PublishItems, the home's old value is read, then the home is
 * written with item i, a count of its own.  Item i is word i of the items
 * that the span's row returned: InlineValues.values[i] of the struct that
 * starts offsetof(values) before them (the slot views' form). */
static int
expand_publish_items(compiler *c, const _PyTraceTplOp *op)
{
    _PyTraceRef items = arg_ref(c, TPL_ARG(c->w.tpl, op, 0), _PyTRACE_REP_PTR);
    if (failed(c)) {
        return -1;
    }
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values];
    _PyTraceRef offset = konst(c, _PyTRACE_REP_I64, -(int64_t)f->offset);
    _PyTraceRef base = emit_node(c, _PyTraceB_obj_AddressAt(items, offset), _PyTRACE_REP_PTR,
                                 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    int n = (int)c->w.opd[op->aux];
    for (int i = 0; i < n; i++) {
        int slot = span_slot(c, op->aux, i);
        _PyTraceRef old = _PyTraceState_ReadSlot(c, slot, 0);
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, old) && c->ir->ins[old].own != _PyTRACE_OWN_OWNED) {
            return refuse(c, "a write of a home the trace does not own");
        }
        if (c->w.nitems_old == MAX_PENDING) {
            return refuse(c, "a span of more than %d homes", MAX_PENDING);
        }
        c->w.items_old[c->w.nitems_old++] = old;
        pending_add(c, old);
        _PyTraceRef item = emit_node(
            c, _PyTraceB_obj_LoadField(base, _PyTRACE_NO_REF,
                                       _PyTRACE_FIELD_InlineValues_values, i),
            _PyTRACE_REP_WORD, _PyTRACE_OWN_BORROWED, base, _PyTRACE_NO_SNAP);
        _PyTraceRef dup = emit_node(c, _PyTraceB_own_Dup(item), _PyTRACE_REP_WORD,
                                    _PyTRACE_OWN_OWNED, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        _PyTraceState_SetHome(c, slot, dup);
        c->w.effect = 1;
    }
    return 0;
}

/* frame.Publish {d[] = s[]} and {d[] = own.Dup s[]}: the pairs in order, as
 * _PyRop_MoveInOrder and _PyRop_CopyHomes.  A destination is vacant when its
 * pair runs.  A move takes the source's owner and clears its home; a copy
 * writes a second owner and the source keeps its own. */
static int
expand_move_homes(compiler *c, const _PyTraceTplOp *op, int copy)
{
    int n = (int)c->w.opd[op->aux];
    for (int i = 0; i < n; i++) {
        int from = span_slot(c, op->flags, i);
        int to = span_slot(c, op->aux, i);
        _PyTraceRef r = _PyTraceState_ReadSlot(c, from, 0);
        if (failed(c)) {
            return -1;
        }
        if (copy) {
            if (!uncounted(c, r)) {
                r = emit_node(c, _PyTraceB_own_Dup(r), _PyTRACE_REP_WORD, _PyTRACE_OWN_OWNED,
                              _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
                if (failed(c)) {
                    return -1;
                }
            }
        }
        else {
            if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
                return refuse(c, "a move of a home the trace does not own");
            }
            _PyTraceState_SetHome(c, from, konst(c, _PyTRACE_REP_WORD, 0));
        }
        _PyTraceState_SetHome(c, to, r);
        c->w.effect = 1;
    }
    return 0;
}

/* The owners of a span's homes, taken in order and kept for CLOSE_ITEMS:
 * every home is cleared before any close runs (_PyRop_CloseSpan) */
static int
expand_take_homes(compiler *c, const _PyTraceTplOp *op)
{
    int n = (int)c->w.opd[op->aux];
    for (int i = 0; i < n; i++) {
        int slot = span_slot(c, op->aux, i);
        _PyTraceRef r = _PyTraceState_ReadSlot(c, slot, 0);
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
            return refuse(c, "a take of a home the trace does not own");
        }
        if (c->w.nitems_old == MAX_PENDING) {
            return refuse(c, "a span of more than %d homes", MAX_PENDING);
        }
        c->w.items_old[c->w.nitems_old++] = r;
        pending_add(c, r);
        _PyTraceState_SetHome(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
        c->w.effect = 1;
    }
    return 0;
}

static int close_owner(compiler *c, _PyTraceRef r);

/* The old values that the word's PUBLISH_ITEMS read, closed in order */

static int
expand_close_items(compiler *c)
{
    for (int i = 0; i < c->w.nitems_old; i++) {
        if (close_owner(c, c->w.items_old[i]) < 0) {
            return -1;
        }
    }
    c->w.nitems_old = 0;
    return 0;
}

/* ---- Structs (rop_trace_ops: how a copy passes what is more than a word) */

/* A slot of size bytes that the trace owns, zeroed: its address */
static _PyTraceRef
new_slot(compiler *c, uint16_t size)
{
    return emit_node(c, _PyTraceB_trace_Slot(size), _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE,
                     _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
}

/* A recipe as a struct operand: a slot's address.  A recipe the word made
 * (fb.MakeRecipe) is stored to a new slot field by field, its guarded
 * fields as the words the entry held when the trace compiled (the
 * recipe's fb.Load reads them so); a recipe another row wrote is its slot. */
static _PyTraceRef
struct_arg(compiler *c, const _PyTraceTplArg *a, uint16_t size)
{
    if (a->kind != _PyTRACE_TPLARG_VALUE || c->w.val[a->index] == _PyTRACE_NO_REF ||
        c->w.val[a->index] < REF_RECIPE) {
        return arg_ref(c, a, _PyTRACE_REP_PTR);
    }
    const recipe_t *rec = &c->w.recipes[c->w.val[a->index] - REF_RECIPE];
    _PyTraceRef slot = new_slot(c, size);
    for (int i = 0; i < rec->n; i++) {
        const _PyTraceFieldInfo *f = &_PyTrace_Fields[rec->field[i]];
        _PyTraceRef v = rec->value[i];
        if (f->rep == _PyTRACE_REP_WORD && f->shape == _PyTRACE_SHAPE_SCALAR &&
            c->ir->ins[v].rep == _PyTRACE_REP_PTR) {
            /* A guarded field: the address of the entry's word */
            if (!is_const(c, v)) {
                (void)refuse(c, "a recipe's guarded %s is not feedback", f->name);
                return _PyTRACE_NO_REF;
            }
            v = konst(c, _PyTRACE_REP_WORD,
                      *(const int64_t *)(uintptr_t)const_value(c, v));
        }
        emit_node(c, _PyTraceB_obj_StoreField(slot, _PyTRACE_NO_REF, v, rec->field[i], -1),
                  _PyTRACE_REP_NONE, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    }
    return failed(c) ? _PyTRACE_NO_REF : slot;
}

/* The second payload word of the case an op followed, from its out slot:
 * the word at the slot, InlineValues.values[0] of the struct that starts
 * offsetof(values) before it (the slot views' form) */
static _PyTraceRef
second_word(compiler *c, uint8_t own)
{
    if (c->w.out_slot == _PyTRACE_NO_REF) {
        (void)refuse(c, "a second payload word from an op without an out slot");
        return _PyTRACE_NO_REF;
    }
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values];
    _PyTraceRef offset = konst(c, _PyTRACE_REP_I64, -(int64_t)f->offset);
    _PyTraceRef base = emit_node(c, _PyTraceB_obj_AddressAt(c->w.out_slot, offset),
                                 _PyTRACE_REP_PTR, 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    _PyTraceRef r = emit_node(
        c, _PyTraceB_obj_LoadField(base, _PyTRACE_NO_REF, _PyTRACE_FIELD_InlineValues_values, 0),
        _PyTRACE_REP_WORD, own, own == _PyTRACE_OWN_BORROWED ? base : _PyTRACE_NO_REF,
        _PyTRACE_NO_SNAP);
    if (own == _PyTRACE_OWN_OWNED) {
        pending_add(c, r);
    }
    return r;
}

/* ---- Body ops --------------------------------------------------------- */

/* The operands of op as trace values, with a field op's constant index in
 * *imm; returns their count or -1 */
static int
op_args(compiler *c, const _PyTraceTplOp *op, _PyTraceRef *args, int64_t *imm)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    int n = 0;
    *imm = 0;
    for (int i = 0; i < op->nargs; i++) {
        const _PyTraceTplArg *a = TPL_ARG(c->w.tpl, op, i);
        uint8_t rep;
        if (is_field_op(op->op) && i == 1) {
            /* The index: an element's, the member itself, or a value */
            if (a->kind == _PyTRACE_TPLARG_NOINDEX) {
                *imm = -1;
                continue;
            }
            if (a->kind == _PyTRACE_TPLARG_CONST) {
                *imm = c->consts[a->index];
                continue;
            }
            _PyTraceRef r = arg_ref(c, a, _PyTRACE_REP_SIZE);
            if (r != _PyTRACE_NO_REF && is_const(c, r)) {
                *imm = const_value(c, r);
                continue;
            }
            args[n++] = r;
            continue;
        }
        int j = is_field_op(op->op) && i > 1 ? i - 1 : i;
        rep = j < info->nargs ? info->args[j] : _PyTRACE_REP_I64;
        if (is_field_op(op->op) && i == 2) {
            rep = _PyTrace_Fields[op->aux].rep;
        }
        if (!is_field_op(op->op) && (info->structs >> j) & 1) {
            args[n++] = struct_arg(c, a, info->struct_size);
            continue;
        }
        args[n++] = arg_ref(c, a, rep);
    }
    c->w.out_slot = _PyTRACE_NO_REF;
    if (!is_field_op(op->op) && info->out_size) {
        /* The out slot, the copy's last operand */
        c->w.out_slot = new_slot(c, info->out_size);
        args[n++] = c->w.out_slot;
    }
    return failed(c) ? -1 : n;
}

static int
effectful(int op)
{
    return (_PyTrace_Ops[op].effects &
            (_PyTRACE_EFFECT_writes | _PyTRACE_EFFECT_releases | _PyTRACE_EFFECT_runs_python |
             _PyTRACE_EFFECT_polls | _PyTRACE_EFFECT_switches_frame)) != 0;
}

/* The owners op takes: bit i of its consume is its template operand i,
 * which is args[i - 1] past a field op's index that op_args made the imm */
static void
consume(compiler *c, const _PyTraceTplOp *op, const _PyTraceRef *args, int nargs)
{
    int folded = is_field_op(op->op) && nargs < op->nargs;
    for (int i = 0; i < op->nargs && i < 8; i++) {
        int j = folded && i > 1 ? i - 1 : i;
        if ((op->consume & (1 << i)) && j < nargs) {
            pending_remove(c, args[j]);
        }
    }
}

/* own.Close at the word's point: an exit there writes the homes and closes
 * the owners the word has not closed yet */
static int
close_owner(compiler *c, _PyTraceRef r)
{
    pending_remove(c, r);
    if (uncounted(c, r)) {
        return 0;
    }
    if (c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
        return refuse(c, "a close of a value the trace does not own");
    }
    if (!c->w.published) {
        return refuse(c, "a close before the word's point needs an out-of-line path");
    }
    uint16_t snap = _PyTraceState_Snapshot(c, _PyTRACE_SNAP_AT, c->w.next);
    emit_node(c, _PyTraceB_own_Close(r), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, snap);
    c->w.effect = 1;
    return failed(c) ? -1 : 0;
}

int
_PyTraceExpand_CloseOwner(compiler *c, _PyTraceRef r)
{
    return close_owner(c, r);
}

/* ---- Calls ------------------------------------------------------------

   What a call needs before it is the frame model's
   (_PyTraceState_BeforeCall(), by its re-entry class); after a row of
   class DRAINS or PYTHON, after_call() tests the finalizer queue and, for
   PYTHON, guards each frame, and the edges such a row does not follow
   leave through continuations, which run the rest of the word's template
   concretely (_PyTrace_EvalContinuation()). */

/* The most blocks of a template that a continuation walks */
#define MAX_CONT_BLOCKS 512

static int
reentry(int op)
{
    return _PyTrace_Ops[op].reentry;
}

/* Whether a row is followed by after_call (DRAINS, PYTHON): the edges it
   does not follow, and what comes after it in the word, leave by
   continuations */
static int
python_row(int op)
{
    return reentry(op) >= _PyTRACE_REENTRY_DRAINS;
}

/* Whether the evaluation mode runs row op: a builtin it computes, or a row
   with an evaluation adapter that _PyTraceFold_CallRow() calls */
static int
runnable_row(const _PyTraceTplOp *op)
{
    int64_t out;
    switch (op->op) {
        case _PyTRACE_OP_obj_LoadField:
        case _PyTRACE_OP_obj_StoreField:
        case _PyTRACE_OP_obj_InitField:
        case _PyTRACE_OP_obj_AddressAt:
        case _PyTRACE_OP_own_Dup:
        case _PyTRACE_OP_own_Close:
            return 1;
    }
    if (op->nargs == 2 && _PyTraceFold_Builtin(op->op, 0, 0, &out)) {
        return 1;
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    if (info->eval == NULL || info->structs || info->out_size) {
        /* A struct or an out slot: the evaluation mode has no slots */
        return 0;
    }
    /* The evaluation mode has never run a row of more than six integer or
       eight double operands (the super lookups, push_python_ex); they stay
       refused until the mode is shown to run them */
    int ng = 0, nx = 0;
    for (int i = 0; i < op->nargs && i < info->nargs; i++) {
        if (info->args[i] == _PyTRACE_REP_F64) {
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
                                  "mode cannot run", _PyTrace_Ops[op->op].name);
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
static int
second_unfollowed(compiler *c, int first, int n, int chosen)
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
static uint16_t
cont_snapshot(compiler *c, int start, int block, int op, int ncase, _PyTraceRef payload)
{
    const _PyTraceTpl *t = c->w.tpl;
    if (t - _PyTrace_Templates >= ROP_NUM_ARMS) {
        /* A continuation names its template by the arm's handler */
        (void)refuse(c, "a continuation in a binding's template");
        return _PyTRACE_NO_SNAP;
    }
    if (t->nblocks > MAX_CONT_BLOCKS) {
        (void)refuse(c, "a continuation in a template of %u blocks", (unsigned)t->nblocks);
        return _PyTRACE_NO_SNAP;
    }
    cont_walk w;
    memset(&w, 0, sizeof(w));
    w.c = c;
    if (start == _PyTRACE_CONT_RETURNED && c->w.out_slot != _PyTRACE_NO_REF) {
        const _PyTraceTplOp *o = TPL_OP(t, TPL_BLOCK(t, block)->ops + op);
        w.second = second_unfollowed(c, o->aux, o->flags, ncase);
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
        return _PyTRACE_NO_SNAP;
    }
    _PyTraceContValue values[_PyTRACE_TPL_MAX_VALUES];
    uint32_t nvalues = 0;
    for (int v = 0; v < t->nvalues; v++) {
        if (!w.used[v] || w.defined[v]) {
            continue;
        }
        _PyTraceRef r = c->w.val[v];
        if (r == _PyTRACE_NO_REF || r >= REF_RECIPE) {
            (void)refuse(c, "a continuation reads value %d, which the trace does not have", v);
            return _PyTRACE_NO_SNAP;
        }
        values[nvalues++] = (_PyTraceContValue){(uint16_t)v, r};
    }
    uint16_t snap = _PyTraceState_SnapshotOf(c, _PyTRACE_SNAP_AT, c->w.entry->word, 0);
    if (failed(c)) {
        return _PyTRACE_NO_SNAP;
    }
    _PyTraceCont cont = {
        .handler = (uint16_t)(ROP_FIRST_HANDLER + (t - _PyTrace_Templates)),
        .block = (uint16_t)block, .op = (uint16_t)op, .start = (uint8_t)start,
        .ncase = (uint8_t)(ncase < 0 ? 0 : ncase), .payload = payload,
        /* The out slot's address: the exit reads a second payload word
         * from it, and it is a struct payload itself */
        .out = start == _PyTRACE_CONT_RETURNED ? c->w.out_slot : _PyTRACE_NO_REF,
    };
    if (_PyTraceIR_Continue(c->ir, snap, &cont, values, nvalues) < 0) {
        (void)failed(c);
        return _PyTRACE_NO_SNAP;
    }
    return snap;
}

/* What op's class needs after a call of class DRAINS or PYTHON, whose
   continuation is (start, block, op, ncase, payload): the finalizer queue's
   test, whose exit drains (the interpreter drains where the row returns),
   then for PYTHON the guard per frame that it is not disturbed */
static int
after_call(compiler *c, int row, int start, int block, int op, int ncase, _PyTraceRef payload)
{
    /* _PyFinalizerQueue_Pending(): a push sets the bit, a drain clears it */
    _PyTraceRef breaker = emit_node(
        c, _PyTraceB_obj_LoadField(c->thread, _PyTRACE_NO_REF,
                                   _PyTRACE_FIELD_Thread_eval_breaker, -1),
        _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    uint8_t rep = c->ir->ins[breaker].rep;
    _PyTraceRef bit = konst(c, rep, _PY_FINALIZERS_PENDING_BIT);
    _PyTraceRef pending = emit_node(c, _PyTraceB_arith_And(breaker, bit), _PyTRACE_REP_NONE,
                                    0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    _PyTraceRef empty = emit_node(c, _PyTraceB_arith_Eq(pending, konst(c, rep, 0)),
                                  _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    uint16_t snap = cont_snapshot(c, start, block, op, ncase, payload);
    if (failed(c)) {
        return -1;
    }
    emit_guard(c, empty, snap);
    if (reentry(row) != _PyTRACE_REENTRY_PYTHON) {
        return failed(c) ? -1 : 0;
    }
    c->w.python = 1;
    return _PyTraceState_AfterPython(c, snap);
}

/* The facts row op requires of its operands (_PyTraceOpInfo.requires): a
 * tag class that the trace has not proven is guarded before the word, as
 * the arm's own checks would have established it (a home group's cursor,
 * which the open's guarantee makes a tagged index, has no logged tag); a
 * fact the trace knows to be false refuses */
static int
require(compiler *c, int op, const _PyTraceRef *args, int n)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op];
    for (int i = 0; i < info->nrequires; i++) {
        if (info->requires[i].arg >= n) {
            continue;
        }
        _PyTraceRef v = args[info->requires[i].arg];
        int fact = info->requires[i].fact;
        int known = _PyTraceFacts_Decide(_PyTraceEmit_Facts(c->em), fact,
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
    _PyTraceRef frame = c->act.frame;
    if (_PyTraceState_ReadSlot(c, slot, 0) == _PyTRACE_NO_REF ||
        _PyTraceState_BeforeCall(c, _PyTRACE_OP_own_ReleaseCallable, &frame, 1) < 0) {
        return -1;
    }
    _PyTraceRef base = emit_node(c, _PyTraceB_obj_LoadField(c->act.frame, _PyTRACE_NO_REF,
                                                            _PyTRACE_FIELD_Frame_slots, -1),
                                 _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF,
                                 _PyTRACE_NO_SNAP);
    _PyTraceRef home = emit_node(
        c, _PyTraceB_obj_AddressAt(base, konst(c, _PyTRACE_REP_I64,
                                               (int64_t)(slot * sizeof(PyValue)))),
        _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    _PyTraceRef site = konst(c, _PyTRACE_REP_PTR,
                             (int64_t)(uintptr_t)&c->act.words[c->w.entry->word]);
    emit_node(c, _PyTraceB_own_ReleaseCallable(c->act.frame, home, site), _PyTRACE_REP_NONE,
              _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    _PyTraceState_SetHome(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
    c->w.effect = 1;
    return failed(c) ? -1 : 0;
}

/* Row instruction r, which template op op emitted, depends on the check
 * that establishes each of its witnessed requirements (jit.md 3.2): the
 * template names the Bool and its truth, and the IR records the dependence
 * that pass 7 proves (_PyTraceDep) */
static int
witness(compiler *c, const _PyTraceTplOp *op, _PyTraceRef r)
{
    int need = _PyTrace_Ops[op->op].nwitness;
    if (need == 0 || r == _PyTRACE_NO_REF || (uint32_t)r + 1 != c->ir->nins ||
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
        _PyTraceRef by = arg_ref(c, &w->by, _PyTRACE_REP_BOOL);
        if (failed(c) || by == _PyTRACE_NO_REF) {
            return refuse(c, "%s's witness has no value", _PyTrace_Ops[op->op].name);
        }
        if (_PyTraceIR_Depend(c->ir, r, by, w->want) < 0) {
            return -1;
        }
        have++;
    }
    if (have != need) {
        return refuse(c, "%s has %d witnesses of %d", _PyTrace_Ops[op->op].name, have, need);
    }
    return 0;
}

static int
expand_op(compiler *c, const _PyTraceTplOp *op)
{
    if (op->op == _PyTRACE_OP_own_ReleaseCallable && c->w.inlining) {
        return release_callable(c);
    }
    _PyTraceRef args[_PyTRACE_MAX_ARGS + 1];
    int64_t imm;
    int n = op_args(c, op, args, &imm);
    if (n < 0) {
        return -1;
    }
    if (!is_field_op(op->op) && require(c, op->op, args, n) < 0) {
        return -1;
    }
    _PyTraceRef r = _PyTRACE_NO_REF;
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
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    uint8_t rep = info->cases[0];
    if (op->op == _PyTRACE_OP_own_Close) {
        return close_owner(c, args[0]);
    }
    if (op->op == _PyTRACE_OP_own_Dup) {
        if (uncounted(c, args[0])) {
            r = args[0];
        }
        else {
            r = emit_node(c, _PyTraceB_own_Dup(args[0]), _PyTRACE_REP_WORD,
                          _PyTRACE_OWN_OWNED, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
            pending_add(c, r);
        }
    }
    else {
        if (is_field_op(op->op)) {
            /* A field op's result has its field's rep (_PyTraceIR_Emit) */
            rep = op->rep;
        }
        else if (rep == _PyTRACE_REP_ANY) {
            rep = n ? c->ir->ins[args[0]].rep : _PyTRACE_REP_I64;
        }
        /* The rules that read only the operands answer an impure op before
         * its preparation (a flush, a snapshot): a test its operands' facts
         * decide, the init field its allocator set */
        _PyTraceIns probe = {
            .op = op->op, .rep = _PyTRACE_REP_NONE, .nargs = (uint8_t)n,
            .snap = _PyTRACE_NO_SNAP, .keeper = _PyTRACE_NO_REF,
            .field = is_field_op(op->op) ? op->aux : 0, .imm = imm};
        if (_PyTrace_Ops[op->op].pure && !is_field_op(op->op)) {
            _PyTraceRef keeper;
            uint8_t own = own_of(c, op->dst, rep, &keeper);
            if (own == _PyTRACE_OWN_BORROWED && n && c->ir->ins[args[0]].rep == _PyTRACE_REP_PTR) {
                /* A pure row's borrowed word (val.FromObject) is the
                 * object's, which may be counted: its keeper is the pointer
                 * it views, so an own.Dup of it takes a count */
                keeper = args[0];
            }
            r = emit(c, op->op, _PyTRACE_REP_NONE, own,
                     keeper, _PyTRACE_NO_SNAP, 0, 0, args, n);
        }
        else if ((r = _PyTraceEmit_Try(c->em, &probe, args)) != _PyTRACE_NO_REF) {
        }
        else if (failed(c)) {
            return -1;
        }
        else {
            if (_PyTraceState_BeforeCall(c, op->op, args, n) < 0) {
                return -1;
            }
            _PyTraceRef keeper;
            uint8_t own = own_of(c, op->dst, rep, &keeper);
            if (op->op == _PyTRACE_OP_obj_LoadField && rep == _PyTRACE_REP_WORD) {
                keeper = n ? args[0] : c->act.frame;
            }
            uint16_t snap = _PyTRACE_NO_SNAP;
            if (info->ncases > 1 && !is_field_op(op->op)) {
                /* A row whose copy has cases the body does not name (a span
                 * that holds its container): the trace follows case 0, and
                 * the others exit before the word */
                if (c->w.effect) {
                    return refuse(c, "a guard after the word's effects needs an out-of-line "
                                  "path");
                }
                /* The row takes its spent operands on every case, so the
                 * exits of the others do not close them */
                consume(c, op, args, n);
                snap = _PyTraceState_Snapshot(c, _PyTRACE_SNAP_BEFORE, c->w.entry->word);
                imm = 0;
            }
            r = emit(c, op->op, _PyTRACE_REP_NONE, own, keeper,
                     snap, is_field_op(op->op) ? op->aux : 0, imm, args, n);
            if (witness(c, op, r) < 0) {
                return -1;
            }
            if (own == _PyTRACE_OWN_OWNED) {
                pending_add(c, r);
            }
            if (effectful(op->op)) {
                c->w.effect = 1;
            }
        }
        consume(c, op, args, n);
    }
    if (op->op == _PyTRACE_OP_frame_PushBinary && c->w.inlining && r != _PyTRACE_NO_REF) {
        /* An operator's dunder frame: its operands are in its first slots,
         * which the callee's reads load, and the caller's homes keep their
         * own counts until the completion */
        _PyTraceState_Bound(c, r);
    }
    if (op->dst != _PyTRACE_TPL_NO_VALUE) {
        c->w.val[op->dst] = r;
        /* A view of a logged operand is that operand for its facts */
        int pos = n ? root_of(c, args[0]) : -1;
        if (pos >= 0 && op->op == _PyTRACE_OP_val_AsObject) {
            add_root(c, r, pos);
        }
    }
    if (failed(c)) {
        return -1;
    }
    if (python_row(op->op) && !_PyTrace_Ops[op->op].pure) {
        return after_call(c, op->op, _PyTRACE_CONT_AT, c->w.cur_block, c->w.cur_op + 1, -1,
                          _PyTRACE_NO_REF);
    }
    return 0;
}

static int
expand_view(compiler *c, const _PyTraceTplOp *op)
{
    _PyTraceRef r = arg_ref(c, TPL_ARG(c->w.tpl, op, 0), _PyTRACE_REP_WORD);
    if (r == _PyTRACE_NO_REF) {
        return -1;
    }
    if (!is_vframe(r) && op->rep == _PyTRACE_REP_PTR && c->ir->ins[r].rep == _PyTRACE_REP_WORD) {
        /* A layout's view of an object's word is its pointer */
        int pos = root_of(c, r);
        r = emit_node(c, _PyTraceB_val_AsObject(r), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
                      _PyTRACE_NO_SNAP);
        if (pos >= 0) {
            add_root(c, r, pos);
        }
    }
    c->w.val[op->dst] = r;
    return failed(c) ? -1 : 0;
}

/* A guarded word that the trace reads when it compiles: a borrow, kept
 * alive while the guards the arm makes against the same feedback hold (the
 * recipe's "alive while the recipe's guards hold") */
static _PyTraceRef
guarded_word(compiler *c, const char *at)
{
    int64_t w = *(const int64_t *)at;
    return emit_node(c, _PyTraceB_trace_Const(w), _PyTRACE_REP_WORD,
                     w == 0 ? _PyTRACE_OWN_UNCOUNTED : _PyTRACE_OWN_BORROWED, _PyTRACE_NO_REF,
                     _PyTRACE_NO_SNAP);
}

static int
expand_fb_load(compiler *c, const _PyTraceTplOp *op)
{
    const _PyTraceTplArg *a = TPL_ARG(c->w.tpl, op, 0);
    int guarded = op->flags & _PyTRACE_TPL_FB_GUARDED;
    const char *base = NULL;
    if (a->kind == _PyTRACE_TPLARG_FB) {
        base = (const char *)_PyTraceExpand_FbEntry(c);
    }
    else if (a->kind == _PyTRACE_TPLARG_VALUE && c->w.val[a->index] >= REF_RECIPE &&
             c->w.val[a->index] != _PyTRACE_NO_REF) {
        /* A recipe's field: the value it was made with.  A guarded field
         * holds the address of the entry's guarded word, which is read now,
         * as the feedback is */
        const recipe_t *rec = &c->w.recipes[c->w.val[a->index] - REF_RECIPE];
        for (int i = 0; i < rec->n; i++) {
            if (rec->field[i] != op->aux) {
                continue;
            }
            _PyTraceRef r = rec->value[i];
            if (guarded) {
                if (!is_const(c, r)) {
                    return refuse(c, "a recipe's guarded %s is not feedback",
                                  _PyTrace_Fields[op->aux].name);
                }
                r = guarded_word(c, (const char *)(uintptr_t)const_value(c, r));
            }
            c->w.val[op->dst] = r;
            return failed(c) ? -1 : 0;
        }
        return refuse(c, "a recipe without field %s", _PyTrace_Fields[op->aux].name);
    }
    else if (a->kind == _PyTRACE_TPLARG_VALUE && is_const(c, c->w.val[a->index])) {
        base = (const char *)(uintptr_t)const_value(c, c->w.val[a->index]);
    }
    else if (a->kind == _PyTRACE_TPLARG_VALUE && c->w.val[a->index] != _PyTRACE_NO_REF &&
             c->ir->ins[c->w.val[a->index]].rep == _PyTRACE_REP_PTR) {
        /* A recipe that a row wrote to a slot: its field, loaded; a guarded
         * field is the word, borrowed while the recipe's guards hold */
        _PyTraceRef slot = c->w.val[a->index];
        const _PyTraceFieldInfo *f = &_PyTrace_Fields[op->aux];
        uint8_t rep = guarded ? _PyTRACE_REP_WORD : op->rep;
        c->w.val[op->dst] = emit_node(
            c, _PyTraceB_obj_LoadField(slot, _PyTRACE_NO_REF, op->aux,
                                       f->shape == _PyTRACE_SHAPE_SCALAR ? 0 : -1),
            rep, rep == _PyTRACE_REP_WORD ? _PyTRACE_OWN_BORROWED : _PyTRACE_OWN_NONE,
            rep == _PyTRACE_REP_WORD ? slot : _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        return failed(c) ? -1 : 0;
    }
    if (base == NULL) {
        return refuse(c, "fb.Load of an entry the trace does not know");
    }
    /* Feedback is read once, when the trace compiles: the guards the arm
     * makes against it and the ops that use it see the same values */
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[op->aux];
    const char *p = base + f->offset;
    if (guarded) {
        c->w.val[op->dst] = guarded_word(c, p);
        return failed(c) ? -1 : 0;
    }
    if (f->shape == _PyTRACE_SHAPE_INLINE) {
        /* An inline field is its address */
        c->w.val[op->dst] = konst(c, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)p);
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

static int
expand_recipe(compiler *c, const _PyTraceTplOp *op)
{
    if (c->w.nrecipes == MAX_RECIPES || op->nargs / 2 > MAX_RECIPE_FIELDS) {
        return refuse(c, "too many recipes in one word");
    }
    recipe_t *rec = &c->w.recipes[c->w.nrecipes];
    rec->n = 0;
    for (int i = 0; i + 1 < op->nargs; i += 2) {
        const _PyTraceTplArg *f = TPL_ARG(c->w.tpl, op, i);
        int field = (int)c->consts[f->index];
        _PyTraceRef v = arg_ref(c, TPL_ARG(c->w.tpl, op, i + 1), _PyTrace_Fields[field].rep);
        rec->field[rec->n] = (uint16_t)field;
        rec->value[rec->n++] = v;
    }
    c->w.val[op->dst] = (_PyTraceRef)(REF_RECIPE + c->w.nrecipes++);
    return failed(c) ? -1 : 0;
}

/* ---- Case edges ------------------------------------------------------- */

/* The words of the instruction being expanded */
uint32_t
_PyTraceExpand_WordLength(compiler *c)
{
    return c->w.tpl->size ? c->w.tpl->size
                          : (uint32_t)_PyIR_WordLength(c->act.words[c->w.entry->word]);
}

/* The exit of the word that the log took: _PyTRACE_TPLEXIT_TARGET if the
 * next word is a target the word names, _PyTRACE_TPLEXIT_NEXT if it is the
 * word after, else 0 */

static int
logged_exit(compiler *c)
{
    for (int i = 0; i < c->w.tpl->noperands; i++) {
        if (TPL_OPERAND(c->w.tpl, i)->kind == _PyTRACE_TPLOPD_TARGET &&
            c->w.opd[i] == c->w.next) {
            return _PyTRACE_TPLEXIT_TARGET;
        }
    }
    if (c->w.next == c->w.entry->word + _PyTraceExpand_WordLength(c)) {
        return _PyTRACE_TPLEXIT_NEXT;
    }
    return 0;
}

/* Settle which of n edges from first the log took (§6.3): the only edge
 * that is not a miss (an edge whose every path misses is one), the only one
 * that is not cold, the case trail, or the exit the log took.  Returns the
 * edge's offset from first, or -1. */
static int
settle(compiler *c, int first, int n)
{
    int live = 0, hot = 0, last_live = -1, last_hot = -1, trails = 1;
    for (int i = 0; i < n; i++) {
        const _PyTraceTplEdge *e = TPL_EDGE(c->w.tpl, first + i);
        if (e->block == _PyTRACE_TPL_NO_BLOCK || e->implicit ||
            e->exits == _PyTRACE_TPLEXIT_MISS) {
            continue;
        }
        live++;
        last_live = i;
        if (e->freq != 2) {
            /* A cold edge (a leaf's raise) has no trail: the trace guards
             * against it whichever case the trail gives */
            hot++;
            last_hot = i;
            trails &= e->trail != _PyTRACE_TPL_NO_TRAIL;
        }
    }
    if (live == 1) {
        return last_live;
    }
    if (hot == 1) {
        return last_hot;
    }
    if (hot > 1 && trails && c->w.ncases < c->w.entry->ncases) {
        int t = c->w.entry->cases[c->w.ncases++];
        for (int i = 0; i < n; i++) {
            const _PyTraceTplEdge *e = TPL_EDGE(c->w.tpl, first + i);
            if (e->block != _PyTRACE_TPL_NO_BLOCK && !e->implicit && e->trail == t) {
                return i;
            }
        }
        return -1;
    }
    int exit = logged_exit(c);
    int found = -1;
    for (int i = 0; exit && i < n; i++) {
        const _PyTraceTplEdge *e = TPL_EDGE(c->w.tpl, first + i);
        if (e->block == _PyTRACE_TPL_NO_BLOCK || e->implicit || !(e->exits & exit)) {
            continue;
        }
        if (found >= 0) {
            return -1;
        }
        found = i;
    }
    return found;
}

/* A test row's result on the logged operands (jit.md 3.2): 0 when a
 * logged fact fails one of its test facts, which are necessary for true; 1
 * when every one holds and the row is declared `decides`, so they are
 * sufficient too; 1 when every fact of one of its sufficient(...) sets
 * holds, and 0 when the sets decide it and each has a fact that fails;
 * else -1, which the log's own case settles or nothing does */
static int fact_holds(const _PyTraceFact *f, int fact, uintptr_t type);

/* A type test of a logged operand (an exact-type test macro's arith.Eq of
 * the operand's Object.type and a constant type): 1 or 0 by the logged
 * type, else -1 (rop_templates.type_tested) */
static int
logged_type_test(compiler *c, _PyTraceRef cond)
{
    if (c->ir->ins[cond].op != _PyTRACE_OP_arith_Eq) {
        return -1;
    }
    _PyTraceV_arith_Eq eq = _PyTraceV_arith_Eq_of(c->ir, cond);
    if (c->ir->ins[eq.a].op != _PyTRACE_OP_obj_LoadField || !is_const(c, eq.b)) {
        return -1;
    }
    _PyTraceV_obj_LoadField load = _PyTraceV_obj_LoadField_of(c->ir, eq.a);
    if (load.field != _PyTRACE_FIELD_Object_type || load.index != _PyTRACE_NO_REF) {
        return -1;
    }
    _PyTraceRef subject = load.obj;
    if (c->ir->ins[subject].op == _PyTRACE_OP_val_AsObject) {
        subject = _PyTraceV_val_AsObject_of(c->ir, subject).v;
    }
    const _PyTraceFact *f = logged_fact_of(c, subject);
    if (f == NULL || f->type == 0) {
        return -1;
    }
    return f->type == (uintptr_t)const_value(c, eq.b);
}

static int
logged_test(compiler *c, _PyTraceRef cond)
{
    const _PyTraceIns *ins = &c->ir->ins[cond];
    const _PyTraceOpInfo *test = test_of(ins->op);
    if (test == NULL) {
        return logged_type_test(c, cond);
    }
    const _PyTraceRef *args = _PyTraceIR_Operands(c->ir, ins);
    int all = 1;
    for (int i = 0; i < test->ntests; i++) {
        const _PyTraceFact *f = logged_fact_of(c, args[test->tests[i].arg]);
        int holds = f == NULL ? -1 : fact_holds(f, test->tests[i].fact,
                                                (uintptr_t)test->tests[i].type);
        if (holds == 0) {
            return 0;
        }
        all &= holds == 1;
    }
    if (all && test->tests_decide) {
        return 1;
    }
    int none = test->nsufficient > 0;
    for (int i = 0; i < test->nsufficient;) {
        int set = test->sufficient[i].set, holds = 1, fails = 0;
        for (; i < test->nsufficient && test->sufficient[i].set == set; i++) {
            const _PyTraceFact *f = logged_fact_of(c, args[test->sufficient[i].arg]);
            for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
                if (test->sufficient[i].facts & _PyTRACE_FACT_BIT(b)) {
                    int v = f == NULL ? -1 : fact_holds(f, b, 0);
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
    return none && test->sufficient_decides ? 0 : -1;
}

/* Whether an edge not followed is post-action: its guard cannot resume
 * before the word, and leaves through a continuation (Calls into Python) */
static int
post_action_untaken(compiler *c, int first, int n, int chosen)
{
    for (int i = 0; i < n; i++) {
        const _PyTraceTplEdge *e = TPL_EDGE(c->w.tpl, first + i);
        if (i != chosen && !e->implicit && e->resume) {
            return 1;
        }
    }
    return 0;
}

/* Take edge e with payload: bind the target block's parameters */
static int
take_edge(compiler *c, int edge, _PyTraceRef payload, int *block)
{
    const _PyTraceTplEdge *e = TPL_EDGE(c->w.tpl, edge);
    if (e->block == _PyTRACE_TPL_NO_BLOCK) {
        return refuse(c, "the logged path misses to the generic arm");
    }
    const _PyTraceTplBlock *b = TPL_BLOCK(c->w.tpl, e->block);
    int npayload = b->nparams - e->nargs;
    _PyTraceRef bound[_PyTRACE_TPL_MAX_VALUES];
    for (int i = 0; i < e->nargs; i++) {
        int p = TPL_PARAM(c->w.tpl, b, npayload + i);
        const _PyTraceTplArg *a = TPL_EDGE_ARG(c->w.tpl, e, i);
        if (a->kind == _PyTRACE_TPLARG_VALUE && c->w.val[a->index] >= REF_RECIPE &&
            c->w.val[a->index] != _PyTRACE_NO_REF) {
            bound[i] = c->w.val[a->index];
            continue;
        }
        bound[i] = arg_ref(c, a, _PyTRACE_TPLV_REP(TPL_VALUE(c->w.tpl, p)));
    }
    if (npayload > 2) {
        return refuse(c, "an edge with %d payload words", npayload);
    }
    if (npayload >= 1) {
        if (payload == _PyTRACE_NO_REF) {
            return refuse(c, "an edge with a payload from an op without one");
        }
        c->w.val[TPL_PARAM(c->w.tpl, b, 0)] = payload;
    }
    if (npayload == 2 && c->w.val[TPL_PARAM(c->w.tpl, b, 1)] == _PyTRACE_NO_REF) {
        /* expand_cases loaded the second word from the out slot */
        return refuse(c, "an edge with a second payload word the op did not give");
    }
    for (int i = 0; i < e->nargs; i++) {
        c->w.val[TPL_PARAM(c->w.tpl, b, npayload + i)] = bound[i];
    }
    *block = e->block;
    return failed(c) ? -1 : 0;
}

static int
expand_branch(compiler *c, const _PyTraceTplOp *op, int *block)
{
    _PyTraceRef cond = arg_ref(c, TPL_ARG(c->w.tpl, op, 0), _PyTRACE_REP_BOOL);
    if (failed(c)) {
        return -1;
    }
    int chosen = -1, guard = 0;
    if (is_const(c, cond)) {
        chosen = const_value(c, cond) ? 0 : 1;
    }
    else if (_PyTraceEmit_GuardKnown(c->em, cond) >= 0) {
        /* The guard rule's: a branch on a Bool the trace has proven */
        chosen = _PyTraceEmit_GuardKnown(c->em, cond) ? 0 : 1;
    }
    else {
        int truth = truth_of(c, cond);
        chosen = truth >= 0 ? !truth : -1;
        guard = 1;
    }
    if (chosen >= 0 && TPL_EDGE(c->w.tpl, op->aux)->trail != _PyTRACE_TPL_NO_TRAIL) {
        /* A branch on a leaf's payload logged its edge: the trace takes
         * the logged case whichever way it settles the branch */
        if (c->w.ncases >= c->w.entry->ncases ||
            c->w.entry->cases[c->w.ncases++] != TPL_EDGE(c->w.tpl, op->aux + chosen)->trail) {
            return refuse(c, "the trace settles a branch the log took the other way");
        }
    }
    /* After the proofs (a constant, a guarded or known condition), the
     * source the template declares for the branch (check_contract): the
     * condition's deciding facts on the logged operands, or the log's edge */
    if (chosen < 0 && TPL_EDGE(c->w.tpl, op->aux)->settle == _PyTRACE_SETTLE_FACTS) {
        int t = logged_test(c, cond);
        chosen = t < 0 ? -1 : !t;
    }
    else if (chosen < 0) {
        chosen = settle(c, op->aux, 2);
    }
    if (chosen < 0) {
        return refuse(c, "the case edge at block %u is not settled by the log",
                      (unsigned)(op - TPL_OP(c->w.tpl, 0)));
    }
    if (guard) {
        /* A completion's own result is its one outstanding owner, which
         * makes its other edges post-action; before its effects a guard
         * exits to the completion word, which dispatches it afresh */
        int cont = (c->w.python && c->w.effect) ||
                   ((!c->w.completing || c->w.effect) &&
                    post_action_untaken(c, op->aux, 2, chosen));
        if (_PyTraceExpand_GuardWith(c, cond, chosen == 0, cont) < 0) {
            return -1;
        }
    }
    return take_edge(c, op->aux + chosen, _PyTRACE_NO_REF, block);
}

static int
expand_cases(compiler *c, const _PyTraceTplOp *op, int *block)
{
    _PyTraceRef args[_PyTRACE_MAX_ARGS + 1];
    int64_t imm, index, value;
    int n = op_args(c, op, args, &imm);
    int vcase = n < 0 ? -1 : _PyTraceVFrame_Cases(c, op->op, args, n);
    if (vcase < 0 || require(c, op->op, args, n) < 0) {
        return -1;
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    _PyTraceRef payload = _PyTRACE_NO_REF;
    int chosen;
    if (vcase > 0) {
        /* The case it declares for a virtual frame, which it takes there */
        chosen = vcase - 1;
        if (chosen >= op->flags) {
            return refuse(c, "%s's virtual case %d is not a case of the template", info->name,
                          chosen);
        }
    }
    else if (_PyTraceEmit_FoldCases(c->em, op->op, args, n, &index, &value)) {
        chosen = (int)index;
        if (chosen < 0 || chosen >= op->flags) {
            return refuse(c, "%s folds to case %d", info->name, chosen);
        }
        payload = konst(c, info->cases[chosen < info->ncases ? chosen : 0], value);
    }
    else {
        chosen = settle(c, op->aux, op->flags);
        if (chosen < 0) {
            return refuse(c, "the cases of %s are not settled by the log", info->name);
        }
        if (chosen >= info->ncases) {
            return refuse(c, "%s has no case %d", info->name, chosen);
        }
        /* A row that runs Python, and a call after one, after the word's
           effects or with a post-action case it does not follow, leave by
           the cases they do not follow through a continuation (Calls into
           Python) */
        int python = python_row(op->op);
        int post = post_action_untaken(c, op->aux, op->flags, chosen);
        int returned = python || ((c->w.python || c->w.effect || post) &&
                                  info->lowering == _PyTRACE_LOWER_CALL);
        /* A continuation reads the second payload word of a case not
           followed from the out slot; any other exit has the first only */
        if (info->out_size && !info->struct_size && !(returned && info->ncases > 1) &&
            second_unfollowed(c, op->aux, op->flags, chosen)) {
            return refuse(c, "a case of %s not followed has a second payload word",
                          info->name);
        }
        if (post && !returned) {
            return refuse(c, "a post-action case not taken of %s, which is not a call",
                          info->name);
        }
        if (_PyTraceState_BeforeCall(c, op->op, args, n) < 0) {
            return -1;
        }
        uint16_t snap = _PyTRACE_NO_SNAP;
        if (info->ncases > 1 && returned) {
            snap = cont_snapshot(c, _PyTRACE_CONT_RETURNED, c->w.cur_block, c->w.cur_op, chosen,
                                 _PyTRACE_NO_REF);
        }
        else if (info->ncases > 1) {
            if (c->w.effect) {
                return refuse(c, "a guard after the word's effects needs an out-of-line path");
            }
            /* The row takes its spent operands on every case (a leaf's
             * `spends`), so the exit of a case it does not follow does not
             * close them again */
            consume(c, op, args, n);
            snap = _PyTraceState_Snapshot(c, _PyTRACE_SNAP_BEFORE, c->w.entry->word);
        }
        if (failed(c)) {
            return -1;
        }
        /* The payload's value: the followed edge's target's first parameter */
        const _PyTraceTplEdge *e = TPL_EDGE(c->w.tpl, op->aux + chosen);
        int pvalue = _PyTRACE_TPL_NO_VALUE;
        if (e->block != _PyTRACE_TPL_NO_BLOCK) {
            const _PyTraceTplBlock *b = TPL_BLOCK(c->w.tpl, e->block);
            if (b->nparams > e->nargs) {
                pvalue = TPL_PARAM(c->w.tpl, b, 0);
            }
        }
        uint8_t rep = info->cases[chosen];
        _PyTraceRef keeper;
        uint8_t own = own_of(c, pvalue, rep, &keeper);
        payload = emit(c, op->op, _PyTRACE_REP_NONE, own, keeper, snap, 0, chosen,
                       args, n);
        if (witness(c, op, payload) < 0) {
            return -1;
        }
        if (own == _PyTRACE_OWN_OWNED) {
            pending_add(c, payload);
        }
        consume(c, op, args, n);
        if (effectful(op->op)) {
            c->w.effect = 1;
        }
        if (info->new_frame && chosen == 0 && c->w.inlining) {
            /* A binder's frame (push_plan): the arguments it bound are in
             * the frame's slots, which the callee's reads load */
            _PyTraceState_Bound(c, payload);
            binder_took_operands(c);
            if (op->op == _PyTRACE_OP_call_PushInit) {
                /* The binder put the new instance in the callable's home
                 * (a count of its own) and in __init__'s first slot.  The
                 * trace owns the home's count: it loads from the home, not
                 * from the callee's frame, whose retirement closes the
                 * callee's slots' owners */
                int home = (int)IR_B(c->act.words[c->w.entry->word]);
                _PyTraceRef instance = emit_node(
                    c, _PyTraceB_obj_LoadField(c->act.frame, _PyTRACE_NO_REF,
                                               _PyTRACE_FIELD_Frame_slots, home),
                    _PyTRACE_REP_WORD, _PyTRACE_OWN_OWNED, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
                _PyTraceState_SetHome(c, home, instance);
            }
        }
        if (pvalue == _PyTRACE_TPL_NO_VALUE) {
            payload = _PyTRACE_NO_REF;
        }
        if (e->block != _PyTRACE_TPL_NO_BLOCK &&
            TPL_BLOCK(c->w.tpl, e->block)->nparams - e->nargs == 2) {
            /* The second payload word, from the out slot, before a
             * continuation after the call captures it (cont_edge) */
            int p1 = TPL_PARAM(c->w.tpl, TPL_BLOCK(c->w.tpl, e->block), 1);
            _PyTraceRef keeper;
            c->w.val[p1] = second_word(c, own_of(c, p1, _PyTRACE_REP_WORD, &keeper));
            if (failed(c)) {
                return -1;
            }
        }
        if (python && after_call(c, op->op, _PyTRACE_CONT_CASE, c->w.cur_block, c->w.cur_op, chosen,
                                 payload) < 0) {
            return -1;
        }
    }
    if (failed(c)) {
        return -1;
    }
    return take_edge(c, op->aux + chosen, payload, block);
}

/* ---- Words ------------------------------------------------------------ */

/* The trace's value for a home operand of frame.Publish, or -1 for a home
 * the word's flags make a local, which a publish does not spend */
static int
publish_slot(compiler *c, int operand)
{
    return c->w.opd_local[operand] ? -1 : (int)c->w.opd[operand];
}

/* The next entry's tag classes of the homes this word wrote agree with the
 * kinds of the values the trace wrote there: an overflow or a NaN that the
 * log took shows as a boxed destination (§6.3) */
static int
check_destinations(compiler *c)
{
    if (c->w.knext >= c->log->nentries || c->w.nwrote == 0) {
        return 0;
    }
    const _PyTraceLogEntry *next = &c->log->entries[c->w.knext];
    const _PyTraceTpl *t = template_of(next->arm);
    if (t != NULL && t->noperands == 0 && t->ncands > 0) {
        /* A generic arm's template is not walked: its candidates share its
         * operands (rop_record.candidate_arms) */
        t = template_of(_PyTrace_TplCandidates[t->cands]);
    }
    if (t == NULL) {
        return 0;
    }
    const _PyIRWord *w = &c->act.words[next->word];
    for (int i = 0; i < next->nfacts; i++) {
        int kind = tag_kind(next->facts[i].tag);
        if (kind == _PyTRACE_KIND_ANY) {
            continue;
        }
        for (int j = 0; j < t->noperands; j++) {
            const _PyTraceTplOperand *o = TPL_OPERAND(t, j);
            if (o->kind != _PyTRACE_TPLOPD_HOME || o->part != 0 ||
                o->position != next->facts[i].operand) {
                continue;
            }
            int slot = (int)(field_bits(w, o->offset, o->bits) + o->part);
            for (int m = 0; m < c->w.nwrote; m++) {
                if (c->w.wrote[m] != slot) {
                    continue;
                }
                /* An immortal object (None returned to __init__) is an
                 * object's tag class */
                uint8_t have = home_kind(c, _PyTraceState_Home(c, slot));
                if (have == _PyTRACE_KIND_IMMORTAL && kind == _PyTRACE_KIND_OBJECT) {
                    continue;
                }
                if (have != _PyTRACE_KIND_ANY && have != kind) {
                    return refuse(c, "the next entry's tag class of slot %d is not the "
                                  "kind the trace writes there (the log took an overflow "
                                  "or NaN path)", slot);
                }
            }
        }
    }
    return 0;
}

/* The call's operand temporaries, all but the home of operand op->aux,
   are taken, then closed last first (_PyRop_SpendArgs) */
static int
spend_args(compiler *c, const _PyTraceTplOp *op)
{
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    int kept = op->aux == _PyTRACE_TPL_NO_VALUE ? -1 : (int)c->w.opd[op->aux];
    int operands = _PyIR_CallSlotOperands(head[0]);
    _PyTraceRef owners[_PyTRACE_MAX_ARGS * 4];
    int taken = 0;
    for (int w = 1, left = operands; left > 0; w++, left -= IR_OPERANDS_PER_WORD) {
        _PyIRWord ops = head[w];
        uint64_t homes = ops >> 16;
        int count = Py_MIN(left, IR_OPERANDS_PER_WORD);
        for (int k = 0; k < count; k++, homes >>= 12) {
            int slot = (int)(homes & IR_FIELD_MAX);
            if (slot == kept || (ops & (IR_F_LOCAL_A << k))) {
                continue;
            }
            if (taken == (int)Py_ARRAY_LENGTH(owners)) {
                return refuse(c, "a call of more than %d temporaries", taken);
            }
            _PyTraceRef r = _PyTraceState_ReadSlot(c, slot, 0);
            if (failed(c)) {
                return -1;
            }
            if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
                return refuse(c, "a take of a home the trace does not own");
            }
            pending_add(c, r);
            _PyTraceState_SetHome(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
            owners[taken++] = r;
        }
    }
    c->w.effect = 1;
    while (taken > 0) {
        if (close_owner(c, owners[--taken]) < 0) {
            return -1;
        }
    }
    return 0;
}

/* A callee that returned into the word that entered it with a completion
 * (frame.Enter ... complete): the completion's template runs on the call
 * word's operands, as the interpreter's completion runs on the word at the
 * caller's instr_ptr, and the trace goes on at the word after the call.  The
 * callee's result waits in the caller's discard slot; the completion's
 * first block takes it. */
static int
expand_completion(compiler *c, const _PyTraceLFrame *lf)
{
    const _PyTraceTpl *t = &_PyTrace_Templates[lf->complete];
    if (!t->traceable) {
        return refuse(c, "the completion %s is not traceable: %s", t->name,
                      _PyTrace_TplStrings[t->reason]);
    }
    _PyTraceRef v = _PyTraceState_ReadSlot(c, lf->return_slot, 0);
    if (failed(c)) {
        return -1;
    }
    if (!uncounted(c, v) && c->ir->ins[v].own != _PyTRACE_OWN_OWNED) {
        return refuse(c, "a result the trace does not own");
    }
    _PyTraceState_SetHome(c, lf->return_slot, konst(c, _PyTRACE_REP_WORD, 0));
    _PyTraceLogEntry site = *c->w.entry;
    site.word = lf->call_word;
    const _PyTraceLogEntry *entry = c->w.entry;
    const _PyTraceTpl *tpl = c->w.tpl;
    c->w.entry = &site;
    c->w.tpl = t;
    c->w.completing = 1;
    c->w.complete_value = v;
    c->w.complete_slot = lf->return_slot;
    int status = _PyTraceExpand_From(c, 0);
    c->w.completing = 0;
    c->w.entry = entry;
    c->w.tpl = tpl;
    return status;
}

/* Expand the word's template from block on */
int
_PyTraceExpand_From(compiler *c, int block)
{
    const _PyTraceTpl *t = c->w.tpl;
    for (int i = 0; i < t->nvalues; i++) {
        c->w.val[i] = _PyTRACE_NO_REF;
    }
    c->w.nrecipes = c->w.nroots = c->w.npending = c->w.nwrote = c->w.nitems_old = 0;
    c->w.effect = c->w.published = c->w.ncases = c->w.python = c->w.returned = 0;
    _PyTraceState_ClearPush(c);
    _PyTraceExpand_DecodeOperands(c);
    if (c->w.completing && TPL_BLOCK(t, block)->nparams > 0) {
        /* A completion's first block takes the callee's result, which is
         * the word's pending owner until it moves */
        c->w.val[TPL_PARAM(t, TPL_BLOCK(t, block), 0)] = c->w.complete_value;
        pending_add(c, c->w.complete_value);
    }
    for (;;) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, block);
        int next = -1;
        for (int i = 0; i < b->nops && next < 0; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            c->ir->loc = LOC(c->w.k, c->w.tpl, op->loc);
            c->w.cur_block = block;
            c->w.cur_op = i;
            int status = 0;
            switch (op->code) {
                case _PyTRACE_TPL_OP:
                    status = expand_op(c, op);
                    break;
                case _PyTRACE_TPL_CONST:
                    c->w.val[op->dst] = arg_ref(c, TPL_ARG(t, op, 0), op->rep);
                    break;
                case _PyTRACE_TPL_VIEW:
                    status = expand_view(c, op);
                    break;
                case _PyTRACE_TPL_USE: {
                    _PyTraceRef r = read_home(c, op->aux);
                    c->w.val[op->dst] = r;
                    add_root(c, r, TPL_OPERAND(t, op->aux)->position);
                    break;
                }
                case _PyTRACE_TPL_TAKE: {
                    _PyTraceRef r = read_home(c, op->aux);
                    if (failed(c)) {
                        return -1;
                    }
                    if (c->w.opd_local[op->aux]) {
                        /* A local keeps its binding: the word takes a count
                         * of its own */
                        if (!uncounted(c, r)) {
                            _PyTraceRef h = r;
                            r = emit_node(c, _PyTraceB_own_Dup(h), _PyTRACE_REP_WORD,
                                          _PyTRACE_OWN_OWNED, _PyTRACE_NO_REF,
                                          _PyTRACE_NO_SNAP);
                            pending_add(c, r);
                        }
                    }
                    else {
                        /* A temporary gives its own */
                        if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
                            status = refuse(c, "a take of a home the trace does not own");
                            break;
                        }
                        pending_add(c, r);
                        _PyTraceState_SetHome(c, (int)c->w.opd[op->aux], konst(c, _PyTRACE_REP_WORD, 0));
                        c->w.effect = 1;
                    }
                    c->w.val[op->dst] = r;
                    break;
                }
                case _PyTRACE_TPL_EVICT: {
                    /* The owner of a local, which the word leaves vacant */
                    _PyTraceRef r = read_home(c, op->aux);
                    if (failed(c)) {
                        return -1;
                    }
                    if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
                        status = refuse(c, "a take of a home the trace does not own");
                        break;
                    }
                    pending_add(c, r);
                    _PyTraceState_SetHome(c, (int)c->w.opd[op->aux], konst(c, _PyTRACE_REP_WORD, 0));
                    c->w.val[op->dst] = r;
                    c->w.effect = 1;
                    break;
                }
                case _PyTRACE_TPL_FB_LOAD:
                    status = expand_fb_load(c, op);
                    break;
                case _PyTRACE_TPL_RECIPE:
                    status = expand_recipe(c, op);
                    break;
                case _PyTRACE_TPL_HOME_WRITE: {
                    const _PyTraceTplArg *a = TPL_ARG(t, op, 0);
                    _PyTraceRef r = arg_ref(c, a, _PyTRACE_REP_WORD);
                    if (failed(c)) {
                        return -1;
                    }
                    /* An inline number holds no count: a borrow of it is its
                     * value, which own.Dup of it returns as it is */
                    if (c->ir->ins[r].rep != _PyTRACE_REP_WORD ||
                        (c->ir->ins[r].own == _PyTRACE_OWN_BORROWED && !uncounted(c, r))) {
                        status = refuse(c, "a home written with a borrow");
                        break;
                    }
                    pending_remove(c, r);
                    _PyTraceState_SetHome(c, (int)c->w.opd[op->aux], r);
                    c->w.effect = 1;
                    break;
                }
                case _PyTRACE_TPL_HOME_TAKE: {
                    int slot = publish_slot(c, op->aux);
                    if (slot < 0) {
                        break;
                    }
                    _PyTraceRef r = read_home(c, op->aux);
                    if (failed(c)) {
                        return -1;
                    }
                    if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
                        status = refuse(c, "a take of a home the trace does not own");
                        break;
                    }
                    pending_add(c, r);
                    _PyTraceState_SetHome(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
                    c->w.val[op->dst] = r;
                    c->w.effect = 1;
                    break;
                }
                case _PyTRACE_TPL_HOME_CLEAR: {
                    int slot = publish_slot(c, op->aux);
                    if (slot >= 0) {
                        _PyTraceState_SetHome(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
                        c->w.effect = 1;
                    }
                    break;
                }
                case _PyTRACE_TPL_HOME_OLD: {
                    _PyTraceRef r = read_home(c, op->aux);
                    if (failed(c)) {
                        return -1;
                    }
                    if (!uncounted(c, r) &&
                        c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
                        status = refuse(c, "a write of a home the trace does not own");
                        break;
                    }
                    pending_add(c, r);
                    c->w.val[op->dst] = r;
                    break;
                }
                case _PyTRACE_TPL_POINT:
                    c->w.published = 1;
                    c->w.effect = 1;
                    break;
                case _PyTRACE_TPL_CLOSE: {
                    const _PyTraceTplArg *a = TPL_ARG(t, op, 0);
                    if (a->kind == _PyTRACE_TPLARG_VALUE &&
                        c->w.val[a->index] == _PyTRACE_NO_REF) {
                        break;      // a local's home, which the publish did not take
                    }
                    _PyTraceRef r = arg_ref(c, a, _PyTRACE_REP_WORD);
                    status = failed(c) ? -1 : close_owner(c, r);
                    break;
                }
                case _PyTRACE_TPL_ARGS_SPEND:
                    status = spend_args(c, op);
                    break;
                case _PyTRACE_TPL_RETIRE:
                    status = refuse(c, "the logged path retires a failed call's sources");
                    break;
                case _PyTRACE_TPL_COUNT:
                    c->w.val[op->dst] = konst(c, _PyTRACE_REP_SIZE, (int64_t)c->w.opd[op->aux]);
                    break;
                case _PyTRACE_TPL_SLOT:
                    c->w.val[op->dst] = konst(c, _PyTRACE_REP_I64, (int64_t)c->w.opd[op->aux]);
                    break;
                case _PyTRACE_TPL_DISCARD:
                    c->w.val[op->dst] = konst(c, _PyTRACE_REP_I64,
                                              (int64_t)_PyFrame_DiscardSlotForCodeObject(c->act.code));
                    break;
                case _PyTRACE_TPL_TAKE_RANGE:
                    status = expand_take_range(c, op);
                    break;
                case _PyTRACE_TPL_PUBLISH_ITEMS:
                    status = expand_publish_items(c, op);
                    break;
                case _PyTRACE_TPL_MOVE_HOMES:
                    status = expand_move_homes(c, op, 0);
                    break;
                case _PyTRACE_TPL_COPY_HOMES:
                    status = expand_move_homes(c, op, 1);
                    break;
                case _PyTRACE_TPL_TAKE_HOMES:
                    status = expand_take_homes(c, op);
                    break;
                case _PyTRACE_TPL_CLOSE_ITEMS:
                    status = expand_close_items(c);
                    break;
                case _PyTRACE_TPL_UNSUPPORTED:
                    status = refuse(c, "%s", _PyTrace_TplStrings[op->aux]);
                    break;
                case _PyTRACE_TPL_CHECK: {
                    _PyTraceRef cond = arg_ref(c, TPL_ARG(t, op, 0), _PyTRACE_REP_BOOL);
                    status = failed(c) ? -1 : guard(c, cond, 1);
                    break;
                }
                case _PyTRACE_TPL_BRANCH:
                    status = expand_branch(c, op, &next);
                    break;
                case _PyTRACE_TPL_CASES:
                    status = expand_cases(c, op, &next);
                    break;
                case _PyTRACE_TPL_GOTO:
                    status = take_edge(c, op->aux, _PyTRACE_NO_REF, &next);
                    break;
                case _PyTRACE_TPL_EXIT: {
                    uint32_t to;
                    if (op->aux == _PyTRACE_TPL_EXIT_ENTER) {
                        _PyTraceRef f = arg_ref(c, TPL_ARG(t, op, 0), _PyTRACE_REP_PTR);
                        /* The result goes to the home that the resume point
                         * defines, or for a completing call to the discard
                         * slot of the caller's code */
                        int dst = t->completion
                            ? (int)_PyFrame_DiscardSlotForCodeObject(c->act.code)
                            : (int)c->w.opd[TPL_ARG(t, op, 1)->index];
                        return failed(c) ? -1 : _PyTraceState_EnterCallee(
                            c, f, dst, t->completion);
                    }
                    if (op->aux == _PyTRACE_TPL_EXIT_RETURN) {
                        _PyTraceRef to_frame = arg_ref(c, TPL_ARG(t, op, 0), _PyTRACE_REP_PTR);
                        _PyTraceRef head = arg_ref(c, TPL_ARG(t, op, 1), _PyTRACE_REP_PTR);
                        if (failed(c)) {
                            return -1;
                        }
                        if (!c->w.returned || to_frame != c->act.frame || !is_const(c, head)) {
                            return refuse(c, "a return the trace did not inline");
                        }
                        const _PyTraceLFrame *lf = _PyTraceState_ReturnedLFrame(c);
                        if (lf->complete) {
                            if ((const _PyInstr *)(uintptr_t)const_value(c, head) !=
                                &_PyEval_StaticWords[1]) {
                                return refuse(c, "a completing call returns to a word");
                            }
                            if (c->w.npending) {
                                return refuse(c, "%d owners left at the word's end",
                                              c->w.npending);
                            }
                            return expand_completion(c, lf);
                        }
                        to = (uint32_t)((const _PyIRWord *)(uintptr_t)const_value(c, head)
                                        - c->act.words);
                    }
                    else if (op->aux == 0) {
                        to = c->w.entry->word + _PyTraceExpand_WordLength(c);
                    }
                    else if (op->aux == 1) {
                        to = (uint32_t)c->w.opd[TPL_ARG(t, op, 0)->index];
                    }
                    else if (op->aux == _PyTRACE_TPL_EXIT_RAISE) {
                        return refuse(c, "the logged path raises");
                    }
                    else if (op->aux == _PyTRACE_TPL_EXIT_REDIRECT) {
                        return refuse(c, "the logged path redirects the frame");
                    }
                    else {
                        return refuse(c, "%s", _PyTrace_TplStrings[op->flags]);
                    }
                    if (to != c->w.next) {
                        return refuse(c, "the template leaves at w%u, the log at w%u",
                                      (unsigned)to, (unsigned)c->w.next);
                    }
                    if (c->w.npending) {
                        return refuse(c, "%d owners left at the word's end", c->w.npending);
                    }
                    return check_destinations(c);
                }
                case _PyTRACE_TPL_MISS:
                    return refuse(c, "the logged path misses to the generic arm");
                default:
                    return refuse(c, "template op %u", op->code);
            }
            if (status < 0 || failed(c)) {
                return -1;
            }
        }
        if (next < 0) {
            return refuse(c, "block %d has no terminator", block);
        }
        block = next;
    }
}

#endif
