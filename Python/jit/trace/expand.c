/*
 * Core template walker (_PyTraceExpand_From, _PyTraceExpand_GuardWith,
 * _PyTraceExpand_KindGuard, operand decoding) expanding word templates from
 * generated_jit_templates.h into trace IR (_PyJitIR) through _PyTraceEmit.
 *
 * Constant operations and fact-decided tests fold; unfollowed case edges
 * emit guards with snapshots before the word or at continuations, and
 * admit_operands() lowers eligible pre-effect joint tests into per-operand
 * kind guards. Call/continuation expansion lives in expand_calls.c, spans
 * and poly lookups in expand_spans.c, and frame state in state.c.
 */

#include "Python.h"
#include "pycore_backoff.h"       // MAX_BACKOFF, BACKOFF_MASK, backoff_counter_is_unreachable
#include "pycore_ceval.h"         // IR_COMPLETE_HEAD
#include "pycore_feedback.h"      // FB_MEGA
#include "pycore_finalizer_queue.h" // _PY_FINALIZERS_PENDING_BIT
#include "pycore_frame.h"
#include "pycore_object.h"
#include "pycore_setobject.h"     // _PySet_Dummy
#include "pycore_unicodeobject.h" // _Py_COMPACT_ASCII_OBJECT

#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject()
#include "jit_intrinsic_emit.h"
#include "jit_trace.h"        // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING

#define _PyJIT_TPL_TABLES   // the template tables are defined here
#define PYJIT_ALLOW_TRACE_BUILD_IMPL 1
#include "build_impl.h"

static const _PyTraceFact *logged_fact_of(compiler *c, _PyJitRef r);

/* ---- Guards ---- */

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
admit_operands(compiler *c, _PyJitRef cond)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    const _PyJitOpInfo *info = &_PyJit_Ops[sp.ins[cond].op];
    int nargs = sp.ins[cond].nargs;
    if (info->nsufficient == 0 || c->w.effect || nargs > _PyJIT_MAX_ARGS) {
        return 0;
    }
    /* Emission may move the operand pool */
    _PyJitRef args[_PyJIT_MAX_ARGS];
    memcpy(args, _PyJitSpan_Operands(sp, &sp.ins[cond]), nargs * sizeof(args[0]));
    const _PyJitFacts *facts = _PyTraceEmit_Facts(c->em);
    uint32_t at = sp.n;
    int best_guards = nargs + 1;
    int need[_PyJIT_MAX_ARGS] = {0};
    uint32_t named[_PyJIT_MAX_ARGS] = {0};
    for (int i = 0; i < info->nsufficient; i++) {
        if (info->sufficient[i].arg < nargs) {
            named[info->sufficient[i].arg] |= info->sufficient[i].facts;
        }
    }
    for (int i = 0; i < info->nsufficient;) {
        int set = info->sufficient[i].set, ok = 1, guards = 0;
        int set_need[_PyJIT_MAX_ARGS] = {0};
        for (; i < info->nsufficient && info->sufficient[i].set == set; i++) {
            int arg = info->sufficient[i].arg;
            for (int b = 0; ok && arg < nargs && b < _PyJIT_FACT_COUNT; b++) {
                if (!(info->sufficient[i].facts & _PyJIT_FACT_BIT(b)) ||
                    _PyJitFacts_Decide(facts, b, NULL, args[arg], at) == 1) {
                    continue;
                }
                const _PyTraceFact *f = logged_fact_of(c, args[arg]);
                int fact = kind_fact(f == NULL ? _PyJIT_KIND_ANY : tag_kind(f->tag));
                if (fact < 0 || !(named[arg] & _PyJIT_FACT_BIT(fact)) ||
                    !(_PyJit_Facts[fact].implies & _PyJIT_FACT_BIT(b))) {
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
_PyTraceExpand_GuardWith(compiler *c, _PyJitRef cond, int want, int cont)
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
        if (_PyJitIR_Elide(c->ir, cond, want) < 0) {
            return refuse(c, "no memory");
        }
        return 0;
    }
    int snap_next = cont < 0;
    int use_cont = cont > 0;
    if (want && !use_cont && !snap_next && admit_operands(c, cond) < 0) {
        return -1;
    }
    /* After an inlined return has delivered (Return.Empty's
     * frame.FinalizersPending), or after a published word whose untaken edge
     * only drains finalizers and exits to the next word (Call.*'s
     * frame.SwitchPending), an exit at the next word drains finalizers and
     * checks the observer fence without needing a continuation snapshot. */
    int delivered = (c->w.returned && c->w.published) || snap_next;
    if (c->w.effect && !use_cont && !delivered) {
        return refuse(c, "a guard after the word's effects needs an out-of-line path");
    }
    _PyJitRef test = cond;
    if (!want && _PyJitIR_Span(c->ir).ins[cond].op == _PyJIT_OP_arith_Ne) {
        /* The inverse compare, which the backend fuses with the guard */
        _PyJitV_arith_Ne ne = _PyJitV_arith_Ne_of(c->ir, cond);
        test = emit_node(c, _PyJitB_arith_Eq(ne.a, ne.b), _PyJIT_REP_NONE, 0,
                         _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    }
    else if (!want) {
        _PyJitRef zero = konst(c, _PyJIT_REP_BOOL, 0);
        test = emit_node(c, _PyJitB_arith_Eq(cond, zero), _PyJIT_REP_NONE, 0,
                         _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    }
    uint16_t snap = use_cont ? _PyTraceExpand_ContSnapshot(c, _PyTRACE_CONT_AT, c->w.cur_block,
                                                           c->w.cur_op, -1, _PyJIT_NO_REF)
                    : delivered ? _PyTraceState_Snapshot(c, _PyJIT_SNAP_AT, c->w.next)
                    : _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE, c->w.entry->word);
    if (failed(c)) {
        return -1;
    }
    if (snap_next && snap != _PyJIT_NO_SNAP && !c->w.returned) {
        _PyJitIR_SetSnapRaiseEntry(c->ir, snap, c->w.entry->word + 1);
    }
    /* The guard establishes cond's truth, and its tests' facts */
    emit_guard(c, test, snap);
    return failed(c) ? -1 : 0;
}

/* A guard of the word's tests: after a row that ran Python, its exit runs
   the template from the op that tests */
static int
guard(compiler *c, _PyJitRef cond, int want)
{
    return _PyTraceExpand_GuardWith(c, cond, want, c->w.python && c->w.effect);
}

int
_PyTraceExpand_KindGuard(compiler *c, _PyJitRef r, int kind, uint32_t word)
{
    int op, nargs;
    switch (kind) {
        case _PyJIT_KIND_INT:
            op = _PyJIT_TPL_GUARD_INT;
            nargs = _PyJIT_TPL_GUARD_INT_ARGS;
            break;
        case _PyJIT_KIND_FLOAT:
            op = _PyJIT_TPL_GUARD_FLOAT;
            nargs = _PyJIT_TPL_GUARD_FLOAT_ARGS;
            break;
        case _PyJIT_KIND_INDEX:
            op = _PyJIT_TPL_GUARD_INDEX;
            nargs = _PyJIT_TPL_GUARD_INDEX_ARGS;
            break;
        case _PyJIT_KIND_OBJECT:
            op = _PyJIT_TPL_GUARD_OBJECT;
            nargs = _PyJIT_TPL_GUARD_OBJECT_ARGS;
            break;
        default:
            return 0;
    }
    if (nargs == 0) {
        return 0;
    }
    _PyJitRef args[2] = {r, r};
    if (kind == _PyJIT_KIND_OBJECT) {
        /* val.IsObject tests a B, which is never NULL, but a home may be
         * (an unbound local): the word is guarded present first, so the
         * guarded word is an object as lib/facts.rop states the fact */
        _PyJitRef present = emit_pure(c, _PyJIT_OP_val_Present, _PyJIT_REP_NONE, 0, 0,
                                        0, args, 1);
        uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE, word);
        if (failed(c)) {
            return -1;
        }
        emit_guard(c, present, snap);
        if (failed(c)) {
            return -1;
        }
    }
    _PyJitRef cond = emit_pure(c, op, _PyJIT_REP_NONE, 0, 0, 0, args, nargs);
    uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE, word);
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
logged_fact_of(compiler *c, _PyJitRef r)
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

void
_PyTraceExpand_AddRoot(compiler *c, _PyJitRef r, int position)
{
    if (c->w.nroots < MAX_ROOTS) {
        c->w.root_ref[c->w.nroots] = r;
        c->w.root_pos[c->w.nroots++] = (uint8_t)position;
    }
}

int
_PyTraceExpand_RootOf(compiler *c, _PyJitRef r)
{
    for (int i = 0; i < c->w.nroots; i++) {
        if (c->w.root_ref[i] == r) {
            return c->w.root_pos[i];
        }
    }
    return -1;
}

/* The value of the home that operand i names */
static _PyJitRef
read_home(compiler *c, int i)
{
    const _PyJitTplOperand *o = TPL_OPERAND(c->w.tpl, i);
    /* A fact is of an operand's first home: a group's later parts have no
       logged tag */
    return _PyTraceState_ReadSlot(c, (int)c->w.opd[i], o->part == 0 ? logged_tag(c, o->position) : 0);
}

/* ---- Operands ---- */

void
_PyTraceExpand_DecodeOperands(compiler *c)
{
    const _PyIRWord *w = &c->act.words[c->w.entry->word];
    for (int i = 0; i < c->w.tpl->noperands; i++) {
        const _PyJitTplOperand *o = TPL_OPERAND(c->w.tpl, i);
        uint64_t v = field_bits(w, o->offset, o->bits);
        switch (o->kind) {
            case _PyJIT_TPLOPD_HOME:
                c->w.opd[i] = v + o->part;
                c->w.opd_local[i] = o->local == 1 ||
                                  (o->local == 0 && ((w[0] >> o->flag) & 1));
                break;
            case _PyJIT_TPLOPD_TARGET: {
                int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, (int64_t)(v << (64 - o->bits)),
                                                      64 - o->bits);
                c->w.opd[i] = (uint64_t)((int64_t)c->w.entry->word + 1 + d);
                break;
            }
            case _PyJIT_TPLOPD_CALL_HOME:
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
    int i = operand_of_kind(c, _PyJIT_TPLOPD_FB);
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
_PyJitRef
_PyTraceExpand_ArgRef(compiler *c, const _PyJitTplArg *a, uint8_t rep)
{
    switch (a->kind) {
        case _PyJIT_TPLARG_VALUE: {
            _PyJitRef r = c->w.val[a->index];
            /* A virtual frame's marker is its pointer to the frame rules
             * (Python/jit/trace/passes/vframe.c), which no instruction takes */
            if (r == _PyJIT_NO_REF || (r >= _PyJIT_MAX_INS && !is_vframe(r))) {
                (void)refuse(c, "value %u is not a trace value", a->index);
                return _PyJIT_NO_REF;
            }
            return r;
        }
        case _PyJIT_TPLARG_CONST:
            return konst(c, rep, c->consts[a->index]);
        case _PyJIT_TPLARG_IMM:
            return konst(c, rep, (int64_t)c->w.opd[a->index]);
        case _PyJIT_TPLARG_TARGET:
            return konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&c->act.words[c->w.opd[a->index]]);
        case _PyJIT_TPLARG_FB:
            return konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)_PyTraceExpand_FbEntry(c));
        case _PyJIT_TPLARG_THREAD:
            return c->thread;
        case _PyJIT_TPLARG_FRAME:
            return c->act.frame;
        case _PyJIT_TPLARG_SITE:
            return konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&c->act.words[c->w.entry->word]);
        case _PyJIT_TPLARG_NEXT:
            return konst(c, _PyJIT_REP_PTR,
                         (int64_t)(uintptr_t)&c->act.words[c->w.entry->word + _PyTraceExpand_WordLength(c)]);
        case _PyJIT_TPLARG_HOME: {
            /* The callable's home of a binder that spends it (push_plan's
             * Src), which reads the frame: the flush before the row
             * stores the home there.  Only a failed call's path, which a
             * trace leaves by a continuation, closes other homes by
             * address */
            if (!c->w.inlining) {
                (void)refuse(c, "a retiring leaf's home");
                return _PyJIT_NO_REF;
            }
            if (is_vframe(c->act.frame) && _PyTraceVFrame_Materialize(c) < 0) {
                return _PyJIT_NO_REF;
            }
            _PyJitRef base = emit_node(
                c, _PyJitB_frame_SlotAddr(c->act.frame),
                _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            return emit_node(
                c, _PyJitB_obj_AddressAt(base, konst(c, _PyJIT_REP_I64,
                                                       (int64_t)(c->w.opd[a->index] * sizeof(PyValue)))),
                _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        }
        case _PyJIT_TPLARG_NULL:
            return konst(c, _PyJIT_REP_WORD, 0);
        case _PyJIT_TPLARG_NAME:
            /* The code keeps its names while the trace runs it */
            return konst(c, _PyJIT_REP_PTR,
                         (int64_t)(uintptr_t)_PyTrace_NameAt(c->act.code, c->w.opd[a->index]));
    }
    (void)refuse(c, "an operand of kind %u", a->kind);
    return _PyJIT_NO_REF;
}

/* The ownership of a template value defined by a row: an owner, a word
 * that owns no count (its row ensures an inline kind), or a borrow */
uint8_t
_PyTraceExpand_OwnOf(compiler *c, int value, uint8_t rep, _PyJitRef *keeper)
{
    *keeper = _PyJIT_NO_REF;
    if (rep != _PyJIT_REP_WORD) {
        return _PyJIT_OWN_NONE;
    }
    uint16_t v = value == _PyJIT_TPL_NO_VALUE ? 0 : TPL_VALUE(c->w.tpl, value);
    int kind = _PyJIT_TPLV_KIND(v);
    if (kind == _PyJIT_KIND_INT || kind == _PyJIT_KIND_FLOAT ||
        kind == _PyJIT_KIND_INDEX) {
        return _PyJIT_OWN_UNCOUNTED;
    }
    if (_PyJIT_TPLV_OWNED(v)) {
        return _PyJIT_OWN_OWNED;
    }
    *keeper = _PyTraceState_RealFrame(c);
    return _PyJIT_OWN_BORROWED;
}

/* ---- Structs ---- */

/* How a copy passes what is more than a word (rop_jit_ops). */

/* A slot of size bytes that the trace owns, zeroed: its address */
static _PyJitRef
new_slot(compiler *c, uint16_t size)
{
    return emit_node(c, _PyJitB_core_Slot(size), _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                     _PyJIT_NO_REF, _PyJIT_NO_SNAP);
}

/* A recipe as a struct operand: a slot's address.  A recipe the word made
 * (fb.MakeRecipe) is stored to a new slot field by field, its guarded
 * fields as the words the entry held when the trace compiled (the
 * recipe's fb.Load reads them so); a recipe another row wrote is its slot. */
static _PyJitRef
struct_arg(compiler *c, const _PyJitTplArg *a, uint16_t size)
{
    if (a->kind != _PyJIT_TPLARG_VALUE || !is_recipe_ref(c->w.val[a->index])) {
        return _PyTraceExpand_ArgRef(c, a, _PyJIT_REP_PTR);
    }
    const tpl_recipe *rec = &c->w.recipes[c->w.val[a->index] - REF_RECIPE];
    _PyJitRef slot = new_slot(c, size);
    for (int i = 0; i < rec->n; i++) {
        const _PyJitFieldInfo *f = &_PyJit_Fields[rec->field[i]];
        _PyJitRef v = rec->value[i];
        if (f->rep == _PyJIT_REP_WORD && f->shape == _PyJIT_SHAPE_SCALAR &&
            _PyJitIR_Span(c->ir).ins[v].rep == _PyJIT_REP_PTR) {
            /* A guarded field: the address of the entry's word */
            if (!is_const(c, v)) {
                (void)refuse(c, "a recipe's guarded %s is not feedback", f->name);
                return _PyJIT_NO_REF;
            }
            v = konst(c, _PyJIT_REP_WORD,
                      *(const int64_t *)(uintptr_t)const_value(c, v));
        }
        emit_node(c, _PyJitB_FieldStore(slot, _PyJIT_NO_REF, v, jit_field_from_raw((uint16_t)(rec->field[i])), -1),
                  _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    }
    return failed(c) ? _PyJIT_NO_REF : slot;
}

/* The second payload word of the case an op followed, from its out slot */
static _PyJitRef
second_word(compiler *c, uint8_t own)
{
    if (c->w.out_slot == _PyJIT_NO_REF) {
        (void)refuse(c, "a second payload word from an op without an out slot");
        return _PyJIT_NO_REF;
    }
    _PyJitRef r = emit_node(
        c, _PyJitB_mem_Load64(c->w.out_slot, 0),
        _PyJIT_REP_WORD, own, own == _PyJIT_OWN_BORROWED ? c->w.out_slot : _PyJIT_NO_REF,
        _PyJIT_NO_SNAP);
    if (own == _PyJIT_OWN_OWNED) {
        pending_add(c, r);
    }
    return r;
}

/* ---- Body ops ---- */

/* The operands of op as trace values, with a field op's constant index in
 * *imm; returns their count or -1 */
int
_PyTraceExpand_OpArgs(compiler *c, const _PyJitTplOp *op, _PyJitRef *args, int64_t *imm)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    int n = 0;
    *imm = 0;
    for (int i = 0; i < op->nargs; i++) {
        const _PyJitTplArg *a = TPL_ARG(c->w.tpl, op, i);
        uint8_t rep;
        if (_PyJitOp_IsFieldOp(op->op) && i == 1) {
            /* The index: an element's, the member itself, or a value */
            if (a->kind == _PyJIT_TPLARG_NOINDEX) {
                *imm = -1;
                continue;
            }
            if (a->kind == _PyJIT_TPLARG_CONST) {
                *imm = c->consts[a->index];
                continue;
            }
            _PyJitRef r = _PyTraceExpand_ArgRef(c, a, _PyJIT_REP_SIZE);
            if (r != _PyJIT_NO_REF && is_const(c, r)) {
                *imm = const_value(c, r);
                continue;
            }
            args[n++] = r;
            continue;
        }
        int j = _PyJitOp_IsFieldOp(op->op) && i > 1 ? i - 1 : i;
        rep = j < info->nargs ? info->args[j] : _PyJIT_REP_I64;
        if (_PyJitOp_IsFieldOp(op->op) && i == 2) {
            rep = _PyJit_Fields[op->aux].rep;
        }
        if (!_PyJitOp_IsFieldOp(op->op) && (info->structs >> j) & 1) {
            args[n++] = struct_arg(c, a, info->struct_size);
            continue;
        }
        args[n++] = _PyTraceExpand_ArgRef(c, a, rep);
    }
    c->w.out_slot = _PyJIT_NO_REF;
    if (!_PyJitOp_IsFieldOp(op->op) && info->out_size) {
        /* The out slot, the copy's last operand */
        c->w.out_slot = new_slot(c, info->out_size);
        args[n++] = c->w.out_slot;
    }
    return failed(c) ? -1 : n;
}

/* The owners op takes: bit i of its consume is its template operand i,
 * which is args[i - 1] past a field op's index that op_args made the imm */
void
_PyTraceExpand_Consume(compiler *c, const _PyJitTplOp *op, const _PyJitRef *args, int nargs)
{
    int folded = _PyJitOp_IsFieldOp(op->op) && nargs < op->nargs;
    for (int i = 0; i < op->nargs && i < 8; i++) {
        int j = folded && i > 1 ? i - 1 : i;
        if ((op->consume & (1 << i)) && j < nargs) {
            pending_remove(c, args[j]);
        }
    }
}

/* The IR word in the innermost snapshot frame that originated an own.Close,
 * recorded in snap->raise_entry (as word + 1) on _PyJIT_SNAP_AT snapshots so
 * _PyTrace_Exit preserves the exact prev -> next line/edge transition when
 * __del__ enables monitoring or tracing. */
static uint32_t
close_origin_word(const compiler *c)
{
    if (!c->w.returned) {
        return c->w.entry->word;
    }
    for (int i = c->w.k - 1; i >= 0; i--) {
        const _PyTraceLogEntry *e = &c->log->entries[i];
        if (e->depth < c->act.depth) {
            break;
        }
        if (e->depth == c->act.depth &&
            e->event != _PyTrace_EVENT_ENTER)
        {
            return e->word;
        }
    }
    return UINT32_MAX;
}

/* own.Close at the word's point: an exit there writes the homes and closes
 * the owners the word has not closed yet */
int
_PyTraceExpand_CloseOwnerAt(compiler *c, _PyJitRef r, int cont_op)
{
    pending_remove(c, r);
    if (uncounted(c, r)) {
        return 0;
    }
    if (_PyJitIR_Span(c->ir).ins[r].own != _PyJIT_OWN_OWNED) {
        return refuse(c, "a close of a value the trace does not own");
    }
    uint16_t snap;
    if (!c->w.published) {
        snap = _PyTraceExpand_ContSnapshot(c, _PyTRACE_CONT_AT, c->w.cur_block,
                                           cont_op, -1, _PyJIT_NO_REF);
    }
    else {
        snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_AT, c->w.next);
    }
    if (failed(c)) {
        return -1;
    }
    if (snap != _PyJIT_NO_SNAP && c->w.published) {
        uint32_t orig_w = close_origin_word(c);
        if (orig_w != UINT32_MAX) {
            _PyJitIR_SetSnapRaiseEntry(c->ir, snap, orig_w + 1);
        }
    }
    emit_node(c, _PyJitB_own_Close(r), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, snap);
    c->w.effect = 1;
    return failed(c) ? -1 : 0;
}

int
_PyTraceExpand_CloseOwner(compiler *c, _PyJitRef r)
{
    return _PyTraceExpand_CloseOwnerAt(c, r, c->w.cur_op + 1);
}

/* ---- Case edges ---- */

/* The words of the instruction being expanded */
uint32_t
_PyTraceExpand_WordLength(compiler *c)
{
    return c->w.tpl->size ? c->w.tpl->size
                          : (uint32_t)_PyIR_WordLength(c->act.words[c->w.entry->word]);
}

/* The exit of the word that the log took: _PyJIT_TPLEXIT_TARGET if the
 * next word is a target the word names, _PyJIT_TPLEXIT_NEXT if it is the
 * word after, else 0 */
static int
logged_exit(compiler *c)
{
    for (int i = 0; i < c->w.tpl->noperands; i++) {
        if (TPL_OPERAND(c->w.tpl, i)->kind == _PyJIT_TPLOPD_TARGET &&
            c->w.opd[i] == c->w.next) {
            return _PyJIT_TPLEXIT_TARGET;
        }
    }
    if (c->w.next == c->w.entry->word + _PyTraceExpand_WordLength(c)) {
        return _PyJIT_TPLEXIT_NEXT;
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
        const _PyJitTplEdge *e = TPL_EDGE(c->w.tpl, first + i);
        if (e->block == _PyJIT_TPL_NO_BLOCK || e->implicit ||
            e->exits == _PyJIT_TPLEXIT_MISS) {
            continue;
        }
        live++;
        last_live = i;
        if (e->freq != 2) {
            /* A cold edge (a leaf's raise) has no trail: the trace guards
             * against it whichever case the trail gives */
            hot++;
            last_hot = i;
            trails &= e->trail != _PyJIT_TPL_NO_TRAIL;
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
            const _PyJitTplEdge *e = TPL_EDGE(c->w.tpl, first + i);
            if (e->block != _PyJIT_TPL_NO_BLOCK && !e->implicit && e->trail == t) {
                return i;
            }
        }
        return -1;
    }
    int exit = logged_exit(c);
    int found = -1;
    for (int i = 0; exit && i < n; i++) {
        const _PyJitTplEdge *e = TPL_EDGE(c->w.tpl, first + i);
        if (e->block == _PyJIT_TPL_NO_BLOCK || e->implicit || !(e->exits & exit)) {
            continue;
        }
        if (found >= 0) {
            return -1;
        }
        found = i;
    }
    return found;
}

/* A type test of a logged operand (an exact-type test macro's arith.Eq of
 * the operand's Object.type and a constant type): 1 or 0 by the logged
 * type, else -1 (rop_templates.type_tested) */
static int
logged_type_test(compiler *c, _PyJitRef cond)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (sp.ins[cond].op != _PyJIT_OP_arith_Eq) {
        return -1;
    }
    _PyJitV_arith_Eq eq = _PyJitV_arith_Eq_sp(sp, cond);
    if (sp.ins[eq.a].op != _PyJIT_OP_obj_LoadField || !is_const(c, eq.b)) {
        return -1;
    }
    _PyJitV_obj_LoadField load = _PyJitV_obj_LoadField_sp(sp, eq.a);
    if (load.field != _PyJIT_FIELD_Object_type || load.index != _PyJIT_NO_REF) {
        return -1;
    }
    _PyJitRef subject = load.obj;
    if (sp.ins[subject].op == _PyJIT_OP_val_AsObject) {
        subject = _PyJitV_val_AsObject_sp(sp, subject).v;
    }
    const _PyTraceFact *f = logged_fact_of(c, subject);
    if (f == NULL || f->type == 0) {
        return -1;
    }
    return f->type == (uintptr_t)const_value(c, eq.b);
}

/* The Python type of a logged or constant value operand, or NULL */
static PyTypeObject *
logged_pytype(compiler *c, _PyJitRef r)
{
    const _PyTraceFact *f = logged_fact_of(c, r);
    if (f != NULL) {
        if (f->type != 0) {
            return _PyTrace_ResolveFactType(f);
        }
        if (f->tag == _PyTrace_TAG_INT) {
            return &PyLong_Type;
        }
        if (f->tag == _PyTrace_TAG_FLOAT) {
            return &PyFloat_Type;
        }
    }
    if (is_const(c, r) && _PyJitIR_Span(c->ir).ins[r].rep == _PyJIT_REP_WORD) {
        uint64_t bits = (uint64_t)const_value(c, r);
        if (bits != 0) {
            PyValue cv;
            memcpy(&cv, &bits, sizeof(cv));
            return PyValue_TYPE(cv);
        }
    }
    return NULL;
}

/* Decide builtins.Isinstance's subtype tests on the logged operand type and a
 * constant class so a false isinstance follows ^NotSub -> ^False instead of
 * blindly settling to the hot ^True edge (which emits a doomed guard and makes
 * a following BranchTruth fold to the wrong exit). */
static int
logged_isinstance_test(compiler *c, _PyJitRef cond)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    const _PyJitIns *ins = &sp.ins[cond];
    if (ins->op == _PyJIT_OP_builtins_IsInstanceOf) {
        _PyJitV_builtins_IsInstanceOf v = _PyJitV_builtins_IsInstanceOf_sp(sp, cond);
        PyTypeObject *xtp = logged_pytype(c, v.x);
        if (xtp != NULL && is_const(c, v.t)) {
            PyTypeObject *ctp = (PyTypeObject *)(uintptr_t)const_value(c, v.t);
            if (ctp != NULL && PyType_Check(ctp)) {
                return PyType_IsSubtype(xtp, ctp) ? 1 : 0;
            }
        }
        return -1;
    }
    if (ins->op == _PyJIT_OP_builtins_IsInstanceOfAny) {
        _PyJitV_builtins_IsInstanceOfAny v = _PyJitV_builtins_IsInstanceOfAny_sp(sp, cond);
        PyTypeObject *xtp = logged_pytype(c, v.x);
        if (xtp != NULL && is_const(c, v.t)) {
            PyObject *tup = (PyObject *)(uintptr_t)const_value(c, v.t);
            if (tup != NULL && PyTuple_CheckExact(tup)) {
                Py_ssize_t n = Py_SIZE(tup);
                const PyValue *items = _PyTuple_ITEMS(tup);
                for (Py_ssize_t i = 0; i < n; i++) {
                    PyValueBorrow iv = PyValue_Borrow(items[i]);
                    if (!PyValue_IsObject(iv)) {
                        return -1;
                    }
                    PyObject *item = PyValue_AsKnownObjectBorrow(iv);
                    if (!PyType_Check(item)) {
                        return -1;
                    }
                    if (xtp == (PyTypeObject *)item ||
                        PyType_IsSubtype(xtp, (PyTypeObject *)item)) {
                        return 1;
                    }
                }
                return 0;
            }
        }
        return -1;
    }
    if (ins->op == _PyJIT_OP_builtins_IsTypeOf) {
        _PyJitV_builtins_IsTypeOf v = _PyJitV_builtins_IsTypeOf_of(c->ir, cond);
        PyTypeObject *xtp = logged_pytype(c, v.x);
        if (xtp != NULL && is_const(c, v.c)) {
            PyValue cv = {(uint64_t)const_value(c, v.c)};
            if (PyValue_IsObject(cv)) {
                return (PyObject *)xtp == PyValue_AsKnownObjectBorrow(cv) ? 1 : 0;
            }
            return 0;
        }
        return -1;
    }
    return -1;
}

/* A test row's result on the logged operands (jit.md 3.2): 0 when a
 * logged fact fails one of its test facts, which are necessary for true; 1
 * when every one holds and the row is declared `decides`, so they are
 * sufficient too; 1 when every fact of one of its sufficient(...) sets
 * holds, and 0 when the sets decide it and each has a fact that fails;
 * else -1, which the log's own case settles or nothing does */
static int
logged_test(compiler *c, _PyJitRef cond)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    const _PyJitIns *ins = &sp.ins[cond];
    const _PyJitOpInfo *test = test_of(ins->op);
    if (test == NULL) {
        return logged_type_test(c, cond);
    }
    const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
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
            for (int b = 0; b < _PyJIT_FACT_COUNT; b++) {
                if (test->sufficient[i].facts & _PyJIT_FACT_BIT(b)) {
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
        const _PyJitTplEdge *e = TPL_EDGE(c->w.tpl, first + i);
        if (i != chosen && !e->implicit && e->resume) {
            return 1;
        }
    }
    return 0;
}

/* Take edge e with payload: bind the target block's parameters */
static int
take_edge(compiler *c, int edge, _PyJitRef payload, int *block)
{
    const _PyJitTplEdge *e = TPL_EDGE(c->w.tpl, edge);
    if (e->block == _PyJIT_TPL_NO_BLOCK) {
        return refuse(c, "the logged path misses to the generic arm");
    }
    const _PyJitTplBlock *b = TPL_BLOCK(c->w.tpl, e->block);
    int npayload = b->nparams - e->nargs;
    _PyJitRef bound[_PyJIT_TPL_MAX_VALUES];
    for (int i = 0; i < e->nargs; i++) {
        int p = TPL_PARAM(c->w.tpl, b, npayload + i);
        const _PyJitTplArg *a = TPL_EDGE_ARG(c->w.tpl, e, i);
        if (a->kind == _PyJIT_TPLARG_VALUE && is_recipe_ref(c->w.val[a->index])) {
            bound[i] = c->w.val[a->index];
            continue;
        }
        bound[i] = _PyTraceExpand_ArgRef(c, a, _PyJIT_TPLV_REP(TPL_VALUE(c->w.tpl, p)));
    }
    if (npayload > 2) {
        return refuse(c, "an edge with %d payload words", npayload);
    }
    if (npayload >= 1) {
        if (payload == _PyJIT_NO_REF) {
            return refuse(c, "an edge with a payload from an op without one");
        }
        c->w.val[TPL_PARAM(c->w.tpl, b, 0)] = payload;
    }
    if (npayload == 2 && c->w.val[TPL_PARAM(c->w.tpl, b, 1)] == _PyJIT_NO_REF) {
        /* expand_cases loaded the second word from the out slot */
        return refuse(c, "an edge with a second payload word the op did not give");
    }
    for (int i = 0; i < e->nargs; i++) {
        c->w.val[TPL_PARAM(c->w.tpl, b, npayload + i)] = bound[i];
    }
    *block = e->block;
    return failed(c) ? -1 : 0;
}

/* True when the untaken edge of a post-publish branch simply drains pending
 * finalizers (if any) and exits to the next word: an exit snapshot at
 * c->w.next performs both without needing a continuation snapshot (which
 * binding templates cannot carry). */
static int
untaken_is_drain_next(compiler *c, int first, int chosen)
{
    const _PyJitTpl *t = c->w.tpl;
    const _PyJitTplEdge *e = TPL_EDGE(t, first + (1 - chosen));
    if (e->block == _PyJIT_TPL_NO_BLOCK) {
        return 0;
    }
    uint16_t bid = e->block;
    for (int hops = 0; hops < 4; hops++) {
        const _PyJitTplBlock *b = TPL_BLOCK(t, bid);
        if (b->nops == 1) {
            const _PyJitTplOp *o0 = TPL_OP(t, b->ops);
            if (o0->code == _PyJIT_TPL_GOTO) {
                const _PyJitTplEdge *ge = TPL_EDGE(t, o0->aux);
                if (ge->block == _PyJIT_TPL_NO_BLOCK) {
                    return 0;
                }
                bid = ge->block;
                continue;
            }
            return o0->code == _PyJIT_TPL_EXIT && o0->aux == 0;
        }
        if (b->nops == 2) {
            const _PyJitTplOp *o0 = TPL_OP(t, b->ops);
            const _PyJitTplOp *o1 = TPL_OP(t, b->ops + 1);
            return o0->code == _PyJIT_TPL_OP &&
                   o0->op == _PyJIT_OP_frame_DrainFinalizers &&
                   o1->code == _PyJIT_TPL_EXIT && o1->aux == 0;
        }
        return 0;
    }
    return 0;
}

/* Return the value operand (`%dv`) that Return.Empty's frame.Deliver will
 * write into the caller's return slot, even when expanding inside the inlined
 * frame.FinalizersPending macro block rather than ^Deliver itself. */
static _PyJitRef
find_return_deliver_value(compiler *c)
{
    const _PyJitTpl *t = c->w.tpl;
    for (int b = 0; b < t->nblocks; b++) {
        const _PyJitTplBlock *blk = TPL_BLOCK(t, b);
        for (int i = 0; i < blk->nops; i++) {
            const _PyJitTplOp *o = TPL_OP(t, blk->ops + i);
            if (o->code == _PyJIT_TPL_OP &&
                o->op == _PyJIT_OP_frame_WriteSlot && o->nargs >= 2)
            {
                const _PyJitTplArg *a = TPL_ARG(t, o, o->nargs - 1);
                if (a->kind == _PyJIT_TPLARG_VALUE && a->index < t->nvalues) {
                    return c->w.val[a->index];
                }
            }
        }
    }
    return _PyJIT_NO_REF;
}

static int
expand_branch(compiler *c, const _PyJitTplOp *op, int *block)
{
    _PyJitRef cond = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, 0), _PyJIT_REP_BOOL);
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
    if (chosen >= 0 && TPL_EDGE(c->w.tpl, op->aux)->trail != _PyJIT_TPL_NO_TRAIL) {
        /* A branch on a leaf's payload logged its edge: the trace takes
         * the logged case whichever way it settles the branch */
        if (c->w.ncases >= c->w.entry->ncases ||
            c->w.entry->cases[c->w.ncases++] != TPL_EDGE(c->w.tpl, op->aux + chosen)->trail) {
            return refuse(c, "the trace settles a branch the log took the other way");
        }
    }
    /* After compile-time proofs (constant, guarded, or known condition),
     * consult recorded operand facts before falling back to frequency-based
     * non-cold defaults in settle().  This keeps exact-type and tag branches
     * (e.g. SetContainsFast's ExactStr / BothInlineInt checks on tuple/float
     * keys) aligned with the logged slow path while still emitting the runtime
     * guard on the chosen direction. */
    if (chosen < 0 && TPL_EDGE(c->w.tpl, op->aux)->settle == _PyJIT_SETTLE_FACTS) {
        int t = logged_test(c, cond);
        chosen = t < 0 ? -1 : !t;
    }
    else if (chosen < 0) {
        int t = logged_isinstance_test(c, cond);
        if (t < 0) {
            t = logged_test(c, cond);
        }
        if (t >= 0) {
            int cand = !t;
            const _PyJitTplEdge *e0 = TPL_EDGE(c->w.tpl, op->aux);
            const _PyJitTplEdge *ec = TPL_EDGE(c->w.tpl, op->aux + cand);
            if (e0->trail != _PyJIT_TPL_NO_TRAIL) {
                if (c->w.ncases >= c->w.entry->ncases ||
                    c->w.entry->cases[c->w.ncases++] != ec->trail)
                {
                    return refuse(c, "the trace settles a branch the log took the other way");
                }
            }
            chosen = cand;
        }
        else {
            chosen = settle(c, op->aux, 2);
        }
    }
    if (chosen < 0) {
        return refuse(c, "the case edge at block %u is not settled by the log",
                      (unsigned)(op - TPL_OP(c->w.tpl, 0)));
    }
    if (guard && !(c->w.returned_virtual && !c->w.return_delivered && chosen == 1)) {
        /* A completion's own result is its one outstanding owner, which
         * makes its other edges post-action; before its effects a guard
         * exits to the completion word, which dispatches it afresh.
         * For Return.Empty's pre-deliver FinalizersPending check:
         * - a virtual return skips the pre-deliver check because its retired
         *   owners close at frame.Deliver and the queue check runs at exit;
         * - a materialized return into an unobservable temporary destination
         *   (slot >= nlocals, uncounted old owner) delivers in virtual state
         *   so the guard keeps an AT snapshot;
         * - any observable local/counted destination uses a continuation
         *   snapshot (with zero releases) so callee finalizers drain before
         *   frame.Deliver writes the caller's slot. */
        int pre_deliver_cont = 0;
        if (c->w.returned && !c->w.return_delivered) {
            const _PyTraceLFrame *lf = _PyTraceState_ReturnedLFrame(c);
            const _PyTraceLFrame *caller_lf = _PyJitIR_LFrameAt(c->ir, lf->caller);
            _PyJitRef dv = find_return_deliver_value(c);
            int has_other_pending = 0;
            for (int pi = 0; pi < c->w.npending; pi++) {
                if (c->w.pending[pi] != dv) {
                    has_other_pending = 1;
                    break;
                }
            }
            if (!lf->complete && lf->return_slot >= caller_lf->nlocals &&
                !has_other_pending && dv != _PyJIT_NO_REF &&
                (uncounted(c, dv) || _PyJitIR_Span(c->ir).ins[dv].own == _PyJIT_OWN_OWNED))
            {
                _PyJitRef old_dst = _PyTraceState_ReadSlot(c, lf->return_slot, 0);
                if (failed(c)) {
                    return -1;
                }
                if (old_dst == _PyJIT_NO_REF || uncounted(c, old_dst)) {
                    pending_remove(c, dv);
                    _PyTraceState_SetHome(c, lf->return_slot, dv);
                    c->w.return_delivered = 1;
                    c->w.return_saved_old = old_dst;
                }
                else {
                    pre_deliver_cont = 1;
                }
            }
            else {
                pre_deliver_cont = 1;
            }
        }
        int snap_next = c->w.published && !c->w.returned &&
                        c->w.npending == 0 && c->w.nretired_span == 0 &&
                        c->w.next == c->w.entry->word + _PyTraceExpand_WordLength(c) &&
                        untaken_is_drain_next(c, op->aux, chosen);
        int cont = pre_deliver_cont ? 1
                   : snap_next ? -1
                   : (((c->w.python || !c->w.returned) &&
                       c->w.effect) ||
                      ((!c->w.completing || c->w.effect) &&
                       post_action_untaken(c, op->aux, 2, chosen)));
        if (_PyTraceExpand_GuardWith(c, cond, chosen == 0, cont) < 0) {
            return -1;
        }
    }
    return take_edge(c, op->aux + chosen, _PyJIT_NO_REF, block);
}

#if SIZEOF_VOID_P > 4 && defined(_Py_COMPACT_ASCII_OBJECT)
/* Inline obj.SetContains for 1-char compact-ASCII bitmap sets/frozensets
 * (SET_ASCII_MASK128 in so->smalltable[0..1] or SET_ASCII_MASK64 in so->finger).
 * All set-side loads & guards use pure mem.Load* ops on `so` so trace_fold's
 * peeled-loop invariant analysis hoists them completely out of loops with no
 * heap writes.  Returns 1 if inlined, 0 to fall back to the C call, -1 on error. */
static _PyJitRef
trace_set_sink_emit_op(void *ctx, uint16_t op, uint8_t rep, uint16_t field,
                       int64_t imm, const _PyJitRef *args, int nargs)
{
    compiler *c = (compiler *)ctx;
#ifndef NDEBUG
    {
        _PyJitRef exp_keeper = _PyJIT_NO_REF;
        uint8_t exp_own = _PyJitOp_SinkOwn(op, rep, c->ir, args, nargs, &exp_keeper);
        assert(exp_own == _PyJIT_OWN_NONE && exp_keeper == _PyJIT_NO_REF);
        assert(_PyJit_Ops[op].spends == 0);
    }
#endif
    return emit(c, op, rep, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
                _PyJIT_NO_SNAP, field, imm, args, nargs);
}

static _PyJitRef
trace_set_sink_emit_const(void *ctx, uint8_t rep, int64_t val)
{
    return konst((compiler *)ctx, rep, val);
}

static int
trace_set_sink_emit_guard(void *ctx, _PyJitRef cond)
{
    return _PyTraceExpand_GuardWith((compiler *)ctx, cond, 1, 0);
}

static int
try_inline_set_contains(compiler *c, const _PyJitTplOp *op,
                        _PyJitRef set_v, _PyJitRef key_v, int chosen)
{
    if (chosen != 0 && chosen != 1) {
        return 0;
    }
    if (c->w.effect) {
        return 0;
    }
    /* Avoid re-speculating on the entry word of a side trace (which may have
     * exited because the set was not ASCII-bitmap-ready or the key was not
     * 1-char compact ASCII). */
    if (c->lp.side && c->w.k == 0) {
        return 0;
    }

    const _PyJitFacts *facts = _PyTraceEmit_Facts(c->em);
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    uint32_t at = sp.n;
    int key_is_ascii_char = (key_v < at &&
        (sp.ins[key_v].op == _PyJIT_OP_obj_UnicodeAsciiChar ||
         sp.ins[key_v].op == _PyJIT_OP_obj_AsciiCharAt) &&
        _PyJitFacts_Decide(facts, _PyJIT_FACT_PRESENT, NULL, key_v, at) == 1);
    int key_is_exact_str = key_is_ascii_char ||
        (_PyJitFacts_Decide(facts, _PyJIT_FACT_EXACT, &PyUnicode_Type, key_v, at) == 1);

    if (!key_is_exact_str) {
        PyTypeObject *ktp = logged_pytype(c, key_v);
        if (ktp != &PyUnicode_Type) {
            return 0;
        }
    }

    int have_const_mask = 0;
    uint64_t const_m0 = 0, const_m1 = 0;
    if (is_const(c, set_v) && sp.ins[set_v].rep == _PyJIT_REP_WORD) {
        uint64_t bits = (uint64_t)const_value(c, set_v);
        PyValue sv;
        memcpy(&sv, &bits, sizeof(sv));
        if (PyValue_IsObject(sv)) {
            PyObject *so_obj = PyValue_AsKnownObjectBorrow(sv);
            if (PyFrozenSet_CheckExact(so_obj)) {
                PySetObject *so = (PySetObject *)so_obj;
                if (so->used <= 0 || so->used > 128) {
                    return 0;
                }
                uint64_t m0 = 0, m1 = 0;
                int all_ascii = 1;
                setentry *entry = so->table;
                setentry *limit = entry + so->mask;
                for (; entry <= limit; entry++) {
                    PyValue k = entry->key;
                    if (_PyValue_Word(k) == 0 ||
                        (PyValue_IsPointerSpace(k) &&
                         _PyValue_AsKnownObjectBorrowPointer(k) == _PySet_Dummy)) {
                        continue;
                    }
                    if (!PyValue_IsPointerSpace(k)) {
                        all_ascii = 0;
                        break;
                    }
                    PyObject *ko = _PyValue_AsKnownObjectBorrowPointer(k);
                    if (!PyUnicode_CheckExact(ko) ||
                        PyUnicode_GET_LENGTH(ko) != 1 ||
                        !PyUnicode_IS_COMPACT_ASCII(ko)) {
                        all_ascii = 0;
                        break;
                    }
                    unsigned int ch = PyUnicode_1BYTE_DATA(ko)[0];
                    if (ch < 64) {
                        m0 |= UINT64_C(1) << ch;
                    }
                    else {
                        m1 |= UINT64_C(1) << (ch - 64);
                    }
                }
                if (!all_ascii) {
                    return 0;
                }
                have_const_mask = 1;
                const_m0 = m0;
                const_m1 = m1;
            }
            else if (PySet_CheckExact(so_obj)) {
                uint16_t st = so_obj->ob_flags & _Py_SET_ASCII_STATE_MASK;
                if (st == _Py_SET_ASCII_STATE_NONE) {
                    return 0;
                }
            }
        }
    }
    else if (!key_is_ascii_char) {
        if (is_const(c, key_v) && sp.ins[key_v].rep == _PyJIT_REP_WORD) {
            uint64_t kbits = (uint64_t)const_value(c, key_v);
            PyValue kv;
            memcpy(&kv, &kbits, sizeof(kv));
            if (!PyValue_IsObject(kv)) {
                return 0;
            }
            PyObject *ko = PyValue_AsKnownObjectBorrow(kv);
            if (!PyUnicode_CheckExact(ko) || PyUnicode_GET_LENGTH(ko) != 1 ||
                !PyUnicode_IS_COMPACT_ASCII(ko)) {
                return 0;
            }
        }
        else {
            const _PyTraceFact *kf = logged_fact_of(c, key_v);
            if (kf == NULL || kf->tag != _PyTrace_TAG_IMMORTAL) {
                return 0;
            }
        }
    }

    uint32_t word = c->w.entry->word;

    _PyJitEmitSink sink = {
        .ctx = c,
        .emit_op = trace_set_sink_emit_op,
        .emit_const = trace_set_sink_emit_const,
        .emit_guard = trace_set_sink_emit_guard,
    };

    /* 1. Guard set/frozenset ASCII bitmap state (skipped for constant frozenset). */
    _PyJitRef so = _PyJIT_NO_REF;
    if (!have_const_mask) {
        so = emit_node(c, _PyJitB_val_AsObject(set_v),
                       _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (_PyJitIntrinsic_GuardSetAsciiMask128(&sink, so) < 0) {
            return -1;
        }
    }

    /* 2. Guard key_v is an exact 1-char compact-ASCII PyUnicodeObject, then
     *    probe the 128-bit bitmap branchlessly via shared sink helper. */
    if (_PyJitFacts_Decide(_PyTraceEmit_Facts(c->em), _PyJIT_FACT_OBJECT,
                           NULL, key_v, _PyJitIR_NIns(c->ir)) != 1) {
        if (_PyTraceExpand_KindGuard(c, key_v, _PyJIT_KIND_OBJECT, word) < 0) {
            return -1;
        }
    }
    _PyJitRef ko = emit_node(c, _PyJitB_val_AsObject(key_v),
                             _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef is_hit = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_EmitSetAsciiCharProbe128(
            &sink, so, ko, have_const_mask, const_m0, const_m1,
            !key_is_exact_str, !key_is_ascii_char, &is_hit) < 0) {
        return -1;
    }
    if (_PyTraceExpand_GuardWith(c, is_hit, chosen == 0, 0) < 0) {
        return -1;
    }
    return failed(c) ? -1 : 1;
}
#endif

static int
expand_cases(compiler *c, const _PyJitTplOp *op, int *block)
{
    _PyJitRef args[_PyJIT_MAX_ARGS + 1];
    int64_t imm, index, value;
    int n = _PyTraceExpand_OpArgs(c, op, args, &imm);
    int vcase = n < 0 ? -1 : _PyTraceVFrame_Cases(c, op->op, args, n);
    if (vcase < 0 || _PyTraceExpand_Require(c, op->op, args, n) < 0) {
        return -1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    _PyJitRef payload = _PyJIT_NO_REF;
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
        /* Skip interpreter adaptive-specialization ticking inside compiled
         * traces once feedback is shared, unreachable, megamorphic, or
         * saturated at MAX_BACKOFF (or in production _PyTRACE_ON loops after
         * warmup), avoiding an opaque C call and writes(Raw.*) alias barrier
         * on every iteration while keeping early adaptation active in tests. */
        if (op->op == _PyJIT_OP_fb_Tick && chosen == 0) {
            const _PyFbHeader *fh = _PyTraceExpand_FbEntry(c);
            if (fh != NULL) {
                uint16_t cur_cnt = FT_ATOMIC_LOAD_UINT16_RELAXED(
                    fh->counter.value_and_backoff);
                PyInterpreterState *interp = _PyInterpreterState_GET();
                int prod_trace = interp != NULL &&
                    interp->ceval.jit_config.trace_mode == _PyTRACE_ON;
                if (fh == _PyIR_FbEntry(c->act.words, IR_FB_SHARED) ||
                    backoff_counter_is_unreachable(fh->counter) ||
                    fh->state == FB_MEGA ||
                    (cur_cnt & BACKOFF_MASK) >= MAX_BACKOFF ||
                    prod_trace)
                {
                    return take_edge(c, op->aux + chosen, _PyJIT_NO_REF, block);
                }
            }
        }
#if SIZEOF_VOID_P > 4 && defined(_Py_COMPACT_ASCII_OBJECT)
        if (op->op == _PyJIT_OP_obj_SetContains && n == 2) {
            int inl = try_inline_set_contains(c, op, args[0], args[1], chosen);
            if (inl < 0) {
                return -1;
            }
            if (inl > 0) {
                return take_edge(c, op->aux + chosen, _PyJIT_NO_REF, block);
            }
        }
#endif
        {
            _PyJitRef intrin_res = _PyJIT_NO_REF;
            _PyJitRef intrin_res2 = _PyJIT_NO_REF;
            int inl = _PyTraceExpand_TryInlineCallCases(c, op, args, n,
                                                        chosen, &intrin_res,
                                                        &intrin_res2);
            if (inl < 0) {
                return -1;
            }
            if (inl > 0) {
                if (intrin_res2 != _PyJIT_NO_REF) {
                    const _PyJitTplEdge *ie = TPL_EDGE(c->w.tpl, op->aux + chosen);
                    if (ie->block != _PyJIT_TPL_NO_BLOCK &&
                        TPL_BLOCK(c->w.tpl, ie->block)->nparams - ie->nargs == 2) {
                        int p1 = TPL_PARAM(c->w.tpl, TPL_BLOCK(c->w.tpl, ie->block), 1);
                        c->w.val[p1] = intrin_res2;
                    }
                }
                return take_edge(c, op->aux + chosen, intrin_res, block);
            }
        }
        /* A row that runs Python, and a call after one, after the word's
           effects or with a post-action case it does not follow, leave by
           the cases they do not follow through a continuation (Calls into
           Python) */
        int python = python_row(op->op);
        int post = post_action_untaken(c, op->aux, op->flags, chosen);
        int returned = python || ((c->w.python || c->w.effect || post) &&
                                  info->lowering == _PyJIT_LOWER_CALL);
        /* A continuation reads the second payload word of a case not
           followed from the out slot; any other exit has the first only */
        if (info->out_size && !info->struct_size && !(returned && info->ncases > 1) &&
            _PyTraceExpand_SecondUnfollowed(c, op->aux, op->flags, chosen)) {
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
        uint16_t snap = _PyJIT_NO_SNAP;
        if (info->ncases > 1 && returned) {
            snap = _PyTraceExpand_ContSnapshot(c, _PyTRACE_CONT_RETURNED, c->w.cur_block,
                                               c->w.cur_op, chosen, _PyJIT_NO_REF);
        }
        else if (info->ncases > 1) {
            if (c->w.effect) {
                return refuse(c, "a guard after the word's effects needs an out-of-line path");
            }
            /* The row takes its spent operands on every case (a leaf's
             * `spends`), so the exit of a case it does not follow does not
             * close them again */
            _PyTraceExpand_Consume(c, op, args, n);
            snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE, c->w.entry->word);
        }
        if (failed(c)) {
            return -1;
        }
        /* The payload's value: the followed edge's target's first parameter */
        const _PyJitTplEdge *e = TPL_EDGE(c->w.tpl, op->aux + chosen);
        int pvalue = _PyJIT_TPL_NO_VALUE;
        if (e->block != _PyJIT_TPL_NO_BLOCK) {
            const _PyJitTplBlock *b = TPL_BLOCK(c->w.tpl, e->block);
            if (b->nparams > e->nargs) {
                pvalue = TPL_PARAM(c->w.tpl, b, 0);
            }
        }
        uint8_t rep = info->cases[chosen];
        _PyJitRef keeper;
        uint8_t own = _PyTraceExpand_OwnOf(c, pvalue, rep, &keeper);
        payload = emit(c, op->op, _PyJIT_REP_NONE, own, keeper, snap, 0, chosen,
                       args, n);
        if (payload != _PyJIT_NO_REF &&
            c->w.ncase_refs < (int)Py_ARRAY_LENGTH(c->w.case_ref_op))
        {
            c->w.case_ref_op[c->w.ncase_refs] = (uint16_t)(op - TPL_OP(c->w.tpl, 0));
            c->w.case_ref_val[c->w.ncase_refs] = payload;
            c->w.ncase_refs++;
        }
        if (_PyTraceExpand_Witness(c, op, payload) < 0) {
            return -1;
        }
        if (own == _PyJIT_OWN_OWNED) {
            pending_add(c, payload);
        }
        _PyTraceExpand_Consume(c, op, args, n);
        if (effectful(op->op)) {
            c->w.effect = 1;
        }
        if (info->binds_args && chosen == 0 && c->w.inlining) {
            /* A binder's frame (push_plan): the arguments it bound are in
             * the frame's slots, which the callee's reads load */
            _PyTraceState_Bound(c, payload);
            _PyTraceExpand_BinderTookOperands(c);
            if (_PyJitOp_CallHomesProtocol(op->op) == JIT_HOMES_PUSH_INIT) {
                /* The binder put the new instance in the callable's home
                 * (a count of its own) and in __init__'s first slot.  The
                 * trace owns the home's count: it loads from the home, not
                 * from the callee's frame, whose retirement closes the
                 * callee's slots' owners */
                if (is_vframe(c->act.frame) && _PyTraceVFrame_Materialize(c) < 0) {
                    return -1;
                }
                int home = (int)IR_B(c->act.words[c->w.entry->word]);
                _PyJitRef instance = emit_node(
                    c, _PyJitB_frame_LoadSlot(c->act.frame, _PyJIT_NO_REF, home),
                    _PyJIT_REP_WORD, _PyJIT_OWN_OWNED, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                _PyTraceState_SetHome(c, home, instance);
            }
        }
        else if (chosen == 0 && _PyJitOp_TransfersCallHomes(op->op) &&
                 !info->new_frame) {
            /* Non-frame-pushing call_homes(transfer) ops (such as generator
             * creation) move temporary operands directly out of caller slots. */
            _PyTraceExpand_BinderTookOperands(c);
        }
        if (pvalue == _PyJIT_TPL_NO_VALUE) {
            payload = _PyJIT_NO_REF;
        }
        if (e->block != _PyJIT_TPL_NO_BLOCK &&
            TPL_BLOCK(c->w.tpl, e->block)->nparams - e->nargs == 2) {
            /* The second payload word, from the out slot, before a
             * continuation after the call captures it (cont_edge) */
            int p1 = TPL_PARAM(c->w.tpl, TPL_BLOCK(c->w.tpl, e->block), 1);
            _PyJitRef second_keeper;
            c->w.val[p1] = second_word(
                c, _PyTraceExpand_OwnOf(c, p1, _PyJIT_REP_WORD, &second_keeper));
            if (failed(c)) {
                return -1;
            }
        }
        if (python && _PyTraceExpand_AfterCall(c, op->op, _PyTRACE_CONT_CASE, c->w.cur_block,
                                               c->w.cur_op, chosen, payload) < 0) {
            return -1;
        }
    }
    if (failed(c)) {
        return -1;
    }
    return take_edge(c, op->aux + chosen, payload, block);
}

/* ---- Words ---- */

/* The trace's value for a home operand of frame.Publish, or -1 for a home
 * the word's flags make a local, which a publish does not spend */
static int
publish_slot(compiler *c, int operand)
{
    return c->w.opd_local[operand] ? -1 : (int)c->w.opd[operand];
}

/* Obtain an owned (or uncounted) reference to home `slot`'s current value
 * when overwriting or evicting it.  In an inlined callee pushed by a binder
 * (push_plan, push_init, etc.), an untouched bound parameter or free-variable
 * slot was read by borrow; promote it via an owned load of Frame.slots[slot]
 * right before writing or clearing the slot. */
_PyJitRef
_PyTraceExpand_PromoteHomeOwner(compiler *c, int slot, _PyJitRef r)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (uncounted(c, r) || sp.ins[r].own == _PyJIT_OWN_OWNED) {
        return r;
    }
    if (c->act.depth > 0 && !is_vframe(c->act.frame) &&
        !_PyTraceState_LevelWritten(c, c->act.depth, slot) &&
        sp.ins[r].own == _PyJIT_OWN_BORROWED &&
        sp.ins[r].op == _PyJIT_OP_frame_LoadSlot &&
        sp.ins[r].nargs == 1 &&
        _PyJitV_frame_LoadSlot_sp(sp, r).frame == c->act.frame &&
        _PyJitV_frame_LoadSlot_sp(sp, r).slot == slot) {
        _PyJitRef owned = emit_node(
            c, _PyJitB_frame_LoadSlot(c->act.frame, _PyJIT_NO_REF, slot),
            _PyJIT_REP_WORD, _PyJIT_OWN_OWNED, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        return failed(c) ? _PyJIT_NO_REF : owned;
    }
    return _PyJIT_NO_REF;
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
    if (next->depth != c->act.depth ||
        next->event == _PyTrace_EVENT_ENTER ||
        c->act.code == NULL || c->act.code->_co_exec == NULL ||
        next->word >= c->act.code->_co_exec->nwords)
    {
        return 0;
    }
    /* EVENT_RESIDUAL stores the residual callee's code index in next->code,
     * while next->word is in the current frame (c->act.code). */
    if (next->event != _PyTrace_EVENT_RESIDUAL &&
        (next->code >= c->log->ncodes ||
         c->log->codes[next->code].code != c->act.code))
    {
        return 0;
    }
    const _PyJitTpl *t = template_of(next->arm);
    if (t != NULL && t->noperands == 0 && t->ncands > 0) {
        /* A generic arm's template is not walked: its candidates share its
         * operands (rop_record.candidate_arms) */
        t = template_of(_PyJit_TplCandidates[t->cands]);
    }
    if (t == NULL) {
        return 0;
    }
    const _PyIRWord *w = &c->act.words[next->word];
    for (int i = 0; i < next->nfacts; i++) {
        int kind = tag_kind(next->facts[i].tag);
        if (kind == _PyJIT_KIND_ANY) {
            continue;
        }
        for (int j = 0; j < t->noperands; j++) {
            const _PyJitTplOperand *o = TPL_OPERAND(t, j);
            if (o->kind != _PyJIT_TPLOPD_HOME || o->part != 0 ||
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
                if (have == _PyJIT_KIND_IMMORTAL && kind == _PyJIT_KIND_OBJECT) {
                    continue;
                }
                if (have != _PyJIT_KIND_ANY && have != kind) {
                    return refuse(c, "the next entry's tag class of slot %d is not the "
                                  "kind the trace writes there (the log took an overflow "
                                  "or NaN path)", slot);
                }
            }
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
    const _PyJitTpl *t = &_PyJit_Templates[lf->complete];
    if (!t->traceable) {
        return refuse(c, "the completion %s is not traceable: %s", t->name,
                      _PyJit_TplStrings[t->reason]);
    }
    _PyJitRef v = _PyTraceState_ReadSlot(c, lf->return_slot, 0);
    if (failed(c)) {
        return -1;
    }
    if (!uncounted(c, v) && _PyJitIR_Span(c->ir).ins[v].own != _PyJIT_OWN_OWNED) {
        return refuse(c, "a result the trace does not own");
    }
    _PyTraceState_SetHome(c, lf->return_slot, konst(c, _PyJIT_REP_WORD, 0));
    _PyTraceLogEntry site = *c->w.entry;
    site.word = lf->call_word;
    const _PyTraceLogEntry *entry = c->w.entry;
    const _PyJitTpl *tpl = c->w.tpl;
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

/* Emit the deferred finalizer-queue guard for a virtual inlined return after
 * frame.Deliver has closed the retired virtual owners and displaced old slot. */
static int
emit_virtual_return_finalizer_guard(compiler *c, uint32_t word)
{
    uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_AT, word);
    if (failed(c)) {
        return -1;
    }
    emit_node(c, _PyJitB_own_DrainFence(_PyJIT_DRAIN_FENCE_FINALIZERS),
              _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, snap);
    return failed(c) ? -1 : 0;
}

static int
expand_exit_op(compiler *c, const _PyJitTplOp *op)
{
    const _PyJitTpl *t = c->w.tpl;
    uint32_t to;
    if (op->aux == _PyJIT_TPL_EXIT_ENTER) {
        if (c->w.nretired_span != 0) {
            return refuse(c, "%d retired span owners left at the word's end",
                          c->w.nretired_span);
        }
        _PyJitRef f = _PyTraceExpand_ArgRef(c, TPL_ARG(t, op, 0), _PyJIT_REP_PTR);
        /* The result goes to the home that the resume point defines, or for
         * a completing call to the discard slot of the caller's code */
        int dst = t->completion
            ? (int)_PyFrame_DiscardSlotForCodeObject(c->act.code)
            : (int)c->w.opd[TPL_ARG(t, op, 1)->index];
        return failed(c) ? -1 : _PyTraceState_EnterCallee(c, f, dst, t->completion);
    }
    if (op->aux == _PyJIT_TPL_EXIT_RETURN) {
        _PyJitRef to_frame = _PyTraceExpand_ArgRef(c, TPL_ARG(t, op, 0), _PyJIT_REP_PTR);
        _PyJitRef head = _PyTraceExpand_ArgRef(c, TPL_ARG(t, op, 1), _PyJIT_REP_PTR);
        if (failed(c)) {
            return -1;
        }
        if (!c->w.returned || to_frame != c->act.frame || !is_const(c, head)) {
            return refuse(c, "a return the trace did not inline");
        }
        const _PyTraceLFrame *lf = _PyTraceState_ReturnedLFrame(c);
        if (lf->complete) {
            if ((const _PyInstr *)(uintptr_t)const_value(c, head) != IR_COMPLETE_HEAD) {
                return refuse(c, "a completing call returns to a word");
            }
            if (c->w.nretired_span != 0) {
                return refuse(c, "%d retired span owners left at the word's end",
                              c->w.nretired_span);
            }
            if (c->w.npending) {
                return refuse(c, "%d owners left at the word's end", c->w.npending);
            }
            if (c->w.returned_virtual &&
                emit_virtual_return_finalizer_guard(c, lf->call_word) < 0)
            {
                return -1;
            }
            return expand_completion(c, lf);
        }
        to = (uint32_t)((const _PyIRWord *)(uintptr_t)const_value(c, head) - c->act.words);
    }
    else if (op->aux == 0) {
        to = c->w.entry->word + _PyTraceExpand_WordLength(c);
    }
    else if (op->aux == 1) {
        to = (uint32_t)c->w.opd[TPL_ARG(t, op, 0)->index];
    }
    else if (op->aux == _PyJIT_TPL_EXIT_RAISE) {
        return refuse(c, "the logged path raises");
    }
    else if (op->aux == _PyJIT_TPL_EXIT_REDIRECT) {
        return refuse(c, "the logged path redirects the frame");
    }
    else {
        return refuse(c, "%s", _PyJit_TplStrings[op->flags]);
    }
    if (to != c->w.next) {
        return refuse(c, "the template leaves at w%u, the log at w%u",
                      (unsigned)to, (unsigned)c->w.next);
    }
    if (c->w.nretired_span != 0) {
        return refuse(c, "%d retired span owners left at the word's end",
                      c->w.nretired_span);
    }
    if (c->w.npending) {
        return refuse(c, "%d owners left at the word's end", c->w.npending);
    }
    if (op->aux == _PyJIT_TPL_EXIT_RETURN && c->w.returned_virtual &&
        emit_virtual_return_finalizer_guard(c, to) < 0)
    {
        return -1;
    }
    return check_destinations(c);
}

static int
expand_block_op(compiler *c, const _PyJitTplOp *op, int *next, int *exited)
{
    const _PyJitTpl *t = c->w.tpl;
    switch (op->code) {
        case _PyJIT_TPL_OP:
            return _PyTraceExpand_Op(c, op);
        case _PyJIT_TPL_CONST:
            c->w.val[op->dst] = _PyTraceExpand_ArgRef(c, TPL_ARG(t, op, 0), op->rep);
            return 0;
        case _PyJIT_TPL_VIEW:
            return _PyTraceExpand_View(c, op);
        case _PyJIT_TPL_USE: {
            _PyJitRef r = read_home(c, op->aux);
            c->w.val[op->dst] = r;
            _PyTraceExpand_AddRoot(c, r, TPL_OPERAND(t, op->aux)->position);
            return 0;
        }
        case _PyJIT_TPL_TAKE: {
            _PyJitRef r = read_home(c, op->aux);
            if (failed(c)) {
                return -1;
            }
            if (c->w.opd_local[op->aux]) {
                /* A local keeps its binding: the word takes a count of its own */
                if (!uncounted(c, r)) {
                    _PyJitRef h = r;
                    r = emit_node(c, _PyJitB_own_Dup(h), _PyJIT_REP_WORD,
                                  _PyJIT_OWN_OWNED, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                    pending_add(c, r);
                }
            }
            else {
                /* A temporary gives its own */
                if (!uncounted(c, r) && _PyJitIR_Span(c->ir).ins[r].own != _PyJIT_OWN_OWNED) {
                    return refuse(c, "a take of a home the trace does not own");
                }
                pending_add(c, r);
                _PyTraceState_SetHome(c, (int)c->w.opd[op->aux], konst(c, _PyJIT_REP_WORD, 0));
                c->w.effect = 1;
            }
            c->w.val[op->dst] = r;
            return 0;
        }
        case _PyJIT_TPL_EVICT: {
            /* The owner of a local, which the word leaves vacant */
            _PyJitRef r = read_home(c, op->aux);
            if (failed(c)) {
                return -1;
            }
            r = _PyTraceExpand_PromoteHomeOwner(c, (int)c->w.opd[op->aux], r);
            if (r == _PyJIT_NO_REF) {
                return failed(c) ? -1
                                 : refuse(c, "a take of a home the trace does not own");
            }
            pending_add(c, r);
            _PyTraceState_SetHome(c, (int)c->w.opd[op->aux], konst(c, _PyJIT_REP_WORD, 0));
            c->w.val[op->dst] = r;
            c->w.effect = 1;
            return 0;
        }
        case _PyJIT_TPL_FB_LOAD:
            return _PyTraceExpand_FbLoad(c, op);
        case _PyJIT_TPL_RECIPE:
            return _PyTraceExpand_Recipe(c, op);
        case _PyJIT_TPL_HOME_WRITE: {
            _PyJitRef r = _PyTraceExpand_ArgRef(c, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
            if (failed(c)) {
                return -1;
            }
            /* An inline number holds no count: a borrow of it is its value,
             * which own.Dup of it returns as it is */
            JitInsSpan sp = _PyJitIR_Span(c->ir);
            if (sp.ins[r].rep != _PyJIT_REP_WORD ||
                (sp.ins[r].own == _PyJIT_OWN_BORROWED && !uncounted(c, r))) {
                return refuse(c, "a home written with a borrow");
            }
            pending_remove(c, r);
            _PyTraceState_SetHome(c, (int)c->w.opd[op->aux], r);
            c->w.effect = 1;
            return 0;
        }
        case _PyJIT_TPL_HOME_TAKE: {
            int slot = publish_slot(c, op->aux);
            if (slot < 0) {
                return 0;
            }
            _PyJitRef r = read_home(c, op->aux);
            if (failed(c)) {
                return -1;
            }
            if (!uncounted(c, r) && _PyJitIR_Span(c->ir).ins[r].own != _PyJIT_OWN_OWNED) {
                return refuse(c, "a take of a home the trace does not own");
            }
            pending_add(c, r);
            _PyTraceState_SetHome(c, slot, konst(c, _PyJIT_REP_WORD, 0));
            c->w.val[op->dst] = r;
            c->w.effect = 1;
            return 0;
        }
        case _PyJIT_TPL_HOME_CLEAR: {
            int slot = publish_slot(c, op->aux);
            if (slot >= 0) {
                _PyTraceState_SetHome(c, slot, konst(c, _PyJIT_REP_WORD, 0));
                c->w.effect = 1;
            }
            return 0;
        }
        case _PyJIT_TPL_HOME_OLD: {
            _PyJitRef r = read_home(c, op->aux);
            if (failed(c)) {
                return -1;
            }
            r = _PyTraceExpand_PromoteHomeOwner(c, (int)c->w.opd[op->aux], r);
            if (r == _PyJIT_NO_REF) {
                return failed(c) ? -1
                                 : refuse(c, "a write of a home the trace does not own");
            }
            pending_add(c, r);
            c->w.val[op->dst] = r;
            return 0;
        }
        case _PyJIT_TPL_POINT:
            c->w.published = 1;
            c->w.effect = 1;
            return _PyTraceExpand_CloseRetiredSpan(c);
        case _PyJIT_TPL_CLOSE: {
            const _PyJitTplArg *a = TPL_ARG(t, op, 0);
            if (a->kind == _PyJIT_TPLARG_VALUE &&
                c->w.val[a->index] == _PyJIT_NO_REF) {
                return 0;  // a local's home, which the publish did not take
            }
            _PyJitRef r = _PyTraceExpand_ArgRef(c, a, _PyJIT_REP_WORD);
            return failed(c) ? -1 : _PyTraceExpand_CloseOwner(c, r);
        }
        case _PyJIT_TPL_ARGS_SPEND:
            return _PyTraceExpand_SpendArgs(c, op);
        case _PyJIT_TPL_RETIRE:
            return refuse(c, "the logged path retires a failed call's sources");
        case _PyJIT_TPL_COUNT:
            c->w.val[op->dst] = konst(c, _PyJIT_REP_SIZE, (int64_t)c->w.opd[op->aux]);
            return 0;
        case _PyJIT_TPL_SLOT:
            c->w.val[op->dst] = konst(c, _PyJIT_REP_I64, (int64_t)c->w.opd[op->aux]);
            return 0;
        case _PyJIT_TPL_DISCARD:
            c->w.val[op->dst] = konst(c, _PyJIT_REP_I64,
                                      (int64_t)_PyFrame_DiscardSlotForCodeObject(c->act.code));
            return 0;
        case _PyJIT_TPL_TAKE_RANGE:
            return _PyTraceExpand_TakeRange(c, op);
        case _PyJIT_TPL_TAKE_SPAN:
            return _PyTraceExpand_TakeSpan(c, op);
        case _PyJIT_TPL_RETIRE_SPAN:
            return _PyTraceExpand_RetireSpan(c, op);
        case _PyJIT_TPL_PUBLISH_ITEMS:
            return _PyTraceExpand_PublishItems(c, op);
        case _PyJIT_TPL_MOVE_HOMES:
            return _PyTraceExpand_MoveHomes(c, op, 0);
        case _PyJIT_TPL_COPY_HOMES:
            return _PyTraceExpand_MoveHomes(c, op, 1);
        case _PyJIT_TPL_TAKE_HOMES:
            return _PyTraceExpand_TakeHomes(c, op);
        case _PyJIT_TPL_CLOSE_ITEMS:
            return _PyTraceExpand_CloseItems(c);
        case _PyJIT_TPL_UNSUPPORTED:
            return refuse(c, "%s", _PyJit_TplStrings[op->aux]);
        case _PyJIT_TPL_CHECK: {
            _PyJitRef cond = _PyTraceExpand_ArgRef(c, TPL_ARG(t, op, 0), _PyJIT_REP_BOOL);
            return failed(c) ? -1 : guard(c, cond, 1);
        }
        case _PyJIT_TPL_BRANCH:
            return expand_branch(c, op, next);
        case _PyJIT_TPL_CASES:
            return expand_cases(c, op, next);
        case _PyJIT_TPL_GOTO:
            return take_edge(c, op->aux, _PyJIT_NO_REF, next);
        case _PyJIT_TPL_EXIT:
            *exited = 1;
            return expand_exit_op(c, op);
        case _PyJIT_TPL_MISS:
            return refuse(c, "the logged path misses to the generic arm");
        default:
            return refuse(c, "template op %u", op->code);
    }
}

/* Expand the word's template from block on */
int
_PyTraceExpand_From(compiler *c, int block)
{
    const _PyJitTpl *t = c->w.tpl;
    _PyJitRef res_witness = c->w.residual_native_witness_plus1
        ? (_PyJitRef)(c->w.residual_native_witness_plus1 - 1u)
        : _PyJIT_NO_REF;
    c->w.residual_native_witness_plus1 = 0;
    c->w.ncase_refs = 0;
    for (int i = 0; i < t->nvalues; i++) {
        c->w.val[i] = _PyJIT_NO_REF;
    }
    if (block > 0 && !c->w.completing && res_witness != _PyJIT_NO_REF) {
        /* Residual entry into ^Native skipped ^Run's call.ClassifyGenericTarget;
         * bind the pre-guarded witness to the template's witness entry. */
        for (int i = 0; i < t->nwitnesses; i++) {
            const _PyJitTplWitness *w = TPL_WITNESS(t, i);
            if (TPL_OP(t, w->op)->op != _PyJIT_OP_call_Native) {
                continue;
            }
            if (w->by_case) {
                if (c->w.ncase_refs < (int)Py_ARRAY_LENGTH(c->w.case_ref_op)) {
                    c->w.case_ref_op[c->w.ncase_refs] = w->by.index;
                    c->w.case_ref_val[c->w.ncase_refs] = res_witness;
                    c->w.ncase_refs++;
                }
            }
            else if (w->by.kind == _PyJIT_TPLARG_VALUE &&
                     w->by.index < t->nvalues)
            {
                c->w.val[w->by.index] = res_witness;
            }
        }
    }
    c->w.nrecipes = c->w.nroots = c->w.npending = c->w.nwrote = c->w.nitems_old =
        c->w.nretired_span = 0;
    c->w.effect = c->w.published = c->w.ncases = c->w.python = c->w.returned =
        c->w.returned_virtual = c->w.return_delivered = 0;
    c->w.return_saved_old = _PyJIT_NO_REF;
    _PyTraceState_ClearPush(c);
    _PyTraceExpand_DecodeOperands(c);
    if (block == 0 && !c->w.completing &&
        c->w.entry->arm == ROP_HANDLER_CellStore_Set)
    {
        /* Guard exact PyCell_Type on `cell` (IR_A) before own.Take clears a
         * temporary `value` home (c->w.effect == 0), so obj.CellSwap's
         * exact-type requirement is already proved. */
        int cell_slot = (int)IR_A(c->act.words[c->w.entry->word]);
        _PyJitRef cell_v = _PyTraceState_ReadSlot(c, cell_slot, 0);
        if (failed(c) || _PyTraceExpand_GuardExactType(c, cell_v, &PyCell_Type) < 0) {
            return -1;
        }
    }
    if (c->w.completing && TPL_BLOCK(t, block)->nparams > 0) {
        /* A completion's first block takes the callee's result, which is
         * the word's pending owner until it moves */
        c->w.val[TPL_PARAM(t, TPL_BLOCK(t, block), 0)] = c->w.complete_value;
        pending_add(c, c->w.complete_value);
    }
    for (;;) {
        const _PyJitTplBlock *b = TPL_BLOCK(t, block);
        int next = -1;
        for (int i = 0; i < b->nops && next < 0; i++) {
            const _PyJitTplOp *op = TPL_OP(t, b->ops + i);
            _PyJitLoc_SetMacro(&c->loc, tpl_loc_index(c->w.tpl), (uint16_t)op->loc);
            sync_loc(c);
            c->w.cur_block = block;
            c->w.cur_op = i;
            int exited = 0;
            int status = expand_block_op(c, op, &next, &exited);
            if (exited) {
                return status;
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
