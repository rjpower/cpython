/* Span and call-operand expansion for the log compiler's template walker
 * (Python/trace_expand.c, Python/trace_build.h; pyjit/design/jit.md §6.3).
 *
 * A span operand's count is a constant of the word, so the compiler expands
 * a span's ops once per element, with the homes the word names. */

#include "Python.h"
#include "pycore_trace.h"        // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING && defined(_PY_JIT_SUPPORTED)

#include "trace_build.h"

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
    _PyTraceRef r = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, k), _PyTRACE_REP_SIZE);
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
void
_PyTraceExpand_BinderTookOperands(compiler *c)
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

/* own.TakeRange %o, L.f[%d], s[%first], %n: the owners of n elements of
 * span s, each into an element of the new object's array */
int
_PyTraceExpand_TakeRange(compiler *c, const _PyTraceTplOp *op)
{
    _PyTraceRef o = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, 0), _PyTRACE_REP_PTR);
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
int
_PyTraceExpand_PublishItems(compiler *c, const _PyTraceTplOp *op)
{
    _PyTraceRef items = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, 0), _PyTRACE_REP_PTR);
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
int
_PyTraceExpand_MoveHomes(compiler *c, const _PyTraceTplOp *op, int copy)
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
int
_PyTraceExpand_TakeHomes(compiler *c, const _PyTraceTplOp *op)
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

/* The old values that the word's PUBLISH_ITEMS or TAKE_HOMES read, closed in order */
int
_PyTraceExpand_CloseItems(compiler *c)
{
    for (int i = 0; i < c->w.nitems_old; i++) {
        if (_PyTraceExpand_CloseOwner(c, c->w.items_old[i]) < 0) {
            return -1;
        }
    }
    c->w.nitems_old = 0;
    return 0;
}

/* The call's operand temporaries, all but the home of operand op->aux,
 * are taken, then closed last first (_PyRop_SpendArgs) */
int
_PyTraceExpand_SpendArgs(compiler *c, const _PyTraceTplOp *op)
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
        if (_PyTraceExpand_CloseOwner(c, owners[--taken]) < 0) {
            return -1;
        }
    }
    return 0;
}

#endif
