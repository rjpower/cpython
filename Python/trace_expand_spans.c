/* Span and call-operand expansion for the log compiler's template walker
 * (Python/trace_expand.c, Python/trace_build.h; pyjit/design/jit.md §6.3).
 *
 * A span operand's count is a constant of the word, so the compiler expands
 * a span's ops once per element, with the homes the word names. */

#include "Python.h"
#include "pycore_dict.h"         // PyDictValues, _Py_SHAPE_NONE
#include "pycore_feedback.h"     // FB_POLY, FB_POLY_SIZE, _PyFbAttr, _PyFbPoly, _PyFb_PolyOf()
#include "pycore_interpframe.h"  // _PyFrame_NumSlotsForCodeObject()
#include "pycore_trace.h"        // _Py_TRACE_RECORDING
#include "pycore_typeobject.h"   // _PyType_LookupByVersion()

#if _Py_TRACE_RECORDING

#include "trace_build.h"

/* The slot of element j of span operand i (_PyRopSpan_Slot) */
static inline int
span_slot(compiler *c, int i, int j)
{
    return tpl_span_slot(c->w.tpl, c->w.opd, &c->act.words[c->w.entry->word], i, j);
}

/* A constant operand of a span op */
static int
span_const(compiler *c, const _PyTraceTplOp *op, int k, int64_t *v)
{
    _PyJitRef r = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, k), _PyJIT_REP_SIZE);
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
static _PyJitRef
take_slot(compiler *c, int slot)
{
    _PyJitRef r = _PyTraceState_ReadSlot(c, slot, 0);
    if (failed(c)) {
        return _PyJIT_NO_REF;
    }
    if (slot < _PyCode_IRFixed(c->act.code)) {
        if (!uncounted(c, r)) {
            _PyJitRef h = r;
            r = emit_node(c, _PyJitB_own_Dup(h), _PyJIT_REP_WORD, _PyJIT_OWN_OWNED,
                          _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        }
    }
    else {
        if (!uncounted(c, r) && c->ir->ins[r].own != _PyJIT_OWN_OWNED) {
            (void)refuse(c, "a take of a home the trace does not own");
            return _PyJIT_NO_REF;
        }
        _PyTraceState_SetHome(c, slot, konst(c, _PyJIT_REP_WORD, 0));
    }
    pending_add(c, r);
    c->w.effect = 1;
    return failed(c) ? _PyJIT_NO_REF : r;
}

/* A binder (push_plan) moved the call's temporaries into the frame it
 * pushed, the callable's home and the operands that are not locals, and
 * counted the locals: the temporaries' homes are empty, as it leaves them */
void
_PyTraceExpand_BinderTookOperands(compiler *c)
{
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    if (!(head[0] & IR_F_LOCAL_B)) {
        _PyTraceState_SetHome(c, (int)IR_B(head[0]), konst(c, _PyJIT_REP_WORD, 0));
    }
    int n = _PyIR_CallSlotOperands(head[0]);
    for (int i = 0; i < n; i++) {
        if (!_PyIR_CallOperandIsLocal(head, i)) {
            _PyTraceState_SetHome(c, _PyIR_CallOperand(head, i), konst(c, _PyJIT_REP_WORD, 0));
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
static _PyJitRef
take_call_operand(compiler *c, int slot, int local)
{
    _PyJitRef r = _PyTraceState_ReadSlot(c, slot, 0);
    if (failed(c)) {
        return _PyJIT_NO_REF;
    }
    if (local) {
        if (!uncounted(c, r)) {
            _PyJitRef h = r;
            r = emit_node(c, _PyJitB_own_Dup(h), _PyJIT_REP_WORD, _PyJIT_OWN_OWNED,
                          _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        }
    }
    else {
        if (!uncounted(c, r) && c->ir->ins[r].own != _PyJIT_OWN_OWNED) {
            (void)refuse(c, "a take of a home the trace does not own");
            return _PyJIT_NO_REF;
        }
        _PyTraceState_SetHome(c, slot, konst(c, _PyJIT_REP_WORD, 0));
    }
    pending_add(c, r);
    c->w.effect = 1;
    return failed(c) ? _PyJIT_NO_REF : r;
}

/* own.TakeRange %o, L.f[%d], s[%first], %n: the owners of n elements of
 * span s, each into an element of the new object's array */
int
_PyTraceExpand_TakeRange(compiler *c, const _PyTraceTplOp *op)
{
    _PyJitRef o = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, 0), _PyJIT_REP_PTR);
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
            _PyJitRef r = take_call_operand(c, slot, local);
            if (r == _PyJIT_NO_REF) {
                return -1;
            }
            if (op->aux == _PyJIT_FIELD_Frame_slots && o == _PyTraceState_PushFrame(c)) {
                /* An argument of the callee: a home write (frame_rule) */
                _PyTraceState_PushArg(c, o, d + i, r);
            }
            else {
                pending_remove(c, r);
                emit_node(c, _PyJitB_obj_InitField(o, _PyJIT_NO_REF, r, op->aux, d + i),
                          _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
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
        _PyJitRef r = take_slot(c, span_slot(c, op->flags, (int)(first + i)));
        if (r == _PyJIT_NO_REF) {
            return -1;
        }
        emit_node(c, _PyJitB_obj_InitField(o, _PyJIT_NO_REF, r, op->aux, d + i),
                  _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (_PyJit_Fields[op->aux].owned) {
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
 * written with item i, a count of its own. */
int
_PyTraceExpand_PublishItems(compiler *c, const _PyTraceTplOp *op)
{
    _PyJitRef items = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, 0), _PyJIT_REP_PTR);
    if (failed(c)) {
        return -1;
    }
    int n = (int)c->w.opd[op->aux];
    for (int i = 0; i < n; i++) {
        int slot = span_slot(c, op->aux, i);
        _PyJitRef old = _PyTraceState_ReadSlot(c, slot, 0);
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, old) && c->ir->ins[old].own != _PyJIT_OWN_OWNED) {
            return refuse(c, "a write of a home the trace does not own");
        }
        if (c->w.nitems_old == MAX_PENDING) {
            return refuse(c, "a span of more than %d homes", MAX_PENDING);
        }
        c->w.items_old[c->w.nitems_old++] = old;
        pending_add(c, old);
        _PyJitRef item = emit_node(
            c, _PyJitB_mem_Load64(items, (int64_t)((size_t)i * sizeof(PyValue))),
            _PyJIT_REP_WORD, _PyJIT_OWN_BORROWED, items, _PyJIT_NO_SNAP);
        _PyJitRef dup = emit_node(c, _PyJitB_own_Dup(item), _PyJIT_REP_WORD,
                                    _PyJIT_OWN_OWNED, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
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
        _PyJitRef r = _PyTraceState_ReadSlot(c, from, 0);
        if (failed(c)) {
            return -1;
        }
        if (copy) {
            if (!uncounted(c, r)) {
                r = emit_node(c, _PyJitB_own_Dup(r), _PyJIT_REP_WORD, _PyJIT_OWN_OWNED,
                              _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                if (failed(c)) {
                    return -1;
                }
            }
        }
        else {
            if (!uncounted(c, r) && c->ir->ins[r].own != _PyJIT_OWN_OWNED) {
                return refuse(c, "a move of a home the trace does not own");
            }
            _PyTraceState_SetHome(c, from, konst(c, _PyJIT_REP_WORD, 0));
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
        _PyJitRef r = _PyTraceState_ReadSlot(c, slot, 0);
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, r) && c->ir->ins[r].own != _PyJIT_OWN_OWNED) {
            return refuse(c, "a take of a home the trace does not own");
        }
        if (c->w.nitems_old == MAX_PENDING) {
            return refuse(c, "a span of more than %d homes", MAX_PENDING);
        }
        c->w.items_old[c->w.nitems_old++] = r;
        pending_add(c, r);
        _PyTraceState_SetHome(c, slot, konst(c, _PyJIT_REP_WORD, 0));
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
    _PyJitRef owners[_PyJIT_MAX_ARGS * 4];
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
            _PyJitRef r = _PyTraceState_ReadSlot(c, slot, 0);
            if (failed(c)) {
                return -1;
            }
            if (!uncounted(c, r) && c->ir->ins[r].own != _PyJIT_OWN_OWNED) {
                return refuse(c, "a take of a home the trace does not own");
            }
            pending_add(c, r);
            _PyTraceState_SetHome(c, slot, konst(c, _PyJIT_REP_WORD, 0));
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

/* ---- Value-span gathering & residual helpers -------------------------- */

/* Maximum number of elements gathered into a trace.Slot buffer */
#define MAX_GATHER_SPAN 64

/* Find a block in template t that takes 1 parameter (%z: O) and writes dst
 * (_PyTRACE_TPL_HOME_WRITE), returning its block index and param value id. */
static int
find_publish_block(const _PyTraceTpl *t, int *param_out)
{
    if (t == NULL || !t->traceable) {
        return -1;
    }
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        if (b->nparams != 1) {
            continue;
        }
        for (int oi = 0; oi < b->nops; oi++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + oi);
            if (op->code == _PyTRACE_TPL_HOME_WRITE) {
                *param_out = TPL_PARAM(t, b, 0);
                return bi;
            }
        }
    }
    return -1;
}

/* Build a _PyTRACE_CONT_AT snapshot into cont_handler's ^Result/%z block
 * capturing owned result z, and emit the finalizer-queue + disturbed-frame
 * guards required after a Python-running call. */
static int
after_python_publish_cont(compiler *c, int cont_handler, _PyJitRef z)
{
    const _PyTraceTpl *ct = template_of(cont_handler);
    int param_v = -1;
    int block = find_publish_block(ct, &param_v);
    if (block < 0) {
        return refuse(c, "no publish continuation block for handler %d", cont_handler);
    }
    uint16_t snap = _PyTraceState_SnapshotOf(c, _PyTRACE_SNAP_AT, c->w.entry->word, 0);
    if (failed(c)) {
        return -1;
    }
    _PyTraceCont cont = {
        .handler = (uint16_t)cont_handler,
        .block = (uint16_t)block,
        .op = 0,
        .start = _PyTRACE_CONT_AT,
        .ncase = 0,
        .payload = _PyJIT_NO_REF,
        .out = _PyJIT_NO_REF,
    };
    _PyTraceContValue cap = {(uint16_t)param_v, z};
    if (_PyJitIR_Continue(c->ir, snap, &cont, &cap, 1) < 0) {
        return refuse(c, "no memory");
    }
    if (_PyTraceExpand_GuardFinalizersEmpty(c, snap) < 0) {
        return -1;
    }
    c->w.python = 1;
    return _PyTraceState_AfterPython(c, snap);
}

/* Guard that no finalizers are pending at c->w.next (after publishing). */
static int
guard_no_pending_finalizers_at_next(compiler *c)
{
    uint16_t snap = _PyTraceState_Snapshot(c, _PyTRACE_SNAP_AT, c->w.next);
    if (failed(c)) {
        return -1;
    }
    return _PyTraceExpand_GuardFinalizersEmpty(c, snap);
}

/* Obtain an owned (or uncounted) reference to home `dst`'s current value so
 * the caller can overwrite `dst` and close the previous owner. */
static _PyJitRef
take_old_home(compiler *c, int dst)
{
    _PyJitRef old_dst = _PyTraceState_ReadSlot(c, dst, 0);
    if (failed(c)) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef owned = _PyTraceExpand_PromoteHomeOwner(c, dst, old_dst);
    if (owned != _PyJIT_NO_REF) {
        return owned;
    }
    if (!failed(c)) {
        (void)refuse(c, "a write of a home the trace does not own");
    }
    return _PyJIT_NO_REF;
}

/* Take a temporary operand home for closing after publish. */
static int
take_temp_for_close(compiler *c, int slot, _PyJitRef *to_close, int *nclose,
                    int max_close)
{
    if (*nclose >= max_close) {
        return refuse(c, "too many temporaries in residual op");
    }
    _PyJitRef r = _PyTraceState_ReadSlot(c, slot, 0);
    if (failed(c)) {
        return -1;
    }
    if (!uncounted(c, r) && c->ir->ins[r].own != _PyJIT_OWN_OWNED) {
        return refuse(c, "a take of a home the trace does not own");
    }
    pending_add(c, r);
    _PyTraceState_SetHome(c, slot, konst(c, _PyJIT_REP_WORD, 0));
    to_close[(*nclose)++] = r;
    return failed(c) ? -1 : 0;
}

/* Publish `z` into home `dst` after taking its previous owner via
 * take_old_home(), returning that old owner in *old_out (still pending). */
static int
publish_dst_home(compiler *c, int dst, _PyJitRef z, _PyJitRef *old_out)
{
    _PyJitRef old_dst = take_old_home(c, dst);
    if (old_dst == _PyJIT_NO_REF) {
        return -1;
    }
    pending_remove(c, z);
    pending_add(c, old_dst);
    _PyTraceState_SetHome(c, dst, z);
    *old_out = old_dst;
    return failed(c) ? -1 : 0;
}

/* Gather a Span<O> into a trace.Slot buffer and invoke the matching builder
 * (Build.List, Build.Map, Build.Set, BuildText.Join, BuildSlice.Generic). */
int
_PyTraceExpand_SpanBuild(compiler *c)
{
    int arm = c->w.entry->arm;
    int row_op;
    switch (arm) {
        case ROP_HANDLER_Build_List:
            row_op = _PyJIT_OP_obj_BuildList;
            break;
        case ROP_HANDLER_Build_Map:
            row_op = _PyJIT_OP_obj_BuildMap;
            break;
        case ROP_HANDLER_Build_Set:
            row_op = _PyJIT_OP_obj_BuildSet;
            break;
        case ROP_HANDLER_BuildText_Join:
            row_op = _PyJIT_OP_obj_JoinText;
            break;
        case ROP_HANDLER_BuildSlice_Generic:
            row_op = _PyJIT_OP_obj_SliceFromParts;
            break;
        default:
            return refuse(c, "unsupported span build arm %d", arm);
    }
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    int dst = (int)IR_A(head[0]);
    int n = (int)IR_B(head[0]);
    if (n < 0 || n > MAX_GATHER_SPAN) {
        return refuse(c, "a value span of %d items exceeds %d", n, MAX_GATHER_SPAN);
    }
    c->w.effect = c->w.published = c->w.python = c->w.npending = c->w.nwrote = 0;
    _PyJitRef vals_ptr;
    if (n == 0) {
        vals_ptr = konst(c, _PyJIT_REP_PTR, 0);
    }
    else {
        vals_ptr = emit_node(c, _PyJitB_trace_Slot((uint16_t)(n * sizeof(PyValue))),
                             _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
                             _PyJIT_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        for (int i = 0; i < n; i++) {
            int slot = _PyIR_SpanElement(head, arm, i);
            _PyJitRef r = take_slot(c, slot);
            if (r == _PyJIT_NO_REF) {
                return -1;
            }
            emit_node(c, _PyJitB_mem_Store64(vals_ptr, r,
                                               (int64_t)((size_t)i * sizeof(PyValue))),
                      _PyJIT_REP_NONE, _PyJIT_OWN_OWNED, _PyJIT_NO_REF,
                      _PyJIT_NO_SNAP);
            pending_remove(c, r);
            if (failed(c)) {
                return -1;
            }
        }
    }
    /* Prime dst before BeforeCall so carry analysis records root reads and any
     * virtual-frame free-var materialization precedes the call's snapshot. */
    (void)_PyTraceState_ReadSlot(c, dst, 0);
    if (failed(c)) {
        return -1;
    }
    _PyJitRef args[2] = {vals_ptr, konst(c, _PyJIT_REP_SIZE, (int64_t)n)};
    if (failed(c) || _PyTraceState_BeforeCall(c, row_op, args, 2) < 0) {
        return -1;
    }
    uint16_t err_snap = _PyTraceState_SnapshotOf(c, _PyTRACE_SNAP_RAISE, c->w.entry->word, 0);
    if (failed(c)) {
        return -1;
    }
    _PyJitRef z = emit(c, row_op, _PyJIT_REP_NONE, _PyJIT_OWN_OWNED,
                         _PyJIT_NO_REF, err_snap, 0, 0, args, 2);
    if (failed(c)) {
        return -1;
    }
    pending_add(c, z);
    c->w.effect = 1;
    if (reentry(row_op) == _PyJIT_REENTRY_PYTHON) {
        if (after_python_publish_cont(c, ROP_HANDLER_Build_Tuple, z) < 0) {
            return -1;
        }
    }
    _PyJitRef old_dst;
    if (publish_dst_home(c, dst, z, &old_dst) < 0) {
        return -1;
    }
    c->w.published = 1;
    if (_PyTraceExpand_CloseOwner(c, old_dst) < 0) {
        return -1;
    }
    if (reentry(row_op) == _PyJIT_REENTRY_DRAINS) {
        if (guard_no_pending_finalizers_at_next(c) < 0) {
            return -1;
        }
    }
    return failed(c) ? -1 : 0;
}

/* Expand a residual CallEx, GetAttr, GetItem, Binary, or Add word cleanly in a trace. */
int
_PyTraceExpand_ResidualOp(compiler *c)
{
    int arm = c->w.entry->arm;
    int family = _PyRop_Arms[arm - ROP_FIRST_HANDLER].family;
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    _PyIRWord w0 = head[0];
    int dst = (int)IR_A(w0);
    c->w.effect = c->w.published = c->w.python = c->w.npending = c->w.nwrote = 0;

    /* Guard C stack room before entering a residual call */
    _PyJitRef ok = emit_node(c, _PyJitB_trace_CStackOk(), _PyJIT_REP_BOOL, 0,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
        return -1;
    }

    int row_op, cont_handler;
    _PyJitRef args[5];
    int nargs = 0;
    if (family == ROP_FAMILY_CallEx) {
        row_op = _PyJIT_OP_call_NativeExDirect;
        cont_handler = ROP_HANDLER_Call_BuiltinO;
        _PyJitRef fn_v = _PyTraceState_ReadSlot(c, (int)IR_B(w0), 0);
        if (failed(c)) {
            return -1;
        }
        args[0] = c->thread;
        args[1] = c->act.frame;
        args[2] = fn_v;
        args[3] = konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head);
        nargs = 4;
    }
    else if (family == ROP_FAMILY_GetAttr) {
        row_op = _PyJIT_OP_call_ResidualGetAttr;
        cont_handler = ROP_HANDLER_GetAttr_GetSet;
        _PyJitRef obj_v = _PyTraceState_ReadSlot(c, (int)IR_B(w0), 0);
        if (failed(c)) {
            return -1;
        }
        args[0] = c->act.frame;
        args[1] = obj_v;
        args[2] = konst(c, _PyJIT_REP_PTR,
                        (int64_t)(uintptr_t)_PyTrace_NameAt(c->act.code, IR_C(w0)));
        args[3] = konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head);
        nargs = 4;
    }
    else if (family == ROP_FAMILY_GetItem) {
        row_op = _PyJIT_OP_call_ResidualGetItem;
        cont_handler = ROP_HANDLER_GetItem_ListSlice;
        _PyJitRef obj_v = _PyTraceState_ReadSlot(c, (int)IR_B(w0), 0);
        _PyJitRef key_v = _PyTraceState_ReadSlot(c, (int)IR_C(w0), 0);
        if (failed(c)) {
            return -1;
        }
        args[0] = c->act.frame;
        args[1] = obj_v;
        args[2] = key_v;
        args[3] = konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head);
        nargs = 4;
    }
    else if (family == ROP_FAMILY_Binary || family == ROP_FAMILY_Add) {
        row_op = _PyJIT_OP_call_ResidualBinary;
        cont_handler = family == ROP_FAMILY_Add ? ROP_HANDLER_Add_Extended
                                                : ROP_HANDLER_Binary_Extended;
        _PyJitRef lhs_v = _PyTraceState_ReadSlot(c, (int)IR_B(w0), 0);
        _PyJitRef rhs_v = _PyTraceState_ReadSlot(c, (int)IR_C(w0), 0);
        if (failed(c)) {
            return -1;
        }
        int64_t binop = family == ROP_FAMILY_Add ? (int64_t)ROP_NUMERIC_NB_ADD
                                                 : (int64_t)IR_D(w0);
        args[0] = c->act.frame;
        args[1] = lhs_v;
        args[2] = rhs_v;
        args[3] = konst(c, _PyJIT_REP_I64, binop);
        args[4] = konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head);
        nargs = 5;
    }
    else {
        return refuse(c, "unsupported residual family %d", family);
    }
    if (failed(c) || _PyTraceState_BeforeCall(c, row_op, args, nargs) < 0) {
        return -1;
    }
    /* Refresh frame arg after BeforeCall materialized any virtual frames */
    if (family == ROP_FAMILY_CallEx) {
        args[1] = c->act.frame;
    }
    else {
        args[0] = c->act.frame;
    }
    uint16_t err_snap = _PyTraceState_SnapshotOf(c, _PyTRACE_SNAP_RAISE, c->w.entry->word, 0);
    if (failed(c)) {
        return -1;
    }
    _PyJitRef z = emit(c, row_op, _PyJIT_REP_NONE, _PyJIT_OWN_OWNED,
                         _PyJIT_NO_REF, err_snap, 0, 0, args, nargs);
    if (failed(c)) {
        return -1;
    }
    pending_add(c, z);
    c->w.effect = 1;
    if (after_python_publish_cont(c, cont_handler, z) < 0) {
        return -1;
    }
    /* Now undisturbed & no finalizers pending: publish {dst = z} and retire
     * spent temporaries + old dst in trace SSA. */
    _PyJitRef to_close[_PyJIT_MAX_ARGS * 4 + 3];
    int nclose = 0;
    int max_close = (int)Py_ARRAY_LENGTH(to_close) - 1;
    _PyJitRef old_dst;
    if (publish_dst_home(c, dst, z, &old_dst) < 0) {
        return -1;
    }
    if (family == ROP_FAMILY_CallEx) {
        int fn_slot = (int)IR_B(w0);
        if (!(w0 & IR_F_LOCAL_B) && fn_slot != dst &&
            take_temp_for_close(c, fn_slot, to_close, &nclose, max_close) < 0) {
            return -1;
        }
        int operands = _PyIR_CallSlotOperands(w0);
        for (int w = 1, left = operands; left > 0; w++, left -= IR_OPERANDS_PER_WORD) {
            _PyIRWord ops = head[w];
            uint64_t homes = ops >> 16;
            int count = Py_MIN(left, IR_OPERANDS_PER_WORD);
            for (int k = 0; k < count; k++, homes >>= 12) {
                int slot = (int)(homes & IR_FIELD_MAX);
                if (slot == dst || (ops & (IR_F_LOCAL_A << k))) {
                    continue;
                }
                if (take_temp_for_close(c, slot, to_close, &nclose, max_close) < 0) {
                    return -1;
                }
            }
        }
    }
    else if (family == ROP_FAMILY_GetAttr) {
        int obj_slot = (int)IR_B(w0);
        if (!(w0 & IR_F_LOCAL_B) && obj_slot != dst &&
            take_temp_for_close(c, obj_slot, to_close, &nclose, max_close) < 0) {
            return -1;
        }
    }
    else if (family == ROP_FAMILY_GetItem || family == ROP_FAMILY_Binary ||
             family == ROP_FAMILY_Add) {
        int b_slot = (int)IR_B(w0);
        int c_slot = (int)IR_C(w0);
        if (!(w0 & IR_F_LOCAL_B) && b_slot != dst &&
            take_temp_for_close(c, b_slot, to_close, &nclose, max_close) < 0) {
            return -1;
        }
        if (!(w0 & IR_F_LOCAL_C) && c_slot != dst && c_slot != b_slot &&
            take_temp_for_close(c, c_slot, to_close, &nclose, max_close) < 0) {
            return -1;
        }
    }
    c->w.published = 1;
    while (nclose > 0) {
        if (_PyTraceExpand_CloseOwner(c, to_close[--nclose]) < 0) {
            return -1;
        }
    }
    if (_PyTraceExpand_CloseOwner(c, old_dst) < 0) {
        return -1;
    }
    return failed(c) ? -1 : 0;
}

/* ---- Inline polymorphic attribute & method expansion ------------------
 *
 * Expand GetAttr.PolyShape[_TL], GetAttr.PolyInstance[_TL], and
 * GetMethod.PolyMethod[_TTL] directly into branchless polymorphic trace IR
 * from a compile-time snapshot of the site's poly table.  This avoids both
 * the out-of-line C helper call and the false virtual-frame escape caused by
 * passing %frame solely to locate frame->ir_words. */

typedef enum {
    POLY_KIND_NONE = 0,
    POLY_KIND_SHAPE,
    POLY_KIND_INSTANCE,
    POLY_KIND_METHOD,
} poly_attr_kind;

typedef struct {
    poly_attr_kind kind;
    int nrows;
    int all_values_layout;
    Py_ssize_t common_basicsize;
    uint32_t tv[FB_POLY_SIZE];
    uint32_t aux[FB_POLY_SIZE];
    uint32_t index[FB_POLY_SIZE];
    uint64_t class_value[FB_POLY_SIZE];
} poly_attr_snap;

static poly_attr_kind
poly_kind_of_arm(int arm)
{
    switch (arm) {
        case ROP_HANDLER_GetAttr_PolyShape:
        case ROP_HANDLER_GetAttr_PolyShape_TL:
            return POLY_KIND_SHAPE;
        case ROP_HANDLER_GetAttr_PolyInstance:
        case ROP_HANDLER_GetAttr_PolyInstance_TL:
            return POLY_KIND_INSTANCE;
        case ROP_HANDLER_GetMethod_PolyMethod:
        case ROP_HANDLER_GetMethod_PolyMethod_TTL:
            return POLY_KIND_METHOD;
        default:
            return POLY_KIND_NONE;
    }
}

static int
snapshot_poly_attr(compiler *c, poly_attr_snap *snap)
{
    const _PyTraceLogEntry *e = c->w.entry;
    poly_attr_kind kind = poly_kind_of_arm(e->arm);
    if (kind == POLY_KIND_NONE || e->missed) {
        return 0;
    }
    const _PyIRWord *head = &c->act.words[e->word];
    if ((int)IR_HANDLER(head[0]) != e->arm) {
        return 0;
    }
    if (kind == POLY_KIND_METHOD) {
        int callable_slot = (int)IR_A(head[0]);
        int self_dst_slot = (int)IR_B(head[0]);
        int nslots = _PyFrame_NumSlotsForCodeObject(c->act.code);
        if (self_dst_slot >= nslots || callable_slot == self_dst_slot) {
            return 0;
        }
    }
    uint32_t fb_idx = kind == POLY_KIND_METHOD
                      ? (uint32_t)(head[1] & 0xffffu)
                      : (uint32_t)IR_D(head[0]);
    const _PyFbHeader *fh = _PyIR_FbEntry(c->act.words, fb_idx);
    if (fh == _PyIR_FbEntry(c->act.words, IR_FB_SHARED) ||
        fh->state != FB_POLY || fh->poly == 0)
    {
        return 0;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(c->act.words), fh);
    *snap = (poly_attr_snap){
        .kind = kind,
        .all_values_layout = -1,
        .common_basicsize = -1,
    };
    for (int i = 0; i < FB_POLY_SIZE && poly->handler[i] != 0; i++) {
        uint32_t tv = poly->type_version[i];
        if (tv == 0) {
            continue;
        }
        /* Distinct type versions guarantee our branchless match mask is
         * strictly one-hot. */
        for (int j = 0; j < snap->nrows; j++) {
            if (snap->tv[j] == tv) {
                return 0;
            }
        }
        if (kind == POLY_KIND_SHAPE) {
            if (poly->payload[i].read_kind != _Py_FB_READ_SHAPE ||
                poly->aux[i] == _Py_SHAPE_NONE ||
                poly->index[i] < offsetof(PyDictValues, values))
            {
                continue;
            }
        }
        else if (kind == POLY_KIND_INSTANCE) {
            if ((poly->handler[i] != ROP_HANDLER_GetAttr_Shape &&
                 poly->handler[i] != ROP_HANDLER_GetAttr_Instance) ||
                poly->index[i] < offsetof(PyDictValues, values))
            {
                continue;
            }
        }
        else {
            int vl;
            if (poly->handler[i] == ROP_HANDLER_GetMethod_MethodValues) {
                vl = 1;
            }
            else if (poly->handler[i] == ROP_HANDLER_GetMethod_NoDict) {
                vl = 0;
            }
            else {
                continue;
            }
            if (poly->payload[i].class_value.bits == 0) {
                return 0;
            }
            if (snap->all_values_layout < 0) {
                snap->all_values_layout = vl;
            }
            else if (snap->all_values_layout != vl) {
                /* Mixed values_layout/NoDict receivers: fall back to template. */
                return 0;
            }
        }
        int r = snap->nrows++;
        snap->tv[r] = tv;
        snap->aux[r] = poly->aux[i];
        snap->index[r] = poly->index[i];
        snap->class_value[r] = poly->payload[i].class_value.bits;
        if (snap->common_basicsize != 0 &&
            (kind != POLY_KIND_METHOD || snap->all_values_layout == 1))
        {
            PyTypeObject *row_tp = _PyType_LookupByVersion(tv);
            if (row_tp == NULL || row_tp->tp_basicsize <= 0) {
                snap->common_basicsize = 0;
            }
            else if (snap->common_basicsize < 0) {
                snap->common_basicsize = row_tp->tp_basicsize;
            }
            else if (snap->common_basicsize != row_tp->tp_basicsize) {
                snap->common_basicsize = 0;
            }
        }
    }
    return snap->nrows > 0;
}

int
_PyTraceExpand_CanPolyAttr(compiler *c)
{
    poly_attr_snap snap;
    return snapshot_poly_attr(c, &snap);
}

static _PyJitRef
emit_poly_select_i64(compiler *c, const _PyJitRef *match, const int64_t *vals,
                     int nrows)
{
    int all_same = 1;
    for (int i = 1; i < nrows; i++) {
        if (vals[i] != vals[0]) {
            all_same = 0;
            break;
        }
    }
    if (all_same) {
        return konst(c, _PyJIT_REP_I64, vals[0]);
    }
    _PyJitRef zero = konst(c, _PyJIT_REP_I64, 0);
    _PyJitRef acc = _PyJIT_NO_REF;
    for (int i = 0; i < nrows; i++) {
        _PyJitRef mask = emit_node(c, _PyJitB_arith_Sub(zero, match[i]),
                                     _PyJIT_REP_I64, _PyJIT_OWN_NONE,
                                     _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef term = emit_node(
            c, _PyJitB_arith_And(mask, konst(c, _PyJIT_REP_I64, vals[i])),
            _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
            _PyJIT_NO_SNAP);
        if (i == 0) {
            acc = term;
        }
        else {
            acc = emit_node(c, _PyJitB_arith_Or(acc, term),
                            _PyJIT_REP_I64, _PyJIT_OWN_NONE,
                            _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        }
    }
    return acc;
}

static _PyJitRef
emit_poly_select_word(compiler *c, const _PyJitRef *match, _PyJitRef hit,
                      const uint64_t *vals, int nrows, _PyJitRef keeper)
{
    /* Use konst(WORD, 0) as the LHS of arith.Sub so every mask/term inherits
     * _PyJIT_REP_WORD through _PyJitIR_DeclaredRep without ever tagging
     * a counted class_value pointer as a WORD constant. */
    _PyJitRef zero_w = konst(c, _PyJIT_REP_WORD, 0);
    int all_same = 1;
    for (int i = 1; i < nrows; i++) {
        if (vals[i] != vals[0]) {
            all_same = 0;
            break;
        }
    }
    if (all_same) {
        _PyJitRef mask = emit_node(c, _PyJitB_arith_Sub(zero_w, hit),
                                     _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED,
                                     _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        return emit_node(
            c, _PyJitB_arith_And(mask, konst(c, _PyJIT_REP_I64, (int64_t)vals[0])),
            _PyJIT_REP_WORD, _PyJIT_OWN_BORROWED, keeper, _PyJIT_NO_SNAP);
    }
    _PyJitRef acc = _PyJIT_NO_REF;
    for (int i = 0; i < nrows; i++) {
        _PyJitRef mask = emit_node(c, _PyJitB_arith_Sub(zero_w, match[i]),
                                     _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED,
                                     _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef term = emit_node(
            c, _PyJitB_arith_And(mask, konst(c, _PyJIT_REP_I64, (int64_t)vals[i])),
            _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED, _PyJIT_NO_REF,
            _PyJIT_NO_SNAP);
        if (i == 0) {
            acc = term;
        }
        else {
            uint8_t own = (i == nrows - 1) ? _PyJIT_OWN_BORROWED : _PyJIT_OWN_UNCOUNTED;
            _PyJitRef keep = (i == nrows - 1) ? keeper : _PyJIT_NO_REF;
            acc = emit_node(c, _PyJitB_arith_Or(acc, term),
                            _PyJIT_REP_WORD, own, keep, _PyJIT_NO_SNAP);
        }
    }
    return acc;
}

int
_PyTraceExpand_PolyAttr(compiler *c)
{
    poly_attr_snap snap;
    if (!snapshot_poly_attr(c, &snap)) {
        return refuse(c, "poly attr feedback changed before expansion");
    }
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    _PyIRWord w0 = head[0];
    int obj_slot = snap.kind == POLY_KIND_METHOD ? (int)IR_C(w0) : (int)IR_B(w0);
    int obj_is_local = snap.kind == POLY_KIND_METHOD
                       ? ((w0 & IR_F_LOCAL_C) != 0)
                       : ((w0 & IR_F_LOCAL_B) != 0);

    c->w.effect = c->w.published = c->w.python = c->w.npending = c->w.nwrote = 0;

    _PyJitRef obj_v = _PyTraceState_ReadSlot(c, obj_slot, 0);
    if (failed(c) ||
        _PyTraceExpand_KindGuard(c, obj_v, _PyTRACE_KIND_OBJECT,
                                 c->w.entry->word) < 0)
    {
        return -1;
    }
    _PyJitRef o = emit_node(c, _PyJitB_val_AsObject(obj_v),
                              _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                              _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef tp = emit_node(
        c, _PyJitB_obj_LoadField(o, _PyJIT_NO_REF, _PyJIT_FIELD_Object_type, -1),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef ver = emit_node(
        c, _PyJitB_obj_LoadField(tp, _PyJIT_NO_REF, _PyJIT_FIELD_Type_version, -1),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    uint8_t vrep = c->ir->ins[ver].rep;
    _PyJitRef match[FB_POLY_SIZE];
    _PyJitRef hit = _PyJIT_NO_REF;
    for (int i = 0; i < snap.nrows; i++) {
        match[i] = emit_node(
            c, _PyJitB_arith_Eq(ver, konst(c, vrep, (int64_t)snap.tv[i])),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
            _PyJIT_NO_SNAP);
        if (i == 0) {
            hit = match[i];
        }
        else {
            hit = emit_node(c, _PyJitB_arith_Or(hit, match[i]),
                            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                            _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        }
    }
    if (failed(c) || _PyTraceExpand_GuardWith(c, hit, 1, 0) < 0) {
        return -1;
    }

    if (snap.kind == POLY_KIND_METHOD) {
        if (snap.all_values_layout) {
            _PyJitRef bsize = snap.common_basicsize > 0
                ? konst(c, _PyJIT_REP_SIZE, (int64_t)snap.common_basicsize)
                : emit_node(
                    c, _PyJitB_obj_LoadField(tp, _PyJIT_NO_REF,
                                               _PyJIT_FIELD_Type_basicsize, -1),
                    _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
                    _PyJIT_NO_SNAP);
            _PyJitRef iv = emit_node(
                c, _PyJitB_obj_AddressAt(o, bsize),
                _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
                _PyJIT_NO_SNAP);
            _PyJitRef valid = emit_node(
                c, _PyJitB_obj_LoadField(iv, _PyJIT_NO_REF,
                                           _PyJIT_FIELD_InlineValues_valid, -1),
                _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
                _PyJIT_NO_SNAP);
            if (failed(c)) {
                return -1;
            }
            _PyJitRef ok = emit_node(
                c, _PyJitB_arith_Ne(valid, konst(c, c->ir->ins[valid].rep, 0)),
                _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
                _PyJIT_NO_SNAP);
            if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
                return -1;
            }
        }
        _PyJitRef cached = emit_poly_select_word(
            c, match, hit, snap.class_value, snap.nrows, obj_v);
        _PyJitRef method = emit_node(
            c, _PyJitB_own_Dup(cached), _PyJIT_REP_WORD, _PyJIT_OWN_OWNED,
            _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        pending_add(c, method);
        _PyJitRef receiver;
        if (obj_is_local) {
            if (uncounted(c, obj_v)) {
                receiver = obj_v;
            }
            else {
                receiver = emit_node(
                    c, _PyJitB_own_Dup(obj_v), _PyJIT_REP_WORD,
                    _PyJIT_OWN_OWNED, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                if (failed(c)) {
                    return -1;
                }
            }
            pending_add(c, receiver);
        }
        else {
            if (!uncounted(c, obj_v) && c->ir->ins[obj_v].own != _PyJIT_OWN_OWNED) {
                return refuse(c, "a take of a home the trace does not own");
            }
            receiver = obj_v;
            pending_add(c, receiver);
            _PyTraceState_SetHome(c, obj_slot, konst(c, _PyJIT_REP_WORD, 0));
        }
        c->w.effect = 1;
        int callable_slot = (int)IR_A(w0);
        int self_dst_slot = (int)IR_B(w0);
        _PyJitRef old_callable, old_self_dst;
        if (publish_dst_home(c, callable_slot, method, &old_callable) < 0 ||
            publish_dst_home(c, self_dst_slot, receiver, &old_self_dst) < 0)
        {
            return -1;
        }
        c->w.published = 1;
        if (_PyTraceExpand_CloseOwner(c, old_callable) < 0 ||
            _PyTraceExpand_CloseOwner(c, old_self_dst) < 0)
        {
            return -1;
        }
        return failed(c) ? -1 : 0;
    }

    /* GetAttr.PolyShape[_TL] / GetAttr.PolyInstance[_TL] */
    _PyJitRef bsize = snap.common_basicsize > 0
        ? konst(c, _PyJIT_REP_SIZE, (int64_t)snap.common_basicsize)
        : emit_node(
            c, _PyJitB_obj_LoadField(tp, _PyJIT_NO_REF,
                                       _PyJIT_FIELD_Type_basicsize, -1),
            _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef iv = emit_node(
        c, _PyJitB_obj_AddressAt(o, bsize),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (snap.kind == POLY_KIND_SHAPE) {
        _PyJitRef shape = emit_node(
            c, _PyJitB_obj_LoadField(iv, _PyJIT_NO_REF,
                                       _PyJIT_FIELD_InlineValues_shape, -1),
            _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
            _PyJIT_NO_SNAP);
        int64_t aux_vals[FB_POLY_SIZE];
        for (int i = 0; i < snap.nrows; i++) {
            aux_vals[i] = (int64_t)snap.aux[i];
        }
        _PyJitRef want_shape = emit_poly_select_i64(c, match, aux_vals, snap.nrows);
        _PyJitRef shape_ok = emit_node(
            c, _PyJitB_arith_Eq(shape, want_shape),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
            _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, shape_ok, 1, 0) < 0) {
            return -1;
        }
    }
    else {
        _PyJitRef valid = emit_node(
            c, _PyJitB_obj_LoadField(iv, _PyJIT_NO_REF,
                                       _PyJIT_FIELD_InlineValues_valid, -1),
            _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
            _PyJIT_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        _PyJitRef valid_ok = emit_node(
            c, _PyJitB_arith_Ne(valid, konst(c, c->ir->ins[valid].rep, 0)),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
            _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, valid_ok, 1, 0) < 0) {
            return -1;
        }
    }
    int64_t offs[FB_POLY_SIZE];
    for (int i = 0; i < snap.nrows; i++) {
        offs[i] = (int64_t)snap.index[i] - (int64_t)offsetof(PyDictValues, values);
    }
    _PyJitRef slot_off = emit_poly_select_i64(c, match, offs, snap.nrows);
    _PyJitRef slot_ptr = emit_node(
        c, _PyJitB_obj_AddressAt(o, slot_off),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef val = emit_node(
        c, _PyJitB_obj_LoadField(slot_ptr, _PyJIT_NO_REF,
                                   _PyJIT_FIELD_InlineValues_values, 0),
        _PyJIT_REP_WORD, _PyJIT_OWN_BORROWED, obj_v, _PyJIT_NO_SNAP);
    if (snap.kind == POLY_KIND_INSTANCE) {
        _PyJitRef present = emit_node(
            c, _PyJitB_val_Present(val),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
            _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, present, 1, 0) < 0) {
            return -1;
        }
    }
    _PyJitRef res = emit_node(
        c, _PyJitB_own_Dup(val), _PyJIT_REP_WORD, _PyJIT_OWN_OWNED,
        _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    pending_add(c, res);
    c->w.effect = 1;
    int dst = (int)IR_A(w0);
    _PyJitRef old_dst;
    if (publish_dst_home(c, dst, res, &old_dst) < 0) {
        return -1;
    }
    _PyJitRef to_close[1];
    int nclose = 0;
    if (!obj_is_local && obj_slot != dst &&
        take_temp_for_close(c, obj_slot, to_close, &nclose, 1) < 0)
    {
        return -1;
    }
    c->w.published = 1;
    while (nclose > 0) {
        if (_PyTraceExpand_CloseOwner(c, to_close[--nclose]) < 0) {
            return -1;
        }
    }
    if (_PyTraceExpand_CloseOwner(c, old_dst) < 0) {
        return -1;
    }
    return failed(c) ? -1 : 0;
}

#endif
