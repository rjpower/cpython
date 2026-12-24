/*
 * Concrete template evaluation (_PyTrace_EvalTemplate,
 * _PyTrace_EvalContinuation) over live _PyInterpreterFrame slots through
 * row evaluation adapters.
 *
 * Differential testing (Tools/cases_generator/rop_differential.py) uses this
 * path to compare traceable arms against the interpreter, and continuation
 * exits in exit.c call _PyTrace_EvalContinuation() to finish a word left
 * mid-template and resume at next, target, or raise. Abstract trace IR
 * emission and guard elision live in expand.c.
 */

#include "Python.h"
#include "pycore_ceval.h"         // template constants
#include "pycore_code.h"
#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_DrainPending()
#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject()
#include "pycore_ir.h"            // _PyIR_FbEntry()
#include "pycore_list.h"          // _PyList_MaintainTracking()
#include "pycore_object.h"
#include "pycore_rop_bind.h"      // _PyRop_SpendArgs()
#include "pycore_rop_metadata.h"  // ROP_HANDLER_*, _PyRop_Arms
#include "jit_trace.h"
#include "jit_ir.h"
#include "jit_simplify.h"  // _PyJitFold_Builtin(), _PyJitFold_CallRow()
#include "pycore_value.h"

#include <stdarg.h>

#if _Py_TRACE_RECORDING

#include "jit_template.h"

typedef struct {
    PyThreadState *tstate;
    _PyInterpreterFrame *frame;
    const _PyIRWord *words;
    uint32_t word;
    const _PyJitTpl *tpl;
    int64_t consts[_PyJIT_TPL_NCONSTS];
    uint64_t opd[_PyJIT_TPL_MAX_OPERANDS];
    uint8_t opd_local[_PyJIT_TPL_MAX_OPERANDS];
    /* The owner of the container that a span of owners holds (a row's
     * held case, _PyJitOpInfo.held), closed in eval_publish_items() once
     * independent element references are duplicated and before publishing. */
    uint64_t hold;
    uint64_t val[_PyJIT_TPL_MAX_VALUES];
    tpl_recipe recipes[MAX_RECIPES];
    uint64_t recipe_values[MAX_RECIPES][MAX_RECIPE_FIELDS];
    int nrecipes;
    uint64_t items_old[MAX_PENDING];    // the values TAKE_HOMES keeps for CLOSE_ITEMS
    int nitems_old;
    uint64_t span_buf[MAX_PENDING];     // stack staging for TAKE_SPAN
    int nspan_buf;
    char *why;
    size_t whysize;
} evaluator;

#define EVAL_RECIPE (UINT64_C(0xFEED) << 48)

static int
eval_refuse(evaluator *e, const char *format, ...)
{
    va_list va;
    va_start(va, format);
    PyOS_vsnprintf(e->why, e->whysize, format, va);
    va_end(va);
    return -1;
}

static uint64_t
eval_arg(evaluator *e, const _PyJitTplArg *a)
{
    switch (a->kind) {
        case _PyJIT_TPLARG_VALUE: return e->val[a->index];
        case _PyJIT_TPLARG_CONST: return (uint64_t)e->consts[a->index];
        case _PyJIT_TPLARG_IMM: return e->opd[a->index];
        case _PyJIT_TPLARG_TARGET: return (uint64_t)(uintptr_t)&e->words[e->opd[a->index]];
        case _PyJIT_TPLARG_THREAD: return (uint64_t)(uintptr_t)e->tstate;
        case _PyJIT_TPLARG_FRAME: return (uint64_t)(uintptr_t)e->frame;
        case _PyJIT_TPLARG_SITE: return (uint64_t)(uintptr_t)&e->words[e->word];
        case _PyJIT_TPLARG_NAME:
            return (uint64_t)(uintptr_t)_PyTrace_NameAt(_PyFrame_GetCode(e->frame),
                                                        e->opd[a->index]);
        case _PyJIT_TPLARG_HOME:
            return (uint64_t)(uintptr_t)&e->frame->slots[e->opd[a->index]];
        case _PyJIT_TPLARG_NEXT:
            return (uint64_t)(uintptr_t)&e->words[e->word + (e->tpl->size ? e->tpl->size
                : (uint32_t)_PyIR_WordLength(e->words[e->word]))];
        case _PyJIT_TPLARG_FB:
            for (int i = 0; i < e->tpl->noperands; i++) {
                if (TPL_OPERAND(e->tpl, i)->kind == _PyJIT_TPLOPD_FB) {
                    return (uint64_t)(uintptr_t)_PyIR_FbEntry(e->words, (uint32_t)e->opd[i]);
                }
            }
            return 0;
    }
    return 0;
}

static uint64_t
load_bytes(const char *p, int size, int is_signed)
{
    switch (size) {
        case 1: return is_signed ? (uint64_t)*(const int8_t *)p : *(const uint8_t *)p;
        case 2: return is_signed ? (uint64_t)*(const int16_t *)p : *(const uint16_t *)p;
        case 4: return is_signed ? (uint64_t)*(const int32_t *)p : *(const uint32_t *)p;
        default: return *(const uint64_t *)p;
    }
}

static void
store_bytes(char *p, int size, uint64_t v)
{
    switch (size) {
        case 1: *(uint8_t *)p = (uint8_t)v; break;
        case 2: *(uint16_t *)p = (uint16_t)v; break;
        case 4: *(uint32_t *)p = (uint32_t)v; break;
        default: *(uint64_t *)p = v;
    }
}

/* A field op: obj, its index (or -1 for the member itself) and, for a
 * store, the value; a store of an owning word yields the old owner */
static uint64_t
eval_field(int op, int field, uint64_t obj, int64_t index, uint64_t value)
{
    const _PyJitFieldInfo *f = &_PyJit_Fields[field];
    char *base = (char *)(uintptr_t)obj + f->offset;
    if (f->shape == _PyJIT_SHAPE_POINTED) {
        base = *(char **)base;
    }
    if (index < 0 && f->shape != _PyJIT_SHAPE_SCALAR) {
        return (uint64_t)(uintptr_t)base;
    }
    char *at = index < 0 ? base : base + index * f->size;
    if (_PyJitOp_IsLoad(op)) {
        return load_bytes(at, f->size, f->is_signed);
    }
#ifdef _Py_NO_GC_HEAD
    if (field == _PyJIT_FIELD_List_items && index >= 0) {
        _PyList_MaintainTracking((PyListObject *)(uintptr_t)obj,
                                 PyValue_Borrow((PyValue){value}));
    }
#endif
    uint64_t old = f->owned ? load_bytes(at, 8, 0) : 0;
    if (f->owned && f->rep == _PyJIT_REP_PTR) {
        /* An owner word into an Own<Ptr<...>> field: its object */
        value = _PyTrace_OwnedObjectOfWord(value);
    }
    store_bytes(at, f->size, value);
    return old;
}

/* The operands of a template op as values, with a field op's index */
static int
eval_args(evaluator *e, const _PyJitTplOp *op, uint64_t *args, int64_t *index)
{
    int n = 0;
    *index = -1;
    for (int i = 0; i < op->nargs; i++) {
        const _PyJitTplArg *a = TPL_ARG(e->tpl, op, i);
        if (_PyJitOp_IsFieldOp(op->op) && i == 1) {
            if (a->kind != _PyJIT_TPLARG_NOINDEX) {
                *index = (int64_t)eval_arg(e, a);
            }
            continue;
        }
        args[n++] = eval_arg(e, a);
    }
    return n;
}

/* A row's case `index` with payload *out, as the template names it: a
 * span that holds its container (the row's held case) is the span's case
 * with the container's items, the hold kept until eval_publish_items()
 * duplicates the items and closes it before publishing destinations. */
static void
eval_held(evaluator *e, int op, int64_t *index, uint64_t *out)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->held == 0 || *index != info->held) {
        return;
    }
    PyObject *hold = (PyObject *)(uintptr_t)_PyTrace_ObjectOfWord(*out);
    assert(PyTuple_Check(hold) && e->hold == 0);
    e->hold = *out;
    *index = info->held_of;
    *out = (uint64_t)(uintptr_t)((PyTupleObject *)hold)->ob_item;
}

/* Op op on args, or -1 with no copy to call: *index the case taken */
/* Close an owner where the arm drains: its finalizers run before the word
 * goes on */
static void
eval_close(evaluator *e, uint64_t word)
{
    if (_PyTrace_RefClose(word)) {
        _PyFinalizerQueue_DrainPending(e->tstate);
    }
}

/* Whether the evaluation mode runs row op: a builtin it computes, or a row
   with an evaluation adapter that _PyJitFold_CallRow() calls */
int
_PyTraceEval_CanRunRow(const _PyJitTplOp *op)
{
    int64_t out;
    if (_PyJitOp_IsFieldOp(op->op) || op->op == _PyJIT_OP_frame_SlotAddr) {
        return 1;
    }
    switch (op->op) {
        case _PyJIT_OP_obj_AddressAt:
        case _PyJIT_OP_own_Dup:
        case _PyJIT_OP_own_Close:
            return 1;
    }
    if (op->nargs == 2 && _PyJitFold_Builtin(op->op, 0, 0, &out)) {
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

static int
eval_row(evaluator *e, const _PyJitTplOp *op, const uint64_t *args, int n, int64_t field_index,
         int64_t *index, uint64_t *out)
{
    *index = 0;
    if (_PyJitOp_IsFieldOp(op->op)) {
        *out = eval_field(op->op, op->aux, args[0], field_index, n > 1 ? args[1] : 0);
        return 0;
    }
    if (op->op == _PyJIT_OP_frame_SlotAddr) {
        *out = eval_field(_PyJIT_OP_frame_LoadSlot, _PyJIT_FIELD_Frame_slots,
                          args[0], -1, 0);
        return 0;
    }
    switch (op->op) {
        case _PyJIT_OP_obj_AddressAt:
            *out = args[0] + args[1];
            return 0;
        case _PyJIT_OP_mem_Load8:
            *out = (uint64_t)*(const uint8_t *)(uintptr_t)args[0];
            return 0;
        case _PyJIT_OP_mem_Load16:
            *out = (uint64_t)*(const uint16_t *)(uintptr_t)args[0];
            return 0;
        case _PyJIT_OP_mem_Load32:
            *out = (uint64_t)*(const uint32_t *)(uintptr_t)args[0];
            return 0;
        case _PyJIT_OP_mem_Load64:
            *out = *(const uint64_t *)(uintptr_t)args[0];
            return 0;
        case _PyJIT_OP_mem_Store8:
            *(uint8_t *)(uintptr_t)args[0] = (uint8_t)args[1];
            return 0;
        case _PyJIT_OP_mem_Store16:
            *(uint16_t *)(uintptr_t)args[0] = (uint16_t)args[1];
            return 0;
        case _PyJIT_OP_mem_Store32:
            *(uint32_t *)(uintptr_t)args[0] = (uint32_t)args[1];
            return 0;
        case _PyJIT_OP_mem_Store64:
            *(uint64_t *)(uintptr_t)args[0] = args[1];
            return 0;
        case _PyJIT_OP_own_Dup:
            _PyTrace_RefDup(args[0]);
            *out = args[0];
            return 0;
        case _PyJIT_OP_own_Close:
            eval_close(e, args[0]);
            return 0;
        case _PyJIT_OP_core_CStackOk:
            *out = !_Py_ReachedRecursionLimit(e->tstate);
            return 0;
        case _PyJIT_OP_core_ColdCallIfFalse:
            if (args[0]) {
                *out = 1;
            }
            else {
                int (*fn)(void *) = (int (*)(void *))(uintptr_t)args[2];
                *out = (fn((void *)(uintptr_t)args[1]) == 0);
            }
            return 0;
    }
    int64_t v;
    if (n == 2 && _PyJitFold_Builtin(op->op, (int64_t)args[0], (int64_t)args[1], &v)) {
        *out = (uint64_t)v;
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    if (info->structs || info->out_size) {
        return eval_refuse(e, "%s needs an out slot", info->name);
    }
    _PyTraceRet ret;
    if (_PyJitFold_CallRow(op->op, args, &ret) < 0) {
        return eval_refuse(e, "%s has no out-of-line copy", info->name);
    }
    *index = ret.index;
    *out = ret.payload;
    return 0;
}

static int
eval_edge(evaluator *e, int edge, uint64_t payload, int *block)
{
    const _PyJitTplEdge *ed = TPL_EDGE(e->tpl, edge);
    if (ed->block == _PyJIT_TPL_NO_BLOCK) {
        *block = -2;            // a miss
        return 0;
    }
    const _PyJitTplBlock *b = TPL_BLOCK(e->tpl, ed->block);
    int npayload = b->nparams - ed->nargs;
    uint64_t bound[_PyJIT_TPL_MAX_VALUES];
    for (int i = 0; i < ed->nargs; i++) {
        bound[i] = eval_arg(e, TPL_EDGE_ARG(e->tpl, ed, i));
    }
    if (npayload >= 1) {
        /* A second payload word is captured (cont_edge) */
        e->val[TPL_PARAM(e->tpl, b, 0)] = payload;
    }
    for (int i = 0; i < ed->nargs; i++) {
        e->val[TPL_PARAM(e->tpl, b, npayload + i)] = bound[i];
    }
    *block = ed->block;
    return 0;
}

static PyValue *
eval_home(evaluator *e, int operand)
{
    return &e->frame->slots[e->opd[operand]];
}

/* Home j of span operand i, as tpl_span_slot() finds it */
static PyValue *
eval_span_home(evaluator *e, int i, int j)
{
    return &e->frame->slots[tpl_span_slot(e->tpl, e->opd, &e->words[e->word], i, j)];
}

static int
eval_take_range(evaluator *e, const _PyJitTplOp *op)
{
    const _PyJitTplArg *a = TPL_ARG(e->tpl, op, 0);
    uint64_t o = eval_arg(e, a);
    int64_t d = (int64_t)eval_arg(e, TPL_ARG(e->tpl, op, 1));
    int64_t first = (int64_t)eval_arg(e, TPL_ARG(e->tpl, op, 2));
    int64_t n = (int64_t)eval_arg(e, TPL_ARG(e->tpl, op, 3));
    int nlocals = _PyCode_IRFixed(_PyFrame_GetCode(e->frame));
    for (int64_t i = 0; i < n; i++) {
        PyValue *home = eval_span_home(e, op->flags, (int)(first + i));
        uint64_t w;
        if (home - e->frame->slots < nlocals) {
            w = _PyTrace_HomeWord(home);
            _PyTrace_RefDup(w);
        }
        else {
            w = _PyTrace_TakeHomeWord(e->frame, home);
        }
        (void)eval_field(_PyJitOp_FieldInitOp(op->aux), op->aux, o, d + i, w);
    }
    return 0;
}

static int
eval_publish_items(evaluator *e, const _PyJitTplOp *op)
{
    const PyValue *items = (const PyValue *)(uintptr_t)eval_arg(e, TPL_ARG(e->tpl, op, 0));
    uint64_t own_src = (op->nargs > 1)
        ? eval_arg(e, TPL_ARG(e->tpl, op, 1))
        : 0;
    int n = (int)e->opd[op->aux];
    if (n > MAX_PENDING) {
        if (e->hold != 0) {
            eval_close(e, e->hold);
            e->hold = 0;
        }
        if (own_src != 0) {
            eval_close(e, own_src);
        }
        return eval_refuse(e, "a span of more than %d homes", MAX_PENDING);
    }
    uint64_t dups[MAX_PENDING];
    for (int i = 0; i < n; i++) {
        uint64_t w = _PyTrace_HomeWord(&items[i]);
        _PyTrace_RefDup(w);
        dups[i] = w;
    }
    if (e->hold != 0) {
        /* Every item has a count of its own: release the held container before
         * closing any temporary source or overwriting destinations. */
        eval_close(e, e->hold);
        e->hold = 0;
    }
    if (own_src != 0) {
        eval_close(e, own_src);
    }
    /* Publish each destination and close its displaced owner sequentially so
     * finalizers observe earlier targets updated and later targets unchanged. */
    for (int i = 0; i < n; i++) {
        PyValue *home = eval_span_home(e, op->aux, i);
        uint64_t old = _PyTrace_HomeWord(home);
        _PyTrace_WriteHomeWord(e->frame, home, dups[i]);
        eval_close(e, old);
    }
    return 0;
}

/* frame.Publish {d[] = s[]} and {d[] = own.Dup s[]} (expand_move_homes) */
static void
eval_move_homes(evaluator *e, const _PyJitTplOp *op, int copy)
{
    int n = (int)e->opd[op->aux];
    for (int i = 0; i < n; i++) {
        PyValue *from = eval_span_home(e, op->flags, i);
        PyValue *to = eval_span_home(e, op->aux, i);
        uint64_t w;
        if (copy) {
            w = _PyTrace_HomeWord(from);
            _PyTrace_RefDup(w);
        }
        else {
            w = _PyTrace_TakeHomeWord(e->frame, from);
        }
        _PyTrace_WriteHomeWord(e->frame, to, w);
    }
}

/* The owners of a span's homes, taken in order for CLOSE_ITEMS
 * (expand_take_homes) */
static int
eval_take_homes(evaluator *e, const _PyJitTplOp *op)
{
    int n = (int)e->opd[op->aux];
    if (n > MAX_PENDING) {
        return eval_refuse(e, "a span of more than %d homes", MAX_PENDING);
    }
    for (int i = 0; i < n; i++) {
        e->items_old[e->nitems_old++] =
            _PyTrace_TakeHomeWord(e->frame, eval_span_home(e, op->aux, i));
    }
    return 0;
}

/* Take a span of source homes into evaluator->span_buf: locals are duped,
 * temporaries are moved out of their homes. */
static int
eval_take_span(evaluator *e, const _PyJitTplOp *op, uint64_t *out)
{
    int n = (int)e->opd[op->aux];
    if (n == 0) {
        *out = 0;
        return 0;
    }
    if (e->nspan_buf + n > MAX_PENDING) {
        return eval_refuse(e, "a span of more than %d homes", MAX_PENDING);
    }
    int base = e->nspan_buf;
    int nlocals = _PyCode_IRFixed(_PyFrame_GetCode(e->frame));
    for (int i = 0; i < n; i++) {
        PyValue *home = eval_span_home(e, op->aux, i);
        uint64_t w;
        if (home - e->frame->slots < nlocals) {
            w = _PyTrace_HomeWord(home);
            _PyTrace_RefDup(w);
        }
        else {
            w = _PyTrace_TakeHomeWord(e->frame, home);
        }
        e->span_buf[base + i] = w;
    }
    e->nspan_buf += n;
    *out = (uint64_t)(uintptr_t)&e->span_buf[base];
    return 0;
}

/* Retire temporary homes of a span operand without draining finalizers
 * (own.RetireSources: op->flags == 0; own.RetireFailedCall: op->flags != 0,
 * preserving active exception). */
static int
eval_retire_span(evaluator *e, const _PyJitTplOp *op)
{
    int n = (int)e->opd[op->aux];
    if (n > MAX_PENDING) {
        return eval_refuse(e, "a span of more than %d homes", MAX_PENDING);
    }
    int nlocals = _PyCode_IRFixed(_PyFrame_GetCode(e->frame));
    uint64_t to_close[MAX_PENDING];
    int nc = 0;
    for (int j = 0; j < n; j++) {
        int sl = tpl_span_slot(e->tpl, e->opd, &e->words[e->word], op->aux, j);
        if (sl >= nlocals) {
            to_close[nc++] = _PyTrace_TakeHomeWord(e->frame, &e->frame->slots[sl]);
        }
    }
    PyObject *saved_exc = op->flags ? PyErr_GetRaisedException() : NULL;
    for (int j = 0; j < nc; j++) {
        (void)_PyTrace_RefClose(to_close[j]);
    }
    if (saved_exc != NULL) {
        PyErr_SetRaisedException(saved_exc);
    }
    else if (!op->flags) {
        _PyFinalizerQueue_DrainPending(e->tstate);
    }
    return 0;
}

/* Decode the operands of the word at index word of frame for template t */
static void
eval_init(evaluator *e, PyThreadState *tstate, _PyInterpreterFrame *frame, uint32_t word,
          const _PyJitTpl *t, char *why, size_t size)
{
    memset(e, 0, offsetof(evaluator, val));
    e->nrecipes = 0;
    e->nitems_old = 0;
    e->nspan_buf = 0;
    e->tstate = tstate;
    e->frame = frame;
    e->words = frame->ir_words;
    e->word = word;
    e->why = why;
    e->whysize = size;
    why[0] = '\0';
    e->tpl = t;
    tpl_init_consts(e->consts);
    /* Decode as the compiler does */
    const _PyIRWord *w = &e->words[word];
    for (int i = 0; i < t->noperands; i++) {
        const _PyJitTplOperand *o = TPL_OPERAND(t, i);
        uint64_t v = field_bits(w, o->offset, o->bits);
        if (o->kind == _PyJIT_TPLOPD_HOME) {
            e->opd[i] = v + o->part;
            e->opd_local[i] = o->local == 1 || (o->local == 0 && ((w[0] >> o->flag) & 1));
        }
        else if (o->kind == _PyJIT_TPLOPD_TARGET) {
            int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, (int64_t)(v << (64 - o->bits)),
                                                  64 - o->bits);
            e->opd[i] = (uint64_t)((int64_t)word + 1 + d);
        }
        else if (o->kind == _PyJIT_TPLOPD_CALL_HOME) {
            e->opd[i] = (uint64_t)_PyIR_CallOperand(w, _PyIR_CallHasSelf(w[0]) + (int)o->offset - 1);
            e->opd_local[i] = 0;
        }
        else {
            e->opd[i] = v;
        }
    }
}

/* Run the template from op first of block: 0, the word went on to *next;
   1, a miss or a failed check; 2, a raise at the error entry *entry whose
   origin is the word *next; 3, a redirect: the frame goes on at its
   return_pc, which may lie outside its words (the switch word); -1, a
   refusal */
static int
eval_run(evaluator *e, int block, int first, uint32_t *next, uint32_t *entry)
{
    const _PyJitTpl *t = e->tpl;
    _PyInterpreterFrame *frame = e->frame;
    uint32_t word = e->word;
    for (;;) {
        const _PyJitTplBlock *b = TPL_BLOCK(t, block);
        int to = -1;
        for (int i = first; i < b->nops && to == -1; i++) {
            const _PyJitTplOp *op = TPL_OP(t, b->ops + i);
            uint64_t args[_PyJIT_MAX_ARGS + 1] = {0}, out = 0;
            int64_t index, field_index;
            switch (op->code) {
                case _PyJIT_TPL_OP: {
                    int n = eval_args(e, op, args, &field_index);
                    if (eval_row(e, op, args, n, field_index, &index, &out) < 0) {
                        return -1;
                    }
                    eval_held(e, op->op, &index, &out);
                    if (index != 0) {
                        /* A case the body does not name (expand_op) */
                        _PyTrace_DropPayload(index, out, _PyJit_Ops[op->op].owned);
                        return eval_refuse(e, "%s took case %lld, which traces leave by",
                                           _PyJit_Ops[op->op].name, (long long)index);
                    }
                    break;
                }
                case _PyJIT_TPL_COUNT:
                case _PyJIT_TPL_SLOT:
                    out = e->opd[op->aux];
                    break;
                case _PyJIT_TPL_DISCARD:
                    out = (uint64_t)_PyFrame_DiscardSlot(e->frame);
                    break;
                case _PyJIT_TPL_TAKE_RANGE:
                    eval_take_range(e, op);
                    break;
                case _PyJIT_TPL_TAKE_SPAN:
                    if (eval_take_span(e, op, &out) < 0) {
                        return -1;
                    }
                    break;
                case _PyJIT_TPL_PUBLISH_ITEMS:
                    if (eval_publish_items(e, op) < 0) {
                        return -1;
                    }
                    break;
                case _PyJIT_TPL_MOVE_HOMES:
                    eval_move_homes(e, op, 0);
                    break;
                case _PyJIT_TPL_COPY_HOMES:
                    eval_move_homes(e, op, 1);
                    break;
                case _PyJIT_TPL_TAKE_HOMES:
                    if (eval_take_homes(e, op) < 0) {
                        return -1;
                    }
                    break;
                case _PyJIT_TPL_CLOSE_ITEMS:
                    for (int k = 0; k < e->nitems_old; k++) {
                        eval_close(e, e->items_old[k]);
                    }
                    e->nitems_old = 0;
                    break;
                case _PyJIT_TPL_CONST:
                    out = eval_arg(e, TPL_ARG(t, op, 0));
                    break;
                case _PyJIT_TPL_VIEW: {
                    const _PyJitTplArg *a = TPL_ARG(t, op, 0);
                    out = eval_arg(e, a);
                    if (op->rep == _PyJIT_REP_PTR && a->kind == _PyJIT_TPLARG_VALUE &&
                        _PyJIT_TPLV_REP(TPL_VALUE(t, a->index)) == _PyJIT_REP_WORD) {
                        /* A layout's view of an object's word is its pointer */
                        out = _PyTrace_ObjectOfWord(out);
                    }
                    break;
                }
                case _PyJIT_TPL_USE:
                    out = _PyTrace_HomeWord(eval_home(e, op->aux));
                    break;
                case _PyJIT_TPL_TAKE:
                    if (e->opd_local[op->aux]) {
                        out = _PyTrace_HomeWord(eval_home(e, op->aux));
                        _PyTrace_RefDup(out);
                    }
                    else {
                        out = _PyTrace_TakeHomeWord(frame, eval_home(e, op->aux));
                    }
                    break;
                case _PyJIT_TPL_EVICT:
                    out = _PyTrace_TakeHomeWord(frame, eval_home(e, op->aux));
                    break;
                case _PyJIT_TPL_FB_LOAD: {
                    const _PyJitTplArg *a = TPL_ARG(t, op, 0);
                    uint64_t base = eval_arg(e, a);
                    if ((base & (UINT64_C(0xFFFF) << 48)) == EVAL_RECIPE) {
                        int r = (int)(base & 0xFF);
                        for (int k = 0; k < e->recipes[r].n; k++) {
                            if (e->recipes[r].field[k] == op->aux) {
                                out = e->recipe_values[r][k];
                            }
                        }
                        if (op->flags & _PyJIT_TPL_FB_GUARDED) {
                            out = load_bytes((const char *)(uintptr_t)out, 8, 0);
                        }
                        break;
                    }
                    const _PyJitFieldInfo *f = &_PyJit_Fields[op->aux];
                    const char *at = (const char *)(uintptr_t)base + f->offset;
                    out = (op->flags & _PyJIT_TPL_FB_GUARDED) ? load_bytes(at, 8, 0)
                          : f->shape == _PyJIT_SHAPE_INLINE ? (uint64_t)(uintptr_t)at
                          : load_bytes(at, f->size, f->is_signed);
                    break;
                }
                case _PyJIT_TPL_RECIPE: {
                    if (e->nrecipes == MAX_RECIPES) {
                        return eval_refuse(e, "too many recipes");
                    }
                    tpl_recipe *rec = &e->recipes[e->nrecipes];
                    rec->n = 0;
                    for (int k = 0; k + 1 < op->nargs && rec->n < MAX_RECIPE_FIELDS; k += 2) {
                        rec->field[rec->n] = (uint16_t)eval_arg(e, TPL_ARG(t, op, k));
                        e->recipe_values[e->nrecipes][rec->n++] =
                            eval_arg(e, TPL_ARG(t, op, k + 1));
                    }
                    out = EVAL_RECIPE | (uint64_t)e->nrecipes++;
                    break;
                }
                case _PyJIT_TPL_HOME_WRITE:
                    _PyTrace_WriteHomeWord(frame, eval_home(e, op->aux),
                                           eval_arg(e, TPL_ARG(t, op, 0)));
                    break;
                case _PyJIT_TPL_HOME_TAKE:
                    if (!e->opd_local[op->aux]) {
                        out = _PyTrace_TakeHomeWord(frame, eval_home(e, op->aux));
                    }
                    break;
                case _PyJIT_TPL_HOME_CLEAR:
                    if (!e->opd_local[op->aux]) {
                        _PyFrame_WriteHome(frame, eval_home(e, op->aux), PyValue_NULL);
                    }
                    break;
                case _PyJIT_TPL_HOME_OLD:
                    out = _PyTrace_HomeWord(eval_home(e, op->aux));
                    break;
                case _PyJIT_TPL_POINT:
                    break;
                case _PyJIT_TPL_CLOSE:
                    eval_close(e, eval_arg(e, TPL_ARG(t, op, 0)));
                    break;
                case _PyJIT_TPL_ARGS_SPEND:
                    _PyRop_SpendArgs(frame, &e->words[word],
                                     op->aux == _PyJIT_TPL_NO_VALUE ? NULL
                                                                      : eval_home(e, op->aux));
                    break;
                case _PyJIT_TPL_RETIRE: {
                    uint32_t slots[_PyJIT_MAX_ARGS];
                    uint8_t local[_PyJIT_MAX_ARGS];
                    for (int j = 0; j < op->nargs; j++) {
                        int i = TPL_ARG(t, op, j)->index;
                        slots[j] = (uint32_t)e->opd[i];
                        local[j] = e->opd_local[i];
                    }
                    _PyTrace_RetireFailed(frame, slots, local, op->nargs);
                    break;
                }
                case _PyJIT_TPL_RETIRE_SPAN:
                    if (eval_retire_span(e, op) < 0) {
                        return -1;
                    }
                    break;
                case _PyJIT_TPL_UNSUPPORTED:
                    return eval_refuse(e, "%s", _PyJit_TplStrings[op->aux]);
                case _PyJIT_TPL_CHECK:
                    if (eval_arg(e, TPL_ARG(t, op, 0)) == 0) {
                        return 1;
                    }
                    break;
                case _PyJIT_TPL_BRANCH:
                    eval_edge(e, op->aux + (eval_arg(e, TPL_ARG(t, op, 0)) ? 0 : 1), 0, &to);
                    break;
                case _PyJIT_TPL_CASES: {
                    int n = eval_args(e, op, args, &field_index);
                    if (eval_row(e, op, args, n, field_index, &index, &out) < 0) {
                        return -1;
                    }
                    eval_held(e, op->op, &index, &out);
                    if (index < 0 || index >= op->flags) {
                        return eval_refuse(e, "%s took case %lld", _PyJit_Ops[op->op].name,
                                           (long long)index);
                    }
                    eval_edge(e, op->aux + (int)index, out, &to);
                    break;
                }
                case _PyJIT_TPL_GOTO:
                    eval_edge(e, op->aux, 0, &to);
                    break;
                case _PyJIT_TPL_EXIT:
                    switch (op->aux) {
                        case 0:
                            *next = word + (t->size ? t->size
                                                    : (uint32_t)_PyIR_WordLength(e->words[word]));
                            return 0;
                        case 1:
                            *next = (uint32_t)e->opd[TPL_ARG(t, op, 0)->index];
                            return 0;
                        case _PyJIT_TPL_EXIT_RAISE:
                            *entry = (uint32_t)eval_arg(e, TPL_ARG(t, op, 0));
                            *next = eval_arg(e, TPL_ARG(t, op, 1))
                                    ? (uint32_t)(frame->instr_ptr - e->words) : word;
                            return 2;
                        case _PyJIT_TPL_EXIT_REDIRECT:
                            return 3;
                        case _PyJIT_TPL_EXIT_RETURN: {
                            const _PyInstr *head = (const _PyInstr *)(uintptr_t)
                                eval_arg(e, TPL_ARG(t, op, 1));
                            if (head == IR_COMPLETE_HEAD) {
                                return 4;
                            }
                            *next = (uint32_t)(head - frame->ir_words);
                            return 0;
                        }
                    }
                    return eval_refuse(e, "%s", _PyJit_TplStrings[op->flags]);
                case _PyJIT_TPL_MISS:
                    return 1;
                default:
                    return eval_refuse(e, "template op %u", op->code);
            }
            if (op->dst != _PyJIT_TPL_NO_VALUE) {
                e->val[op->dst] = out;
            }
        }
        if (to == -2) {
            return 1;
        }
        if (to < 0) {
            return eval_refuse(e, "block %d has no terminator", block);
        }
        block = to;
        first = 0;
    }
}

/* Refuse unsupported span widths before executing any template op so
 * _PyTrace_EvalTemplate() never strands e->hold or a taken source home. */
static int
eval_check_span_limits(evaluator *e)
{
    const _PyJitTpl *t = e->tpl;
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyJitTplBlock *b = TPL_BLOCK(t, bi);
        for (int oi = 0; oi < b->nops; oi++) {
            const _PyJitTplOp *op = TPL_OP(t, b->ops + oi);
            if ((op->code == _PyJIT_TPL_PUBLISH_ITEMS ||
                 op->code == _PyJIT_TPL_TAKE_HOMES ||
                 op->code == _PyJIT_TPL_TAKE_SPAN ||
                 op->code == _PyJIT_TPL_RETIRE_SPAN) &&
                e->opd[op->aux] > MAX_PENDING)
            {
                return eval_refuse(e, "a span of more than %d homes", MAX_PENDING);
            }
        }
    }
    return 0;
}

int
_PyTrace_EvalTemplate(PyThreadState *tstate, _PyInterpreterFrame *frame, uint32_t word,
                      uint32_t *next, char *why, size_t size)
{
    const _PyJitTpl *t = template_of(IR_HANDLER(frame->ir_words[word]));
    if (t == NULL || !t->traceable || t->backedge) {
        PyOS_snprintf(why, size, "the arm has no template to evaluate");
        return -1;
    }
    evaluator ev;
    eval_init(&ev, tstate, frame, word, t, why, size);
    if (eval_check_span_limits(&ev) < 0) {
        return -1;
    }
    uint32_t entry = 0;
    int r = eval_run(&ev, 0, 0, next, &entry);
    if (r == 2) {
        return eval_refuse(&ev, "the template raised at checkpoint %u", (unsigned)entry);
    }
    if (r == 3) {
        return eval_refuse(&ev, "the template redirected the frame");
    }
    return r;
}

static_assert(_PyJIT_TPL_MAX_VALUES <= _PyTRACE_MAX_CONT_VALUES,
              "a continuation exit holds every value of a template");

static inline const _PyJitTpl *
cont_template_of(int handler)
{
    int idx = handler - ROP_FIRST_HANDLER;
    if (idx < 0 || idx >= _PyJIT_TPL_NTEMPLATES) {
        return NULL;
    }
    return &_PyJit_Templates[idx];
}

int
_PyTrace_EvalContinuation(PyThreadState *tstate, _PyInterpreterFrame *frame, uint32_t word,
                          int handler, int block, int op, int start, uint64_t index,
                          uint64_t payload, uint64_t payload2, const uint16_t *indices,
                          const uint64_t *values, uint32_t nvalues, uint32_t *next,
                          uint32_t *entry, char *why, size_t size)
{
    const _PyJitTpl *t = cont_template_of(handler);
    if (t == NULL) {
        PyOS_snprintf(why, size, "handler %d has no template", handler);
        return -1;
    }
    evaluator ev;
    evaluator *e = &ev;
    eval_init(e, tstate, frame, word, t, why, size);
    for (uint32_t i = 0; i < nvalues; i++) {
        e->val[indices[i]] = values[i];
    }
    if (start == _PyTRACE_CONT_AT) {
        return eval_run(e, block, op, next, entry);
    }
    const _PyJitTplOp *o = TPL_OP(t, TPL_BLOCK(t, block)->ops + op);
    int64_t taken = (int64_t)index;
    eval_held(e, o->op, &taken, &payload);
    index = (uint64_t)taken;
    if ((int64_t)index < 0 || (int64_t)index >= o->flags) {
        return eval_refuse(e, "%s took case %lld", _PyJit_Ops[o->op].name, (long long)index);
    }
    int to = -1;
    eval_edge(e, o->aux + (int)index, payload, &to);
    if (to < 0) {
        return 1;
    }
    /* The edge's second payload word is the word the call left at its out
     * slot; after a CASE start, it is a captured value */
    const _PyJitTplEdge *taken_edge = TPL_EDGE(t, o->aux + (int)index);
    const _PyJitTplBlock *target = TPL_BLOCK(t, taken_edge->block);
    if (start == _PyTRACE_CONT_RETURNED && target->nparams - taken_edge->nargs == 2) {
        e->val[TPL_PARAM(t, target, 1)] = payload2;
    }
    return eval_run(e, to, 0, next, entry);
}

#endif
