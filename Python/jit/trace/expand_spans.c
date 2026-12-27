/*
 * Span-operand, span-builder, residual-op, and polymorphic attribute/method
 * expansion (_PyTraceExpand_TakeSpan, _PyTraceExpand_SpanBuild,
 * _PyTraceExpand_ResidualOp, _PyTraceExpand_PolyAttr,
 * _PyTraceExpand_ResidualForIter) called by expand.c.
 *
 * Span counts and indices must resolve to compile-time constants, and poly
 * feedback tables are snapshotted safely before emitting guards and fast
 * paths. Core template control flow lives in expand.c and call/continuation
 * expansion lives in expand_calls.c.
 */

#include "Python.h"
#include "pycore_dict.h"         // PyDictValues
#include "pycore_fb_poly.h"      // _PyFbPolyKind, _PyFbPolySnap, _PyFbPoly_SnapshotFromWords()
#include "pycore_function.h"     // FUNC_VERSION_FIRST_VALID
#include "pycore_interpframe.h"  // _PyFrame_NumSlotsForCodeObject(), FRAME_SPECIALS_SIZE
#include "pycore_typeobject.h"   // _PyType_LookupByVersion(), _PyType_IsNativeBufferLoadEligible()
#include "jit_intrinsic_emit.h"
#include "jit_trace.h"        // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING

#define PYJIT_ALLOW_TRACE_BUILD_IMPL 1
#include "build_impl.h"

/* Maximum number of elements gathered into a trace.Slot buffer */
#define MAX_GATHER_SPAN 64

/* The slot of element j of span operand i (_PyRopSpan_Slot) */
static inline int
span_slot(compiler *c, int i, int j)
{
    return tpl_span_slot(c->w.tpl, c->w.opd, &c->act.words[c->w.entry->word], i, j);
}

/* A constant operand of a span op */
static int
span_const(compiler *c, const _PyJitTplOp *op, int k, int64_t *v)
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
        if (!uncounted(c, r) && _PyJitIR_Span(c->ir).ins[r].own != _PyJIT_OWN_OWNED) {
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
        int s = (int)IR_B(head[0]);
        _PyTraceState_InvalidateMemSlot(c, s);
        _PyTraceState_SetHome(c, s, konst(c, _PyJIT_REP_WORD, 0));
    }
    int n = _PyIR_CallSlotOperands(head[0]);
    for (int i = 0; i < n; i++) {
        if (!_PyIR_CallOperandIsLocal(head, i)) {
            int s = _PyIR_CallOperand(head, i);
            _PyTraceState_InvalidateMemSlot(c, s);
            _PyTraceState_SetHome(c, s, konst(c, _PyJIT_REP_WORD, 0));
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
        if (!uncounted(c, r) && _PyJitIR_Span(c->ir).ins[r].own != _PyJIT_OWN_OWNED) {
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
_PyTraceExpand_TakeRange(compiler *c, const _PyJitTplOp *op)
{
    _PyJitRef o = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, 0), _PyJIT_REP_PTR);
    int64_t d, first, n;
    if (failed(c) || span_const(c, op, 1, &d) < 0 || span_const(c, op, 2, &first) < 0 ||
        span_const(c, op, 3, &n) < 0) {
        return -1;
    }
    if (op->flags == _PyJIT_TPL_NO_OPERAND) {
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
                emit_node(c, _PyJitB_FieldInit(o, _PyJIT_NO_REF, r, jit_field_from_raw((uint16_t)(op->aux)), d + i),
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
        emit_node(c, _PyJitB_FieldInit(o, _PyJIT_NO_REF, r, jit_field_from_raw((uint16_t)(op->aux)), d + i),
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

/* own.Take s : Span<O>: gather the owners of span operand op->aux into a
 * trace.Slot buffer (or NULL when empty), duping locals and clearing
 * temporary homes (matching method/expand.c and eval.c). */
int
_PyTraceExpand_TakeSpan(compiler *c, const _PyJitTplOp *op)
{
    int n = (int)c->w.opd[op->aux];
    if (n < 0 || n > MAX_GATHER_SPAN) {
        return refuse(c, "a value span of %d items exceeds %d", n, MAX_GATHER_SPAN);
    }
    if (n == 0) {
        if (op->dst != _PyJIT_TPL_NO_VALUE) {
            c->w.val[op->dst] = konst(c, _PyJIT_REP_PTR, 0);
        }
        return failed(c) ? -1 : 0;
    }
    _PyJitRef buf = emit_node(
        c, _PyJitB_core_Slot((uint16_t)(n * sizeof(PyValue))),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    for (int i = 0; i < n; i++) {
        int slot = span_slot(c, op->aux, i);
        _PyJitRef r = take_slot(c, slot);
        if (r == _PyJIT_NO_REF) {
            return -1;
        }
        emit_node(c, _PyJitB_mem_Store64(buf, r,
                                         (int64_t)((size_t)i * sizeof(PyValue))),
                  _PyJIT_REP_NONE, _PyJIT_OWN_OWNED, _PyJIT_NO_REF,
                  _PyJIT_NO_SNAP);
        pending_remove(c, r);
        if (failed(c)) {
            return -1;
        }
    }
    if (op->dst != _PyJIT_TPL_NO_VALUE) {
        c->w.val[op->dst] = buf;
    }
    return failed(c) ? -1 : 0;
}

/* own.RetireSources / own.RetireFailedCall over a named span operand:
 * on the failed-call path (op->flags != 0), refuse just like TPL_RETIRE;
 * on the success path (op->flags == 0), take and clear temporary homes now
 * and defer closing their owners until POINT (after frame.Publish). */
int
_PyTraceExpand_RetireSpan(compiler *c, const _PyJitTplOp *op)
{
    if (op->flags) {
        return refuse(c, "the logged path retires a failed call's sources");
    }
    int n = (int)c->w.opd[op->aux];
    int nlocals = _PyCode_IRFixed(c->act.code);
    for (int i = 0; i < n; i++) {
        int slot = span_slot(c, op->aux, i);
        if (slot < nlocals) {
            continue;
        }
        if (c->w.nretired_span == MAX_PENDING) {
            return refuse(c, "a span of more than %d homes", MAX_PENDING);
        }
        _PyJitRef r = _PyTraceState_ReadSlot(c, slot, 0);
        if (failed(c)) {
            return -1;
        }
        r = _PyTraceExpand_PromoteHomeOwner(c, slot, r);
        if (r == _PyJIT_NO_REF) {
            return failed(c) ? -1
                             : refuse(c, "a take of a home the trace does not own");
        }
        pending_add(c, r);
        _PyTraceState_SetHome(c, slot, konst(c, _PyJIT_REP_WORD, 0));
        c->w.retired_span[c->w.nretired_span++] = r;
        c->w.effect = 1;
    }
    return failed(c) ? -1 : 0;
}

/* Close owners deferred by RETIRE_SPAN once frame.Publish reaches POINT. */
int
_PyTraceExpand_CloseRetiredSpan(compiler *c)
{
    for (int i = 0; i < c->w.nretired_span; i++) {
        if (_PyTraceExpand_CloseOwner(c, c->w.retired_span[i]) < 0) {
            return -1;
        }
    }
    c->w.nretired_span = 0;
    return 0;
}

/* Return the underlying tuple or list value if `items` is the item-array
 * pointer of an exact PyTupleObject or PyListObject, setting `*is_list` to 1
 * for lists and 0 for tuples; otherwise return _PyJIT_NO_REF. */
static _PyJitRef
seq_owner_of_items(compiler *c, _PyJitRef items, int *is_list)
{
    *is_list = 0;
    if (items == _PyJIT_NO_REF) {
        return _PyJIT_NO_REF;
    }
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    const _PyJitIns *ins = &sp.ins[items];
    _PyJitRef base = _PyJIT_NO_REF;
    if (ins->op == _PyJIT_OP_obj_TupleItemsHeld) {
        base = _PyJitV_obj_TupleItemsHeld_sp(sp, items).v;
    }
    else if (ins->op == _PyJIT_OP_obj_AddressAt) {
        _PyJitV_obj_AddressAt av = _PyJitV_obj_AddressAt_sp(sp, items);
        if (is_const(c, av.offset) &&
            const_value(c, av.offset) == (int64_t)offsetof(PyTupleObject, ob_item)) {
            base = av.obj;
        }
    }
    else if (ins->op == _PyJIT_OP_obj_LoadField &&
             ins->field == _PyJIT_FIELD_List_items) {
        base = _PyJitV_obj_LoadField_sp(sp, items).obj;
        *is_list = 1;
    }
    if (base != _PyJIT_NO_REF && sp.ins[base].op == _PyJIT_OP_val_AsObject) {
        base = _PyJitV_val_AsObject_sp(sp, base).v;
    }
    return base;
}

/* Return 1 when no instruction strictly after `from` up to the current IR end
 * `to` can mutate a live PyListObject's ob_item array (bounded window to keep
 * compilation O(n)).  Only pure ops, reads, guards, own.Dup, and proven
 * non-deallocating own.Close may intervene; a C deallocator can release the
 * GIL or mutate heap state without queuing a Python finalizer. */
static int
list_unmodified_between(compiler *c, uint32_t from, uint32_t to)
{
    if (to <= from || to - from > 256) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    for (uint32_t k = from + 1; k < to; k++) {
        uint16_t op = sp.ins[k].op;
        if (op == _PyJIT_OP_own_Dup ||
            op == _PyJIT_OP_core_Guard || op == _PyJIT_OP_trace_PollGuard) {
            continue;
        }
        if (op == _PyJIT_OP_own_Close) {
            if (_PyJitClose_MayInvokeDealloc(&sp.ins[k])) {
                return 0;
            }
            continue;
        }
        uint32_t eff = _PyJit_Ops[op].effects;
        if ((eff & ~_PyJIT_EFFECT_reads) != 0) {
            return 0;
        }
    }
    return 1;
}

/* Return 1 when `old` is an own.Dup of an element loaded from the exact same
 * live tuple (or unmodified live list) `cur_seq` being unpacked right now.
 * Because `cur_seq` stays alive across the first n - 1 closes (every other old
 * value is guarded against deallocation), `cur_seq` holds at least one
 * reference on top of `old`'s own reference, so closing `old` cannot drop its
 * refcount to zero. */
static int
old_pinned_by_live_seq(compiler *c, _PyJitRef old, _PyJitRef cur_seq,
                       int cur_is_list)
{
    if (cur_seq == _PyJIT_NO_REF || old == cur_seq) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (sp.ins[old].op != _PyJIT_OP_own_Dup) {
        return 0;
    }
    _PyJitRef src = _PyJitV_own_Dup_sp(sp, old).value;
    if (src == _PyJIT_NO_REF || sp.ins[src].op != _PyJIT_OP_mem_Load64) {
        return 0;
    }
    _PyJitRef prev_items = _PyJitV_mem_Load64_sp(sp, src).base;
    int prev_is_list = 0;
    if (seq_owner_of_items(c, prev_items, &prev_is_list) != cur_seq ||
        prev_is_list != cur_is_list) {
        return 0;
    }
    if (cur_is_list && !list_unmodified_between(c, (uint32_t)src, sp.n)) {
        return 0;
    }
    return 1;
}

/* Build a BOOL ref that is 1 iff closing `old` cannot drop a heap object's
 * reference count to zero during the first n - 1 displaced-owner closes of a
 * span publish.  Uncounted values, NULL (empty slot), and immortals pass
 * branchlessly via Py_None; counted objects must have ob_refcnt > n - 1 so
 * even aliased destinations cannot trigger a premature finalizer before all
 * homes are updated. */
static _PyJitRef
unpack_old_safe_cond(compiler *c, _PyJitRef old, int n)
{
    /* Normalize PyValue_NULL (0) to PyValue_None (a valid Present uncounted
     * PyValue, avoiding the invalid raw word 1) while leaving every non-null
     * word unchanged, then test val.IsUncounted. */
    _PyJitRef present = emit_node(c, _PyJitB_val_Present(old),
                                  _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef is_null = emit_node(
        c, _PyJitB_arith_Eq(present, konst(c, _PyJIT_REP_BOOL, 0)),
        _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef null_mask = emit_node(
        c, _PyJitB_arith_Sub(konst(c, _PyJIT_REP_I64, 0), is_null),
        _PyJIT_REP_I64, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef none_word = konst(c, _PyJIT_REP_I64,
                                (int64_t)_PyValue_Word(PyValue_None));
    _PyJitRef null_fill = emit_node(
        c, _PyJitB_arith_And(null_mask, none_word),
        _PyJIT_REP_I64, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef nonnull = emit_node(c, _PyJitB_arith_Or(old, null_fill),
                                  _PyJIT_REP_WORD, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef is_unc = emit_node(c, _PyJitB_val_IsUncounted(nonnull),
                                 _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return _PyJIT_NO_REF;
    }
#ifdef Py_GIL_DISABLED
    return is_unc;
#else
    _PyJitRef is_counted = emit_node(
        c, _PyJitB_arith_Eq(is_unc, konst(c, _PyJIT_REP_BOOL, 0)),
        _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef mask = emit_node(
        c, _PyJitB_arith_Sub(konst(c, _PyJIT_REP_I64, 0), is_counted),
        _PyJIT_REP_I64, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef none_p = konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)Py_None);
    _PyJitRef diff = emit_node(c, _PyJitB_arith_Xor(none_p, old),
                               _PyJIT_REP_PTR, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef sel = emit_node(c, _PyJitB_arith_And(mask, diff),
                              _PyJIT_REP_I64, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef safe_ptr = emit_node(c, _PyJitB_arith_Xor(none_p, sel),
                                   _PyJIT_REP_PTR, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef rc32 = emit_node(
        c, _PyJitB_mem_Load32(safe_ptr, (int64_t)offsetof(PyObject, ob_refcnt)),
        _PyJIT_REP_I64, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    return emit_node(
        c, _PyJitB_arith_LtU(konst(c, _PyJIT_REP_I64, (int64_t)(n - 1)), rc32),
        _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
#endif
}

/* Guard that none of displaced owners olds[0..n-2] can drop a heap object's
 * refcount to zero before all n homes are updated, combining all required
 * checks into one trace.Guard.  On failure, execution continues in
 * eval_publish_items(), which publishes and closes each home sequentially. */
static int
guard_unpack_olds_no_dealloc(compiler *c, const _PyJitRef *olds, int n,
                             _PyJitRef items, _PyJitRef own_src)
{
    int cur_is_list = 0;
    _PyJitRef cur_seq = seq_owner_of_items(c, items, &cur_is_list);
    if (cur_seq == own_src) {
        /* A temporary source will be closed before olds[0..n-1] are closed,
         * so it does not pin any displaced owner across those closes. */
        cur_seq = _PyJIT_NO_REF;
    }
    _PyJitRef all_safe = _PyJIT_NO_REF;
    for (int i = 0; i < n - 1; i++) {
        if (uncounted(c, olds[i]) ||
            old_pinned_by_live_seq(c, olds[i], cur_seq, cur_is_list)) {
            continue;
        }
        if (c->w.python) {
            return refuse(c, "sequential unpack after python call");
        }
        _PyJitRef cond = unpack_old_safe_cond(c, olds[i], n);
        if (failed(c)) {
            return -1;
        }
        all_safe = all_safe == _PyJIT_NO_REF
                       ? cond
                       : emit_node(c, _PyJitB_arith_And(all_safe, cond),
                                   _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
    }
    if (all_safe == _PyJIT_NO_REF) {
        return 0;
    }
    return _PyTraceExpand_GuardWith(c, all_safe, 1, c->w.effect != 0);
}

/* frame.Publish {d[] = %v} of a Span<O>: verify that displaced owners 0..n-2
 * cannot invoke a finalizer before home n-1 is written (exiting into
 * eval_publish_items() otherwise), then publish each item with its own count
 * and queue any taken temporary source followed by displaced owners for
 * CLOSE_ITEMS after POINT. */
int
_PyTraceExpand_PublishItems(compiler *c, const _PyJitTplOp *op)
{
    _PyJitRef items = _PyTraceExpand_ArgRef(c, TPL_ARG(c->w.tpl, op, 0), _PyJIT_REP_PTR);
    if (failed(c)) {
        return -1;
    }
    _PyJitRef own_src = _PyJIT_NO_REF;
    if (op->nargs > 1) {
        const _PyJitTplArg *sa = TPL_ARG(c->w.tpl, op, 1);
        assert(sa->kind == _PyJIT_TPLARG_VALUE);
        own_src = c->w.val[sa->index];
    }
    int n = (int)c->w.opd[op->aux];
    int extra = (own_src != _PyJIT_NO_REF) ? 1 : 0;
    if (n == 0) {
        if (extra) {
            if (c->w.nitems_old + 1 > MAX_PENDING) {
                return refuse(c, "a span of more than %d homes", MAX_PENDING);
            }
            c->w.items_old[c->w.nitems_old++] = own_src;
        }
        return 0;
    }
    if (c->w.nitems_old + n + extra > MAX_PENDING) {
        return refuse(c, "a span of more than %d homes", MAX_PENDING);
    }
    int slots[MAX_PENDING];
    _PyJitRef olds[MAX_PENDING];
    for (int i = 0; i < n; i++) {
        int slot = span_slot(c, op->aux, i);
        for (int j = 0; j < i; j++) {
            if (slots[j] == slot) {
                return refuse(c, "duplicate destination in trace unpack");
            }
        }
        slots[i] = slot;
        _PyJitRef old = _PyTraceState_ReadSlot(c, slot, 0);
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, old) && _PyJitIR_Span(c->ir).ins[old].own != _PyJIT_OWN_OWNED) {
            return refuse(c, "a write of a home the trace does not own");
        }
        olds[i] = old;
    }
    if (guard_unpack_olds_no_dealloc(c, olds, n, items, own_src) < 0) {
        return -1;
    }
    if (own_src != _PyJIT_NO_REF) {
        /* Close the taken temporary source before displaced destinations once
         * all n items have independent own.Dup references (own_src is already
         * in c->w.pending from HOME_TAKE). */
        c->w.items_old[c->w.nitems_old++] = own_src;
    }
    for (int i = 0; i < n; i++) {
        c->w.items_old[c->w.nitems_old++] = olds[i];
        pending_add(c, olds[i]);
        _PyJitRef item = emit_node(
            c, _PyJitB_mem_Load64(items, (int64_t)((size_t)i * sizeof(PyValue))),
            _PyJIT_REP_WORD, _PyJIT_OWN_BORROWED, items, _PyJIT_NO_SNAP);
        _PyJitRef dup = emit_node(c, _PyJitB_own_Dup(item), _PyJIT_REP_WORD,
                                  _PyJIT_OWN_OWNED, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        _PyTraceState_SetHome(c, slots[i], dup);
        c->w.effect = 1;
    }
    return 0;
}

/* frame.Publish {d[] = s[]} and {d[] = own.Dup s[]}: the pairs in order, as
 * _PyRop_MoveInOrder and _PyRop_CopyHomes.  A destination is vacant when its
 * pair runs.  A move takes the source's owner and clears its home; a copy
 * writes a second owner and the source keeps its own. */
int
_PyTraceExpand_MoveHomes(compiler *c, const _PyJitTplOp *op, int copy)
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
            if (!uncounted(c, r) && _PyJitIR_Span(c->ir).ins[r].own != _PyJIT_OWN_OWNED) {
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
_PyTraceExpand_TakeHomes(compiler *c, const _PyJitTplOp *op)
{
    int n = (int)c->w.opd[op->aux];
    for (int i = 0; i < n; i++) {
        int slot = span_slot(c, op->aux, i);
        _PyJitRef r = _PyTraceState_ReadSlot(c, slot, 0);
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, r) && _PyJitIR_Span(c->ir).ins[r].own != _PyJIT_OWN_OWNED) {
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
_PyTraceExpand_SpendArgs(compiler *c, const _PyJitTplOp *op)
{
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    int kept = op->aux == _PyJIT_TPL_NO_VALUE ? -1 : (int)c->w.opd[op->aux];
    int operands = _PyIR_CallSlotOperands(head[0]);
    if (!c->w.published) {
        /* Pre-publish SpendArgs uses continuation snapshots (releases == 0).
         * Take and close one temporary slot at a time in reverse order so
         * earlier temporary slots remain live in their frame homes on any
         * side-exit; when more temporaries remain (i > 0), resume the
         * continuation at ARGS_SPEND so _PyRop_SpendArgs skips already-NULL
         * slots and closes the rest in exact reverse order. */
        int slots[_PyJIT_MAX_ARGS * 4];
        int nslots = 0;
        for (int w = 1, left = operands; left > 0; w++, left -= IR_OPERANDS_PER_WORD) {
            _PyIRWord ops = head[w];
            uint64_t homes = ops >> 16;
            int count = Py_MIN(left, IR_OPERANDS_PER_WORD);
            for (int k = 0; k < count; k++, homes >>= 12) {
                int slot = (int)(homes & IR_FIELD_MAX);
                if (slot == kept || (ops & (IR_F_LOCAL_A << k))) {
                    continue;
                }
                if (nslots == (int)Py_ARRAY_LENGTH(slots)) {
                    return refuse(c, "a call of more than %d temporaries", nslots);
                }
                slots[nslots++] = slot;
            }
        }
        for (int i = nslots - 1; i >= 0; i--) {
            int slot = slots[i];
            _PyJitRef r = _PyTraceState_ReadSlot(c, slot, 0);
            if (failed(c)) {
                return -1;
            }
            if (!uncounted(c, r) && _PyJitIR_Span(c->ir).ins[r].own != _PyJIT_OWN_OWNED) {
                return refuse(c, "a take of a home the trace does not own");
            }
            pending_add(c, r);
            _PyTraceState_SetHome(c, slot, konst(c, _PyJIT_REP_WORD, 0));
            c->w.effect = 1;
            int cont_op = (i > 0) ? c->w.cur_op : c->w.cur_op + 1;
            if (_PyTraceExpand_CloseOwnerAt(c, r, cont_op) < 0) {
                return -1;
            }
        }
        return 0;
    }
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
            if (!uncounted(c, r) && _PyJitIR_Span(c->ir).ins[r].own != _PyJIT_OWN_OWNED) {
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

/* ---- Value-span gathering & residual helpers ---- */

/* Find a block in template t that takes 1 parameter (%z: O) and writes dst
 * (_PyJIT_TPL_HOME_WRITE), returning its block index and param value id.
 * Prefers a block that closes spent operands before HOME_WRITE (e.g.
 * Add/Binary.Generic ^Result over ^Inline) so a side-exit during pre-publish
 * operand retirement finishes closing remaining spent operands before
 * publishing dst. */
static int
find_publish_block(const _PyJitTpl *t, int *param_out)
{
    if (t == NULL || !t->traceable) {
        return -1;
    }
    int fallback_bi = -1;
    int fallback_param = -1;
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyJitTplBlock *b = TPL_BLOCK(t, bi);
        if (b->nparams != 1) {
            continue;
        }
        int saw_pre_close = 0;
        for (int oi = 0; oi < b->nops; oi++) {
            const _PyJitTplOp *op = TPL_OP(t, b->ops + oi);
            if (op->code == _PyJIT_TPL_CLOSE) {
                saw_pre_close = 1;
            }
            if (op->code == _PyJIT_TPL_HOME_WRITE) {
                if (saw_pre_close) {
                    *param_out = TPL_PARAM(t, b, 0);
                    return bi;
                }
                if (fallback_bi < 0) {
                    fallback_bi = bi;
                    fallback_param = TPL_PARAM(t, b, 0);
                }
                break;
            }
        }
    }
    if (fallback_bi >= 0) {
        *param_out = fallback_param;
        return fallback_bi;
    }
    return -1;
}

/* Close an owned spent temporary operand BEFORE publishing `z` into `dst`,
 * attaching a _PyTRACE_CONT_AT snapshot into cont_handler's ^Result(%z) block
 * so any finalizer side-exit finishes retiring remaining spent operands and
 * publishing `z` in exact CPython order. */
static int
close_owner_with_publish_cont(compiler *c, _PyJitRef r, int cont_handler,
                              _PyJitRef z)
{
    pending_remove(c, r);
    if (uncounted(c, r)) {
        return 0;
    }
    if (_PyJitIR_Span(c->ir).ins[r].own != _PyJIT_OWN_OWNED) {
        return refuse(c, "a close of a value the trace does not own");
    }
    const _PyJitTpl *ct = template_of(cont_handler);
    int param_v = -1;
    int block = find_publish_block(ct, &param_v);
    if (block < 0) {
        return refuse(c, "no publish continuation block for handler %d",
                      cont_handler);
    }
    uint16_t snap = _PyTraceState_SnapshotOf(c, _PyJIT_SNAP_AT,
                                             c->w.entry->word, 0);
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
    emit_node(c, _PyJitB_own_Close(r), _PyJIT_REP_NONE, 0,
              _PyJIT_NO_REF, snap);
    c->w.effect = 1;
    return failed(c) ? -1 : 0;
}

/* Build a _PyTRACE_CONT_AT snapshot into cont_handler's ^Result/%z block
 * capturing owned result z, and emit the finalizer-queue + disturbed-frame
 * guards required after a Python-running call. */
static int
after_python_publish_cont(compiler *c, int cont_handler, _PyJitRef z)
{
    const _PyJitTpl *ct = template_of(cont_handler);
    int param_v = -1;
    int block = find_publish_block(ct, &param_v);
    if (block < 0) {
        return refuse(c, "no publish continuation block for handler %d", cont_handler);
    }
    uint16_t snap = _PyTraceState_SnapshotOf(c, _PyJIT_SNAP_AT, c->w.entry->word, 0);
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

/* Guard that no finalizers were queued by a nodrain span op (e.g. obj.JoinText
 * closing str-subclass parts) BEFORE publishing `z` into `dst`.  On failure,
 * exit.c drains pending finalizers while `dst` still holds its pre-op value,
 * then the continuation publishes `z` and retires `old dst`. */
static int
guard_pre_publish_finalizers_empty(compiler *c, int cont_handler, _PyJitRef z)
{
    const _PyJitTpl *ct = template_of(cont_handler);
    int param_v = -1;
    int block = find_publish_block(ct, &param_v);
    if (block < 0) {
        return refuse(c, "no publish continuation block for handler %d", cont_handler);
    }
    uint16_t snap = _PyTraceState_SnapshotOf(c, _PyJIT_SNAP_AT, c->w.entry->word, 0);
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
    if (!uncounted(c, r) && _PyJitIR_Span(c->ir).ins[r].own != _PyJIT_OWN_OWNED) {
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
        vals_ptr = emit_node(c, _PyJitB_core_Slot((uint16_t)(n * sizeof(PyValue))),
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
    uint16_t err_snap = _PyTraceState_SnapshotOf(c, _PyJIT_SNAP_RAISE, c->w.entry->word, 0);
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
    if (_PyJitOp_EntersPythonDirectly(&_PyJit_Ops[row_op])) {
        if (after_python_publish_cont(c, ROP_HANDLER_Build_Tuple, z) < 0) {
            return -1;
        }
    }
    else if (_PyJitOp_MayRunPython(&_PyJit_Ops[row_op]) ||
             arm == ROP_HANDLER_BuildText_Join)
    {
        if (guard_pre_publish_finalizers_empty(c, ROP_HANDLER_Build_Tuple, z) < 0) {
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
    return failed(c) ? -1 : 0;
}

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
static _PyJitRef
span_sink_emit_op(void *ctx, uint16_t op, uint8_t rep, uint16_t field,
                  int64_t imm, const _PyJitRef *args, int nargs)
{
    compiler *c = (compiler *)ctx;
    uint8_t own = _PyJIT_OWN_NONE;
    _PyJitRef keeper = _PyJIT_NO_REF;
    if (rep == _PyJIT_REP_WORD) {
        if ((_PyJitOp_IsFieldOp(op) || _PyJitOp_IsRawMem(op)) && nargs >= 1) {
            own = _PyJIT_OWN_BORROWED;
            keeper = args[0];
        }
        else if (_PyJit_Ops[op].pure) {
            own = _PyJIT_OWN_UNCOUNTED;
        }
    }
#ifndef NDEBUG
    {
        _PyJitRef exp_keeper = _PyJIT_NO_REF;
        uint8_t exp_own = _PyJitOp_SinkOwn(op, rep, c->ir, args, nargs, &exp_keeper);
        assert(own == exp_own && keeper == exp_keeper);
        assert(_PyJit_Ops[op].spends == 0);
    }
#endif
    return emit(c, op, rep, own, keeper, _PyJIT_NO_SNAP, field, imm, args, nargs);
}

static _PyJitRef
span_sink_emit_const(void *ctx, uint8_t rep, int64_t val)
{
    return konst((compiler *)ctx, rep, val);
}

static int
span_sink_emit_guard(void *ctx, _PyJitRef cond)
{
    return _PyTraceExpand_GuardWith((compiler *)ctx, cond, 1, 0);
}

static _PyJitRef
span_sink_emit_checked_op(void *ctx, uint16_t op, uint8_t rep,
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

static int
span_const_mv_fmt(compiler *c, _PyJitRef ref)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    for (int hops = 0; hops < 4 && ref < sp.n; hops++) {
        const _PyJitIns *ins = &sp.ins[ref];
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            ref = _PyJitSpan_Operands(sp, ins)[0];
            continue;
        }
        if (ins->op == _PyJIT_OP_core_Const && ins->rep == _PyJIT_REP_WORD) {
            PyValueBorrow v = { (uintptr_t)ins->imm };
            if (!PyValue_IsObject(v)) {
                return _PyJIT_BUF_FMT_ANY;
            }
            return _PyJitIntrinsic_ClassifyMemViewFormat(
                PyValue_AsKnownObjectBorrow(v), 0);
        }
        break;
    }
    return _PyJIT_BUF_FMT_ANY;
}

static int
span_logged_mv_fmt(compiler *c)
{
    for (int m = 0; m < c->w.entry->nfacts; m++) {
        const _PyTraceFact *f = &c->w.entry->facts[m];
        if (f->operand == 1 &&
            f->type == (uintptr_t)&PyMemoryView_Type &&
            f->aux != _PyTrace_AUX_NONE) {
            switch (f->aux) {
                case _PyTrace_AUX_MV_F64: return _PyJIT_BUF_FMT_F64;
                case _PyTrace_AUX_MV_I64: return _PyJIT_BUF_FMT_I64;
                case _PyTrace_AUX_MV_I32: return _PyJIT_BUF_FMT_I32;
                case _PyTrace_AUX_MV_U8:  return _PyJIT_BUF_FMT_U8;
                default:                  return _PyJIT_BUF_FMT_ANY;
            }
        }
    }
    return _PyJIT_BUF_FMT_ANY;
}

/* Find the caller's destination slot for the inlined call that entered
 * `depth` prior to log entry `from_k`, and return its code object and words
 * array in `*out_code` and `*out_words`.  Returns the caller's destination
 * slot (>= 0), or -1 if no enclosing call entry exists in the log. */
static int
span_find_caller_return_slot(compiler *c, int from_k, int depth,
                             PyCodeObject **out_code,
                             const _PyIRWord **out_words)
{
    if (depth <= 0 || depth > c->act.depth) {
        return -1;
    }
    PyCodeObject *caller_code = _PyTraceState_LevelCode(c, depth - 1);
    if (caller_code == NULL || caller_code->_co_exec == NULL) {
        return -1;
    }
    uint32_t caller_nwords = caller_code->_co_exec->nwords;
    for (int k = from_k; k > 0; k--) {
        const _PyTraceLogEntry *e = &c->log->entries[k];
        if (e->depth == depth && e->event == _PyTrace_EVENT_ENTER) {
            const _PyTraceLogEntry *call_e = &c->log->entries[k - 1];
            if (call_e->depth != depth - 1 ||
                call_e->event == _PyTrace_EVENT_ENTER ||
                call_e->word >= caller_nwords)
            {
                return -1;
            }
            if (call_e->event != _PyTrace_EVENT_RESIDUAL &&
                (call_e->code >= c->log->ncodes ||
                 c->log->codes[call_e->code].code != caller_code))
            {
                return -1;
            }
            const _PyIRWord *words = caller_code->_co_exec->words;
            *out_code = caller_code;
            *out_words = words;
            return (int)IR_A(words[call_e->word]);
        }
        if (e->depth < depth) {
            return -1;
        }
    }
    return -1;
}

static int
span_dst_used_as_tag(compiler *c, int dst, int want_float)
{
    if (c->act.code == NULL || c->act.code->_co_exec == NULL) {
        return 0;
    }
    int cur_slot = dst;
    int cur_depth = c->act.depth;
    PyCodeObject *cur_code = c->act.code;
    const _PyIRWord *cur_words = c->act.words;
    uint32_t cur_nwords = cur_code->_co_exec->nwords;
    int steps = 0;
    int limit = c->w.k + 128;
    if (limit > c->log->nentries) {
        limit = c->log->nentries;
    }
    for (int k = c->w.k + 1; k < limit && steps < 24; k++) {
        const _PyTraceLogEntry *e = &c->log->entries[k];
        if (e->depth > cur_depth) {
            continue;
        }
        if (e->depth < cur_depth) {
            break;
        }
        if (e->event == _PyTrace_EVENT_ENTER) {
            break;
        }
        /* EVENT_RETURN and EVENT_RESIDUAL record real executed words in
         * cur_code; EVENT_RESIDUAL stores the residual callee's code index in
         * e->code rather than cur_code. */
        if (e->word >= cur_nwords ||
            e->arm < ROP_FIRST_HANDLER ||
            e->arm >= ROP_FIRST_HANDLER + ROP_NUM_ARMS ||
            (e->event != _PyTrace_EVENT_RESIDUAL &&
             (e->code >= c->log->ncodes ||
              c->log->codes[e->code].code != cur_code)))
        {
            break;
        }
        steps++;
        _PyIRWord w = cur_words[e->word];
        int arm = _PyIR_DeclaredArm(e->arm);
        int family = _PyRop_Arms[e->arm - ROP_FIRST_HANDLER].family;
        if (family == ROP_FAMILY_Return) {
            if ((int)IR_A(w) == cur_slot && cur_depth > 0) {
                PyCodeObject *caller_code = NULL;
                const _PyIRWord *caller_words = NULL;
                int ret_slot = span_find_caller_return_slot(
                    c, k, cur_depth, &caller_code, &caller_words);
                if (ret_slot >= 0) {
                    cur_slot = ret_slot;
                    cur_depth--;
                    cur_code = caller_code;
                    cur_words = caller_words;
                    cur_nwords = caller_code->_co_exec->nwords;
                    continue;
                }
            }
            break;
        }
        if (want_float) {
            if (arm == ROP_HANDLER_Add_Float ||
                (arm >= ROP_HANDLER_Binary_Float_NB_INPLACE_ADD_TTT &&
                 arm <= ROP_HANDLER_Binary_Float_NB_INPLACE_POWER) ||
                (arm >= ROP_HANDLER_Compare_Float_LT &&
                 arm <= ROP_HANDLER_Compare_Float_GE))
            {
                if ((int)IR_B(w) == cur_slot || (int)IR_C(w) == cur_slot) {
                    return 1;
                }
            }
            else if (arm >= ROP_HANDLER_TestBranch_Float_TEST_LT &&
                     arm <= ROP_HANDLER_TestBranch_Float_TEST_GE)
            {
                if ((int)IR_A(w) == cur_slot || (int)IR_B(w) == cur_slot) {
                    return 1;
                }
            }
        }
        if (arm == ROP_HANDLER_Move_Transfer ||
            arm == ROP_HANDLER_Move_Copy ||
            arm == ROP_HANDLER_LocalWrite_Store ||
            arm == ROP_HANDLER_LocalRead_Bound)
        {
            if ((int)IR_B(w) == cur_slot) {
                cur_slot = (int)IR_A(w);
                continue;
            }
        }
        for (int m = 0; m < e->nfacts; m++) {
            int tag_match = want_float
                ? (e->facts[m].tag == _PyTrace_TAG_FLOAT)
                : (e->facts[m].tag == _PyTrace_TAG_INT ||
                   e->facts[m].tag == _PyTrace_TAG_INDEX);
            if (tag_match &&
                ((e->facts[m].operand == 1 && (int)IR_B(w) == cur_slot) ||
                 (e->facts[m].operand == 2 && (int)IR_C(w) == cur_slot)))
            {
                return 1;
            }
        }
        if ((int)IR_A(w) == cur_slot &&
            arm != ROP_HANDLER_SetItem_Generic &&
            arm != ROP_HANDLER_SetItem_Dict &&
            arm != ROP_HANDLER_SetItem_ListIndex)
        {
            break;
        }
    }
    return 0;
}

static int
span_dst_used_as_float(compiler *c, int dst)
{
    return span_dst_used_as_tag(c, dst, 1);
}

static int
span_dst_used_as_int(compiler *c, int dst)
{
    return span_dst_used_as_tag(c, dst, 0);
}

/* Layout mirror of arrayobject and arraydescr in Modules/arraymodule.c.
 * Verified at compile time against tp_basicsize, Py_TPFLAGS_IMMUTABLETYPE,
 * and module ownership ("array") before emitting direct raw accesses. */
typedef struct {
    char typecode[3];
    int itemsize;
} trace_array_descr;

typedef struct {
    PyObject_VAR_HEAD
    char *ob_item;
    Py_ssize_t allocated;
    const trace_array_descr *ob_descr;
    PyObject *weakreflist;
    Py_ssize_t ob_exports;
} trace_array_object;

static_assert(offsetof(trace_array_object, ob_base.ob_size) ==
                  offsetof(PyVarObject, ob_size),
              "trace_array_object ob_size must match PyVarObject");
static_assert(offsetof(trace_array_object, ob_item) == sizeof(PyVarObject),
              "trace_array_object ob_item offset mismatch");
static_assert(offsetof(trace_array_object, ob_descr) ==
                  sizeof(PyVarObject) + 2 * sizeof(void *),
              "trace_array_object ob_descr offset mismatch");

static int
trace_is_exact_array_type(PyTypeObject *tp)
{
    if (tp == NULL ||
        tp->tp_base != &PyBaseObject_Type ||
        !_PyJitType_HasImmutableClass(tp) ||
        tp->tp_basicsize != (Py_ssize_t)sizeof(trace_array_object) ||
        !_PyType_IsNativeBufferLoadEligible(tp) ||
        !_PyType_IsNativeBufferStoreEligible(tp))
    {
        return 0;
    }
    PyObject *mod = PyType_GetModule(tp);
    if (mod == NULL) {
        PyErr_Clear();
        return 0;
    }
    if (!PyModule_Check(mod)) {
        return 0;
    }
    PyModuleDef *def = PyModule_GetDef(mod);
    if (def == NULL || def->m_name == NULL || strcmp(def->m_name, "array") != 0) {
        return 0;
    }
    PyObject *dict = PyModule_GetDict(mod);
    if (dict == NULL || !PyDict_CheckExact(dict)) {
        return 0;
    }
    /* Never execute Python __eq__ inside the trace compiler: require a
     * unicode-only module dict before probing for "array". */
    PyDictKeysObject *dk = FT_ATOMIC_LOAD_PTR_ACQUIRE(((PyDictObject *)dict)->ma_keys);
    if (dk == NULL || !DK_IS_UNICODE(dk)) {
        return 0;
    }
    PyValue cls = PyValue_NULL;
    if (PyDict_GetValueString(dict, "array", &cls) <= 0) {
        PyErr_Clear();
        return 0;
    }
    int match = PyValue_IsObject(cls) &&
                PyValue_AsKnownObjectBorrow(PyValue_Borrow(cls)) == (PyObject *)tp;
    PyValue_Close(cls);
    return match;
}

static int
trace_classify_const_array_fmt(compiler *c, _PyJitRef ref, PyTypeObject *ltp,
                               int *out_is_const)
{
    *out_is_const = 0;
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    for (int hops = 0; hops < 4 && ref < sp.n; hops++) {
        const _PyJitIns *ins = &sp.ins[ref];
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            ref = _PyJitSpan_Operands(sp, ins)[0];
            continue;
        }
        if (ins->op == _PyJIT_OP_core_Const && ins->rep == _PyJIT_REP_WORD) {
            PyValueBorrow v = { (uintptr_t)ins->imm };
            if (!PyValue_IsObject(v)) {
                return _PyJIT_BUF_FMT_ANY;
            }
            PyObject *obj = PyValue_AsKnownObjectBorrow(v);
            if (!Py_IS_TYPE(obj, ltp)) {
                return _PyJIT_BUF_FMT_ANY;
            }
            *out_is_const = 1;
            const trace_array_object *ao = (const trace_array_object *)obj;
            if (ao->ob_descr == NULL || ao->ob_descr->typecode[1] != '\0') {
                return _PyJIT_BUF_FMT_ANY;
            }
            switch (ao->ob_descr->typecode[0]) {
                case 'd':
                    return ao->ob_descr->itemsize == (int)sizeof(double)
                        ? _PyJIT_BUF_FMT_F64 : _PyJIT_BUF_FMT_ANY;
                case 'q':
#if SIZEOF_LONG == 8
                case 'l':
#endif
                    return ao->ob_descr->itemsize == (int)sizeof(int64_t)
                        ? _PyJIT_BUF_FMT_I64 : _PyJIT_BUF_FMT_ANY;
                case 'i':
                    return ao->ob_descr->itemsize == (int)sizeof(int)
                        ? _PyJIT_BUF_FMT_I32 : _PyJIT_BUF_FMT_ANY;
                case 'B':
                    return ao->ob_descr->itemsize == 1
                        ? _PyJIT_BUF_FMT_U8 : _PyJIT_BUF_FMT_ANY;
                default:
                    return _PyJIT_BUF_FMT_ANY;
            }
        }
        break;
    }
    return _PyJIT_BUF_FMT_ANY;
}

/* Check whether any SetItem/GetItem in the current activation's log slice
 * touches a float value on the same receiver slot (handles integer-literal
 * stores like a[i] = 0 into an array.array('d') that is read as float
 * elsewhere). */
static int
trace_log_array_slot_uses_float(compiler *c, int recv_slot)
{
    if (recv_slot < 0 || c->act.code == NULL || c->act.code->_co_exec == NULL) {
        return 0;
    }
    uint32_t nwords = c->act.code->_co_exec->nwords;
    int act_lo = 0;
    int act_hi = c->log->nentries;
    if (c->act.depth > 0) {
        act_lo = c->w.k;
        while (act_lo > 0) {
            const _PyTraceLogEntry *pe = &c->log->entries[act_lo];
            if (pe->depth == c->act.depth && pe->event == _PyTrace_EVENT_ENTER) {
                break;
            }
            if (c->log->entries[act_lo - 1].depth < c->act.depth) {
                break;
            }
            act_lo--;
        }
        act_hi = c->w.k + 1;
        while (act_hi < c->log->nentries &&
               c->log->entries[act_hi].depth >= c->act.depth)
        {
            if (c->log->entries[act_hi].depth == c->act.depth &&
                c->log->entries[act_hi].event == _PyTrace_EVENT_ENTER)
            {
                break;
            }
            act_hi++;
        }
    }
    for (int k = act_lo; k < act_hi; k++) {
        const _PyTraceLogEntry *e = &c->log->entries[k];
        if (e->depth != c->act.depth || e->event == _PyTrace_EVENT_ENTER) {
            continue;
        }
        if (e->word >= nwords ||
            (e->event != _PyTrace_EVENT_RESIDUAL &&
             (e->code >= c->log->ncodes ||
              c->log->codes[e->code].code != c->act.code)))
        {
            continue;
        }
        _PyIRWord w = c->act.words[e->word];
        int arm = _PyIR_DeclaredArm(e->arm);
        if (arm == ROP_HANDLER_SetItem_Generic && (int)IR_A(w) == recv_slot) {
            for (int m = 0; m < e->nfacts; m++) {
                if (e->facts[m].operand == 3 &&
                    e->facts[m].tag == _PyTrace_TAG_FLOAT)
                {
                    return 1;
                }
            }
        }
        else if (arm == ROP_HANDLER_GetItem_Generic && (int)IR_B(w) == recv_slot) {
            int save_k = c->w.k;
            c->w.k = k;
            int is_flt = span_dst_used_as_float(c, (int)IR_A(w));
            c->w.k = save_k;
            if (is_flt) {
                return 1;
            }
        }
    }
    return 0;
}

static int
trace_buf_fmt_desc(int scalar_fmt, char *out_ch, char *out_alt_ch,
                   uint8_t *out_width)
{
    switch (scalar_fmt) {
        case _PyJIT_BUF_FMT_F64:
            *out_ch = 'd';
            *out_alt_ch = 0;
            *out_width = 8;
            return 1;
        case _PyJIT_BUF_FMT_I64:
            *out_ch = 'q';
#if SIZEOF_LONG == 8
            *out_alt_ch = 'l';
#else
            *out_alt_ch = 0;
#endif
            *out_width = 8;
            return 1;
        case _PyJIT_BUF_FMT_I32:
            *out_ch = 'i';
            *out_alt_ch = 0;
            *out_width = 4;
            return 1;
        case _PyJIT_BUF_FMT_U8:
            *out_ch = 'B';
            *out_alt_ch = 0;
            *out_width = 1;
            return 1;
        default:
            return 0;
    }
}

static int
trace_emit_buf_scalar_body(compiler *c, int scalar_fmt, int is_store,
                           _PyJitRef addr, _PyJitRef val_v, _PyJitRef *out_res)
{
    if (!is_store) {
        _PyJitRef res = _PyJIT_NO_REF;
        switch (scalar_fmt) {
            case _PyJIT_BUF_FMT_F64: {
                _PyJitRef fv = emit_node(c, _PyJitB_mem_Load64(addr, 0),
                                         _PyJIT_REP_F64, _PyJIT_OWN_NONE,
                                         _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                if (failed(c)) {
                    return -1;
                }
                uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE,
                                                       c->w.entry->word);
                if (failed(c)) {
                    return -1;
                }
                res = emit(c, _PyJIT_OP_val_FloatWord, _PyJIT_REP_WORD,
                           _PyJIT_OWN_UNCOUNTED, _PyJIT_NO_REF, snap,
                           0, 0, &fv, 1);
                break;
            }
            case _PyJIT_BUF_FMT_I64: {
                _PyJitRef qv = emit_node(c, _PyJitB_mem_Load64(addr, 0),
                                         _PyJIT_REP_I64, _PyJIT_OWN_NONE,
                                         _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                _PyJitRef outside = emit_node(c, _PyJitB_val_IntOutsideInline(qv),
                                              _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                                              _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                _PyJitRef ok = emit_node(
                    c, _PyJitB_arith_Eq(outside, konst(c, _PyJIT_REP_BOOL, 0)),
                    _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                    _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
                    return -1;
                }
                res = emit_node(c, _PyJitB_val_FromInlineInt(qv),
                                _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED,
                                _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                break;
            }
            case _PyJIT_BUF_FMT_I32: {
                _PyJitRef raw = emit_node(c, _PyJitB_mem_Load32(addr, 0),
                                          _PyJIT_REP_I64, _PyJIT_OWN_NONE,
                                          _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                _PyJitRef sb = konst(c, _PyJIT_REP_I64, (int64_t)0x80000000LL);
                _PyJitRef xored = emit_node(c, _PyJitB_arith_Xor(raw, sb),
                                            _PyJIT_REP_I64, _PyJIT_OWN_NONE,
                                            _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                _PyJitRef sv = emit_node(c, _PyJitB_arith_Sub(xored, sb),
                                         _PyJIT_REP_I64, _PyJIT_OWN_NONE,
                                         _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                res = emit_node(c, _PyJitB_val_FromInlineInt(sv),
                                _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED,
                                _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                break;
            }
            case _PyJIT_BUF_FMT_U8: {
                _PyJitRef bv = emit_node(c, _PyJitB_mem_Load8(addr, 0),
                                         _PyJIT_REP_I64, _PyJIT_OWN_NONE,
                                         _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                res = emit_node(c, _PyJitB_val_FromInlineInt(bv),
                                _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED,
                                _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                break;
            }
            default:
                return -1;
        }
        if (failed(c)) {
            return -1;
        }
        if (out_res != NULL) {
            *out_res = res;
        }
        return 0;
    }

    if (scalar_fmt == _PyJIT_BUF_FMT_F64) {
        _PyJitRef zero_f = konst(c, _PyJIT_REP_WORD,
                                 (int64_t)_PyValue_Word(PyValue_FromDouble(0.0)));
        _PyJitRef is_num = emit_node(c, _PyJitB_val_FloatOperands(val_v, zero_f),
                                     _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                                     _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, is_num, 1, 0) < 0) {
            return -1;
        }
        _PyJitRef fv = emit_node(c, _PyJitB_val_AsDouble(val_v),
                                 _PyJIT_REP_F64, _PyJIT_OWN_NONE,
                                 _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        (void)emit_node(c, _PyJitB_mem_Store64(addr, fv, 0),
                        _PyJIT_REP_NONE, _PyJIT_OWN_NONE,
                        _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        return failed(c) ? -1 : 0;
    }

    _PyJitRef is_int = emit_node(c, _PyJitB_val_BothInlineInt(val_v, val_v),
                                 _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                                 _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_int, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef iv = emit_node(c, _PyJitB_val_IntIndex(val_v),
                             _PyJIT_REP_SIZE, _PyJIT_OWN_NONE,
                             _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (scalar_fmt == _PyJIT_BUF_FMT_I32) {
        _PyJitRef biased = emit_node(
            c, _PyJitB_arith_Add(iv, konst(c, _PyJIT_REP_SIZE, (int64_t)1 << 31)),
            _PyJIT_REP_SIZE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef in_rng = emit_node(
            c, _PyJitB_arith_LtU(biased, konst(c, _PyJIT_REP_SIZE, (int64_t)1 << 32)),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, in_rng, 1, 0) < 0) {
            return -1;
        }
        (void)emit_node(c, _PyJitB_mem_Store32(addr, iv, 0),
                        _PyJIT_REP_NONE, _PyJIT_OWN_NONE,
                        _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    }
    else if (scalar_fmt == _PyJIT_BUF_FMT_U8) {
        _PyJitRef in_rng = emit_node(
            c, _PyJitB_arith_LtU(iv, konst(c, _PyJIT_REP_SIZE, 256)),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, in_rng, 1, 0) < 0) {
            return -1;
        }
        (void)emit_node(c, _PyJitB_mem_Store8(addr, iv, 0),
                        _PyJIT_REP_NONE, _PyJIT_OWN_NONE,
                        _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    }
    else {
        (void)emit_node(c, _PyJitB_mem_Store64(addr, iv, 0),
                        _PyJIT_REP_NONE, _PyJIT_OWN_NONE,
                        _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    }
    return failed(c) ? -1 : 0;
}

static int
trace_emit_buf_fmt_guard(compiler *c, _PyJitRef fmt_ch, _PyJitRef itemsize,
                         char ch, char alt_ch, uint8_t width)
{
    if (alt_ch != 0) {
        _PyJitRef eq0 = emit_node(
            c, _PyJitB_arith_Eq(fmt_ch, konst(c, _PyJIT_REP_I64, (int64_t)(unsigned char)ch)),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef eq1 = emit_node(
            c, _PyJitB_arith_Eq(fmt_ch, konst(c, _PyJIT_REP_I64, (int64_t)(unsigned char)alt_ch)),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef ok = emit_node(c, _PyJitB_arith_Or(eq0, eq1),
                                 _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                                 _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
            return -1;
        }
    }
    else {
        _PyJitRef ok = emit_node(
            c, _PyJitB_arith_Eq(fmt_ch, konst(c, _PyJIT_REP_I64, (int64_t)(unsigned char)ch)),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
            return -1;
        }
    }
    _PyJitRef isz_ok = emit_node(
        c, _PyJitB_arith_Eq(itemsize, konst(c, _PyJIT_REP_I64, (int64_t)width)),
        _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, isz_ok, 1, 0) < 0) {
        return -1;
    }
    return 0;
}

static int
trace_emit_buffer_1d_bytes_like(compiler *c, PyTypeObject *ltp, int is_store,
                                _PyJitRef obj_v, _PyJitRef key_v,
                                _PyJitRef val_v, _PyJitRef *out_res)
{
    if (is_store && ltp == &PyBytes_Type) {
        return 0;
    }
    int is_bytes = (ltp == &PyBytes_Type);
    if (_PyTraceExpand_KindGuard(c, obj_v, _PyJIT_KIND_OBJECT,
                                 c->w.entry->word) < 0)
    {
        return -1;
    }
    _PyJitRef obj = emit_node(c, _PyJitB_val_AsObject(obj_v),
                              _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                              _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef tp = emit_node(
        c, _PyJitB_obj_LoadField(obj, _PyJIT_NO_REF, _PyJIT_FIELD_Object_type, -1),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef tp_ok = emit_node(
        c, _PyJitB_arith_Eq(tp, konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)ltp)),
        _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, tp_ok, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef is_int = emit_node(c, _PyJitB_val_BothInlineInt(key_v, key_v),
                                 _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                                 _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_int, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef i0 = emit_node(c, _PyJitB_val_IntIndex(key_v),
                             _PyJIT_REP_SIZE, _PyJIT_OWN_NONE,
                             _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef sz = emit_node(
        c, _PyJitB_obj_LoadField(
               obj, _PyJIT_NO_REF,
               is_bytes ? _PyJIT_FIELD_Bytes_size : _PyJIT_FIELD_ByteArray_size,
               -1),
        _PyJIT_REP_SIZE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef norm = emit_node(c, _PyJitB_arith_FoldFromEnd(i0, sz),
                               _PyJIT_REP_SIZE, _PyJIT_OWN_NONE,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef in_b = emit_node(c, _PyJitB_arith_LtU(norm, sz),
                               _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, in_b, 1, 0) < 0) {
        return -1;
    }
    if (is_bytes) {
        _PyJitRef bv = emit_node(
            c, _PyJitB_obj_LoadField(obj, norm, _PyJIT_FIELD_Bytes_sval, 0),
            _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef res = emit_node(c, _PyJitB_val_FromInlineInt(bv),
                                  _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED,
                                  _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        if (out_res != NULL) {
            *out_res = res;
        }
        return 1;
    }
    _PyJitRef start = emit_node(
        c, _PyJitB_obj_LoadField(obj, _PyJIT_NO_REF, _PyJIT_FIELD_ByteArray_start, -1),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef addr = emit_node(c, _PyJitB_obj_AddressAt(start, norm),
                               _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        trace_emit_buf_scalar_body(c, _PyJIT_BUF_FMT_U8, is_store,
                                   addr, val_v, out_res) < 0)
    {
        return -1;
    }
    return 1;
}

static int
trace_emit_buffer_1d_memoryview(compiler *c, int scalar_fmt, int is_store,
                                _PyJitRef obj_v, _PyJitRef key_v,
                                _PyJitRef val_v, _PyJitRef *out_res)
{
    char ch = 0, alt_ch = 0;
    uint8_t width = 0;
    if (!trace_buf_fmt_desc(scalar_fmt, &ch, &alt_ch, &width)) {
        return 0;
    }
    if (_PyTraceExpand_KindGuard(c, obj_v, _PyJIT_KIND_OBJECT,
                                 c->w.entry->word) < 0)
    {
        return -1;
    }
    _PyJitRef mv = emit_node(c, _PyJitB_val_AsObject(obj_v),
                             _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                             _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef tp = emit_node(
        c, _PyJitB_obj_LoadField(mv, _PyJIT_NO_REF, _PyJIT_FIELD_Object_type, -1),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef tp_ok = emit_node(
        c, _PyJitB_arith_Eq(tp, konst(c, _PyJIT_REP_PTR,
                                      (int64_t)(uintptr_t)&PyMemoryView_Type)),
        _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, tp_ok, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef zero_i = konst(c, _PyJIT_REP_I64, 0);
    _PyJitRef zptr = konst(c, _PyJIT_REP_PTR, 0);
    _PyJitRef flags = emit_node(
        c, _PyJitB_obj_LoadField(mv, _PyJIT_NO_REF, _PyJIT_FIELD_MemoryView_flags, -1),
        _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef rel = emit_node(
        c, _PyJitB_arith_And(flags, konst(c, _PyJIT_REP_I64, (int64_t)_Py_MEMORYVIEW_RELEASED)),
        _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        _PyTraceExpand_GuardWith(
            c, emit_node(c, _PyJitB_arith_Eq(rel, zero_i), _PyJIT_REP_BOOL,
                         _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP),
            1, 0) < 0)
    {
        return -1;
    }
    _PyJitRef mbuf = emit_node(
        c, _PyJitB_obj_LoadField(mv, _PyJIT_NO_REF, _PyJIT_FIELD_MemoryView_mbuf, -1),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        _PyTraceExpand_GuardWith(
            c, emit_node(c, _PyJitB_arith_Ne(mbuf, zptr), _PyJIT_REP_BOOL,
                         _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP),
            1, 0) < 0)
    {
        return -1;
    }
    _PyJitRef mb_flags = emit_node(
        c, _PyJitB_obj_LoadField(mbuf, _PyJIT_NO_REF, _PyJIT_FIELD_ManagedBuffer_flags, -1),
        _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef mb_rel = emit_node(
        c, _PyJitB_arith_And(mb_flags,
                             konst(c, _PyJIT_REP_I64, (int64_t)_Py_MANAGED_BUFFER_RELEASED)),
        _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        _PyTraceExpand_GuardWith(
            c, emit_node(c, _PyJitB_arith_Eq(mb_rel, zero_i), _PyJIT_REP_BOOL,
                         _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP),
            1, 0) < 0)
    {
        return -1;
    }
    if (is_store) {
        _PyJitRef ro = emit_node(
            c, _PyJitB_obj_LoadField(mv, _PyJIT_NO_REF, _PyJIT_FIELD_MemoryView_readonly, -1),
            _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) ||
            _PyTraceExpand_GuardWith(
                c, emit_node(c, _PyJitB_arith_Eq(ro, zero_i), _PyJIT_REP_BOOL,
                             _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP),
                1, 0) < 0)
        {
            return -1;
        }
    }
    _PyJitRef ndim = emit_node(
        c, _PyJitB_obj_LoadField(mv, _PyJIT_NO_REF, _PyJIT_FIELD_MemoryView_ndim, -1),
        _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        _PyTraceExpand_GuardWith(
            c, emit_node(c, _PyJitB_arith_Eq(ndim, konst(c, _PyJIT_REP_I64, 1)),
                         _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP),
            1, 0) < 0)
    {
        return -1;
    }
    _PyJitRef suboff = emit_node(
        c, _PyJitB_obj_LoadField(mv, _PyJIT_NO_REF, _PyJIT_FIELD_MemoryView_suboffsets, -1),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        _PyTraceExpand_GuardWith(
            c, emit_node(c, _PyJitB_arith_Eq(suboff, zptr), _PyJIT_REP_BOOL,
                         _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP),
            1, 0) < 0)
    {
        return -1;
    }
    _PyJitRef fmt = emit_node(
        c, _PyJitB_obj_LoadField(mv, _PyJIT_NO_REF, _PyJIT_FIELD_MemoryView_format, -1),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        _PyTraceExpand_GuardWith(
            c, emit_node(c, _PyJitB_arith_Ne(fmt, zptr), _PyJIT_REP_BOOL,
                         _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP),
            1, 0) < 0)
    {
        return -1;
    }
    _PyJitRef c0 = emit_node(c, _PyJitB_mem_Load8(fmt, 0), _PyJIT_REP_I64,
                             _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef c1 = emit_node(c, _PyJitB_mem_Load8(fmt, 1), _PyJIT_REP_I64,
                             _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        _PyTraceExpand_GuardWith(
            c, emit_node(c, _PyJitB_arith_Eq(c1, zero_i), _PyJIT_REP_BOOL,
                         _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP),
            1, 0) < 0)
    {
        return -1;
    }
    _PyJitRef itemsize = emit_node(
        c, _PyJitB_obj_LoadField(mv, _PyJIT_NO_REF, _PyJIT_FIELD_MemoryView_itemsize, -1),
        _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        trace_emit_buf_fmt_guard(c, c0, itemsize, ch, alt_ch, width) < 0)
    {
        return -1;
    }
    _PyJitRef shape = emit_node(
        c, _PyJitB_obj_LoadField(mv, _PyJIT_NO_REF, _PyJIT_FIELD_MemoryView_shape, -1),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        _PyTraceExpand_GuardWith(
            c, emit_node(c, _PyJitB_arith_Ne(shape, zptr), _PyJIT_REP_BOOL,
                         _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP),
            1, 0) < 0)
    {
        return -1;
    }
    _PyJitRef strides = emit_node(
        c, _PyJitB_obj_LoadField(mv, _PyJIT_NO_REF, _PyJIT_FIELD_MemoryView_strides, -1),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        _PyTraceExpand_GuardWith(
            c, emit_node(c, _PyJitB_arith_Ne(strides, zptr), _PyJIT_REP_BOOL,
                         _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP),
            1, 0) < 0)
    {
        return -1;
    }
    _PyJitRef buf = emit_node(
        c, _PyJitB_obj_LoadField(mv, _PyJIT_NO_REF, _PyJIT_FIELD_MemoryView_buf, -1),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef is_int = emit_node(c, _PyJitB_val_BothInlineInt(key_v, key_v),
                                 _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                                 _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_int, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef i0 = emit_node(c, _PyJitB_val_IntIndex(key_v),
                             _PyJIT_REP_SIZE, _PyJIT_OWN_NONE,
                             _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef sh0 = emit_node(c, _PyJitB_mem_Load64(shape, 0),
                              _PyJIT_REP_SIZE, _PyJIT_OWN_NONE,
                              _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef norm = emit_node(c, _PyJitB_arith_FoldFromEnd(i0, sh0),
                               _PyJIT_REP_SIZE, _PyJIT_OWN_NONE,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef in_b = emit_node(c, _PyJitB_arith_LtU(norm, sh0),
                               _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, in_b, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef s0 = emit_node(c, _PyJitB_mem_Load64(strides, 0),
                             _PyJIT_REP_SIZE, _PyJIT_OWN_NONE,
                             _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef off = emit_node(c, _PyJitB_arith_Mul(norm, s0),
                              _PyJIT_REP_SIZE, _PyJIT_OWN_NONE,
                              _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef addr = emit_node(c, _PyJitB_obj_AddressAt(buf, off),
                               _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        trace_emit_buf_scalar_body(c, scalar_fmt, is_store,
                                   addr, val_v, out_res) < 0)
    {
        return -1;
    }
    return 1;
}

static int
trace_emit_buffer_1d_array(compiler *c, PyTypeObject *ltp, int scalar_fmt,
                           int is_store, _PyJitRef obj_v, _PyJitRef key_v,
                           _PyJitRef val_v, int dst, _PyJitRef *out_res)
{
    if (scalar_fmt == _PyJIT_BUF_FMT_ANY) {
        int is_const_arr = 0;
        scalar_fmt = trace_classify_const_array_fmt(c, obj_v, ltp, &is_const_arr);
        if (is_const_arr && scalar_fmt == _PyJIT_BUF_FMT_ANY) {
            /* Constant array with unsupported typecode (e.g. 'f'): fall back
             * directly to obj.BufferGet1D/Set1D without a doomed guard. */
            return 0;
        }
        if (scalar_fmt == _PyJIT_BUF_FMT_ANY) {
            JitInsSpan sp = _PyJitIR_Span(c->ir);
            _PyIRWord w0 = c->act.words[c->w.entry->word];
            int recv_slot = is_store ? (int)IR_A(w0) : (int)IR_B(w0);
            if (!is_store && dst >= 0 && span_dst_used_as_float(c, dst)) {
                scalar_fmt = _PyJIT_BUF_FMT_F64;
            }
            else if (is_store && val_v != _PyJIT_NO_REF &&
                     val_v < sp.n &&
                     (sp.ins[val_v].rep == _PyJIT_REP_F64 ||
                      _PyJitFacts_Decide(_PyTraceEmit_Facts(c->em),
                                         _PyJIT_FACT_INLINE_FLOAT, NULL,
                                         val_v, sp.n) == 1 ||
                      kind_of(c, val_v) == _PyJIT_KIND_FLOAT))
            {
                scalar_fmt = _PyJIT_BUF_FMT_F64;
            }
            else if (trace_log_array_slot_uses_float(c, recv_slot)) {
                scalar_fmt = _PyJIT_BUF_FMT_F64;
            }
            else if (!is_store && dst >= 0 && span_dst_used_as_int(c, dst)) {
                scalar_fmt = _PyJIT_BUF_FMT_I32;
            }
            else if (is_store && val_v != _PyJIT_NO_REF &&
                     val_v < sp.n &&
                     (_PyJitFacts_Decide(_PyTraceEmit_Facts(c->em),
                                         _PyJIT_FACT_INLINE_INT, NULL,
                                         val_v, sp.n) == 1 ||
                      kind_of(c, val_v) == _PyJIT_KIND_INT))
            {
                scalar_fmt = _PyJIT_BUF_FMT_I32;
            }
        }
    }
    uint32_t want_ver = FT_ATOMIC_LOAD_UINT32_RELAXED(ltp->tp_version_tag);
    if (want_ver == 0) {
        return 0;
    }
    char ch = 0, alt_ch = 0;
    uint8_t width = 0;
    if (!trace_buf_fmt_desc(scalar_fmt, &ch, &alt_ch, &width)) {
        return 0;
    }

    if (_PyTraceExpand_KindGuard(c, obj_v, _PyJIT_KIND_OBJECT,
                                 c->w.entry->word) < 0)
    {
        return -1;
    }
    _PyJitRef ao = emit_node(c, _PyJitB_val_AsObject(obj_v),
                             _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                             _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef tp = emit_node(
        c, _PyJitB_obj_LoadField(ao, _PyJIT_NO_REF, _PyJIT_FIELD_Object_type, -1),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef ver = emit_node(
        c, _PyJitB_obj_LoadField(tp, _PyJIT_NO_REF, _PyJIT_FIELD_Type_version, -1),
        _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    uint8_t vrep = _PyJitIR_Span(c->ir).ins[ver].rep;
    _PyJitRef tp_ok = emit_node(
        c, _PyJitB_arith_Eq(ver, konst(c, vrep, (int64_t)want_ver)),
        _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, tp_ok, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef descr = emit_node(
        c, _PyJitB_mem_Load64(ao, (int64_t)offsetof(trace_array_object, ob_descr)),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef tc0 = emit_node(c, _PyJitB_mem_Load8(descr, 0), _PyJIT_REP_I64,
                              _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef tc1 = emit_node(c, _PyJitB_mem_Load8(descr, 1), _PyJIT_REP_I64,
                              _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        _PyTraceExpand_GuardWith(
            c, emit_node(c, _PyJitB_arith_Eq(tc1, konst(c, _PyJIT_REP_I64, 0)),
                         _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                         _PyJIT_NO_REF, _PyJIT_NO_SNAP),
            1, 0) < 0)
    {
        return -1;
    }
    _PyJitRef isz = emit_node(
        c, _PyJitB_mem_Load32(descr, (int64_t)offsetof(trace_array_descr, itemsize)),
        _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || trace_emit_buf_fmt_guard(c, tc0, isz, ch, alt_ch, width) < 0) {
        return -1;
    }
    _PyJitRef is_int = emit_node(c, _PyJitB_val_BothInlineInt(key_v, key_v),
                                 _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                                 _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_int, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef i0 = emit_node(c, _PyJitB_val_IntIndex(key_v),
                             _PyJIT_REP_SIZE, _PyJIT_OWN_NONE,
                             _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef sz = emit_node(
        c, _PyJitB_mem_Load64(ao, (int64_t)offsetof(trace_array_object, ob_base.ob_size)),
        _PyJIT_REP_SIZE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef norm = emit_node(c, _PyJitB_arith_FoldFromEnd(i0, sz),
                               _PyJIT_REP_SIZE, _PyJIT_OWN_NONE,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef in_b = emit_node(c, _PyJitB_arith_LtU(norm, sz),
                               _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, in_b, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef items = emit_node(
        c, _PyJitB_mem_Load64(ao, (int64_t)offsetof(trace_array_object, ob_item)),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef off = (width == 1)
        ? norm
        : emit_node(c, _PyJitB_arith_Mul(norm, konst(c, _PyJIT_REP_SIZE, (int64_t)width)),
                    _PyJIT_REP_SIZE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef addr = emit_node(c, _PyJitB_obj_AddressAt(items, off),
                               _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) ||
        trace_emit_buf_scalar_body(c, scalar_fmt, is_store, addr, val_v, out_res) < 0)
    {
        return -1;
    }
    return 1;
}

/* Emit inline 1D typed buffer address computation with negative-index
 * normalization (arith.FoldFromEnd) and unsigned bounds check (arith.LtU)
 * for exact array.array, 1D memoryview, bytes, or bytearray.
 * Returns 1 if emitted, 0 if declined (caller falls back), -1 on fatal error. */
static int
trace_emit_buffer_1d_impl(compiler *c, PyTypeObject *ltp, int scalar_fmt,
                          int is_store, _PyJitRef obj_v, _PyJitRef key_v,
                          _PyJitRef val_v, int dst, _PyJitRef *out_res)
{
    if (ltp == &PyBytes_Type || ltp == &PyByteArray_Type) {
        return trace_emit_buffer_1d_bytes_like(c, ltp, is_store, obj_v, key_v,
                                               val_v, out_res);
    }
    if (ltp == &PyMemoryView_Type) {
        return trace_emit_buffer_1d_memoryview(c, scalar_fmt, is_store, obj_v,
                                               key_v, val_v, out_res);
    }
    if (!trace_is_exact_array_type(ltp)) {
        return 0;
    }
    return trace_emit_buffer_1d_array(c, ltp, scalar_fmt, is_store, obj_v,
                                      key_v, val_v, dst, out_res);
}

int
_PyTraceExpand_EmitBuffer1DGet(compiler *c, PyTypeObject *ltp, int scalar_fmt,
                               _PyJitRef obj_v, _PyJitRef key_v, int dst,
                               _PyJitRef *out_res)
{
    return trace_emit_buffer_1d_impl(c, ltp, scalar_fmt, 0, obj_v, key_v,
                                     _PyJIT_NO_REF, dst, out_res);
}

int
_PyTraceExpand_EmitBuffer1DSet(compiler *c, PyTypeObject *ltp, int scalar_fmt,
                               _PyJitRef obj_v, _PyJitRef key_v, _PyJitRef val_v)
{
    return trace_emit_buffer_1d_impl(c, ltp, scalar_fmt, 1, obj_v, key_v,
                                     val_v, -1, NULL);
}

static PyTypeObject *
span_logged_operand_type(compiler *c, int want_operand)
{
    for (int m = 0; m < c->w.entry->nfacts; m++) {
        const _PyTraceFact *f = &c->w.entry->facts[m];
        if ((int)f->operand != want_operand) {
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
try_inline_residual_buffer_getitem(compiler *c, _PyIRWord w0, int dst)
{
    if ((c->lp.side && c->w.k == 0) || c->w.knext != c->w.k + 1) {
        return 0;
    }
    PyTypeObject *ltp = NULL;
    PyTypeObject *rtp = NULL;
    uint32_t fb_idx = (uint32_t)IR_D(w0);
    if (fb_idx != IR_FB_SHARED) {
        const _PyFbHeader *fh = _PyIR_FbEntry(c->act.words, fb_idx);
        if (fh != NULL && fh->kind == FB_BINARY) {
            const _PyFbBinary *fb = (const _PyFbBinary *)fh;
            if (fb->lhs_version != 0) {
                ltp = _PyType_LookupByVersion(fb->lhs_version);
                if (ltp != NULL && ltp->tp_version_tag != fb->lhs_version) {
                    ltp = NULL;
                }
            }
            if (fb->rhs_version != 0) {
                rtp = _PyType_LookupByVersion(fb->rhs_version);
                if (rtp != NULL && rtp->tp_version_tag != fb->rhs_version) {
                    rtp = NULL;
                }
            }
        }
    }
    if (ltp == NULL) {
        ltp = span_logged_operand_type(c, 1);
    }
    if (rtp == NULL) {
        rtp = span_logged_operand_type(c, 2);
    }
    if (ltp == NULL || rtp == NULL) {
        return 0;
    }
    int is_bytes = (ltp == &PyBytes_Type && rtp == &PyLong_Type);
    int is_ba = (ltp == &PyByteArray_Type && rtp == &PyLong_Type);
    int is_mv_1d = (ltp == &PyMemoryView_Type && rtp == &PyLong_Type);
    int is_mv_2d = (ltp == &PyMemoryView_Type && rtp == &PyTuple_Type);
    int is_native_1d = (!is_bytes && !is_ba && !is_mv_1d && !is_mv_2d &&
                        rtp == &PyLong_Type &&
                        ltp->tp_version_tag != 0 &&
                        _PyType_IsNativeBufferLoadEligible(ltp));
    if (!is_bytes && !is_ba && !is_mv_1d && !is_mv_2d && !is_native_1d) {
        return 0;
    }

    int b_slot = (int)IR_B(w0);
    int c_slot = (int)IR_C(w0);
    _PyJitRef obj_v = _PyTraceState_ReadSlot(c, b_slot, 0);
    _PyJitRef key_v = _PyTraceState_ReadSlot(c, c_slot, 0);
    if (failed(c)) {
        return -1;
    }

    _PyJitRef res = _PyJIT_NO_REF;
    if (is_bytes || is_ba) {
        int r1d = _PyTraceExpand_EmitBuffer1DGet(
            c, ltp, _PyJIT_BUF_FMT_U8, obj_v, key_v, dst, &res);
        if (r1d <= 0 || failed(c)) {
            return r1d < 0 ? -1 : 0;
        }
    }
    else if (is_mv_1d) {
        int scalar_fmt = span_const_mv_fmt(c, obj_v);
        if (scalar_fmt == _PyJIT_BUF_FMT_ANY) {
            scalar_fmt = span_logged_mv_fmt(c);
        }
        if (scalar_fmt == _PyJIT_BUF_FMT_ANY && span_dst_used_as_float(c, dst)) {
            scalar_fmt = _PyJIT_BUF_FMT_F64;
        }
        if (scalar_fmt != _PyJIT_BUF_FMT_ANY) {
            int r1d = _PyTraceExpand_EmitBuffer1DGet(
                c, ltp, scalar_fmt, obj_v, key_v, dst, &res);
            if (r1d <= 0 || failed(c)) {
                return r1d < 0 ? -1 : 0;
            }
        }
        else {
            return 0;
        }
    }
    else if (is_mv_2d) {
        int scalar_fmt = span_const_mv_fmt(c, obj_v);
        if (scalar_fmt == _PyJIT_BUF_FMT_ANY) {
            scalar_fmt = span_logged_mv_fmt(c);
        }
        if (scalar_fmt == _PyJIT_BUF_FMT_ANY && span_dst_used_as_float(c, dst)) {
            scalar_fmt = _PyJIT_BUF_FMT_F64;
        }
        if (scalar_fmt != _PyJIT_BUF_FMT_ANY) {
            _PyJitEmitSink sink = {
                .ctx = c,
                .emit_op = span_sink_emit_op,
                .emit_const = span_sink_emit_const,
                .emit_guard = span_sink_emit_guard,
                .emit_checked_op = span_sink_emit_checked_op,
            };
            if (_PyJitIntrinsic_EmitBufferScalarGet(
                    &sink, _PyJIT_BUF_KIND_MEMVIEW_2D, scalar_fmt,
                    obj_v, key_v, -1, -1, -1, &res) < 0 || failed(c)) {
                return -1;
            }
        }
        else {
            return 0;
        }
    }
    if (is_native_1d) {
        int r1d = _PyTraceExpand_EmitBuffer1DGet(
            c, ltp, _PyJIT_BUF_FMT_ANY, obj_v, key_v, dst, &res);
        if (r1d < 0 || failed(c)) {
            return -1;
        }
        if (r1d == 0) {
            /* Guard exact receiver type/version before calling obj.BufferGet1D so
             * pure-C buffer subclasses overriding __getitem__ are never bypassed. */
            if (_PyTraceExpand_KindGuard(c, obj_v, _PyJIT_KIND_OBJECT,
                                         c->w.entry->word) < 0)
            {
                return -1;
            }
            _PyJitRef obj_p = emit_node(c, _PyJitB_val_AsObject(obj_v),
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
            _PyJitRef bargs[2] = { obj_v, key_v };
            res = emit(c, _PyJIT_OP_obj_BufferGet1D, _PyJIT_REP_WORD,
                       _PyJIT_OWN_OWNED, _PyJIT_NO_REF, _PyJIT_NO_SNAP,
                       0, 0, bargs, 2);
            if (failed(c)) {
                return -1;
            }
            pending_add(c, res);
            _PyJitRef ni = konst(c, _PyJIT_REP_WORD,
                                 (int64_t)_PyValue_Word(PyValue_NotImplemented));
            _PyJitRef ok = emit_node(c, _PyJitB_arith_Ne(res, ni),
                                     _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                                     _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
                return -1;
            }
        }
    }

    c->w.effect = 1;
    /* Retire spent temporary operands (key, then obj) BEFORE publishing dst
     * so operand finalizers see the old dst value, matching CPython. */
    _PyJitRef to_close[2];
    int nclose = 0;
    if (!(w0 & IR_F_LOCAL_C)) {
        if (take_temp_for_close(c, c_slot, to_close, &nclose, 2) < 0 ||
            close_owner_with_publish_cont(c, to_close[--nclose],
                                          ROP_HANDLER_GetItem_ListSlice, res) < 0)
        {
            return -1;
        }
    }
    if (!(w0 & IR_F_LOCAL_B) && b_slot != c_slot) {
        if (take_temp_for_close(c, b_slot, to_close, &nclose, 2) < 0 ||
            close_owner_with_publish_cont(c, to_close[--nclose],
                                          ROP_HANDLER_GetItem_ListSlice, res) < 0)
        {
            return -1;
        }
    }
    _PyJitRef old_dst;
    if (publish_dst_home(c, dst, res, &old_dst) < 0) {
        return -1;
    }
    c->w.published = 1;
    if (_PyTraceExpand_CloseOwner(c, old_dst) < 0) {
        return -1;
    }
    return failed(c) ? -1 : 1;
}
#endif

/* Emit the Call.Init type/version/heaptype/init-func guards required before
 * dispatching a residual Call.Init site via call.ResidualInit.  Writes the
 * callee slot count to *out_init_nslots on success. */
static int
emit_residual_init_guards(compiler *c, const _PyIRWord *head, _PyIRWord w0,
                          _PyJitRef fn_v, uint16_t *out_init_nslots)
{
    const _PyFbCall *fb = NULL;
    for (int j = 0; j < c->w.tpl->noperands; j++) {
        const _PyJitTplOperand *o = TPL_OPERAND(c->w.tpl, j);
        if (o->kind == _PyJIT_TPLOPD_FB) {
            uint32_t k = (uint32_t)field_bits(head, o->offset, o->bits);
            fb = (const _PyFbCall *)_PyIR_FbEntry(c->act.words, k);
            break;
        }
    }
    uint32_t want_type_ver =
        fb != NULL ? FT_ATOMIC_LOAD_UINT32_RELAXED(fb->type_version) : 0;
    uint32_t want_func_ver =
        fb != NULL ? FT_ATOMIC_LOAD_UINT32_RELAXED(fb->func_version) : 0;
    uint16_t init_nslots = fb != NULL ? fb->callee.nslots : 0;
    if (want_type_ver == 0 ||
        want_func_ver < FUNC_VERSION_FIRST_VALID ||
        init_nslots == 0 ||
        (w0 & IR_F_LOCAL_B) != 0)
    {
        return refuse(c, "Call.Init feedback entry is not ready for residual init");
    }
    if (!(w0 & IR_F_NO_SELF)) {
        _PyJitRef self_v = _PyTraceState_ReadSlot(
            c, _PyIR_CallOperand(head, 0), 0);
        _PyJitRef absent = emit_node(
            c, _PyJitB_arith_Eq(self_v, konst(c, _PyJIT_REP_WORD, 0)),
            _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, absent, 1, 0) < 0) {
            return -1;
        }
    }
    _PyJitRef present = emit_node(
        c, _PyJitB_val_Present(fn_v),
        _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, present, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef is_obj = emit_node(
        c, _PyJitB_val_IsObject(fn_v),
        _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_obj, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef cls_obj = emit_node(
        c, _PyJitB_val_AsObject(fn_v),
        _PyJIT_REP_PTR, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef cls_tp = emit_node(
        c, _PyJitB_obj_LoadField(cls_obj, _PyJIT_NO_REF,
                                 _PyJIT_FIELD_Object_type, -1),
        _PyJIT_REP_PTR, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef is_type = emit_node(
        c, _PyJitB_arith_Eq(
            cls_tp, konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type)),
        _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_type, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef tp_flags = emit_node(
        c, _PyJitB_obj_LoadField(cls_obj, _PyJIT_NO_REF,
                                 _PyJIT_FIELD_Type_flags, -1),
        _PyJIT_REP_I64, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef heap_bit = emit_node(
        c, _PyJitB_arith_And(
            tp_flags, konst(c, _PyJIT_REP_I64, (int64_t)Py_TPFLAGS_HEAPTYPE)),
        _PyJIT_REP_I64, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef is_heap = emit_node(
        c, _PyJitB_arith_Ne(heap_bit, konst(c, _PyJIT_REP_I64, 0)),
        _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_heap, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef tp_ver = emit_node(
        c, _PyJitB_obj_LoadField(cls_obj, _PyJIT_NO_REF,
                                 _PyJIT_FIELD_Type_version, -1),
        _PyJIT_REP_I64, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef ver_ok = emit_node(
        c, _PyJitB_arith_Eq(tp_ver, konst(c, _PyJIT_REP_I64, (int64_t)want_type_ver)),
        _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, ver_ok, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef init_fn = emit_node(
        c, _PyJitB_obj_LoadField(cls_obj, _PyJIT_NO_REF,
                                 _PyJIT_FIELD_HeapType_init, -1),
        _PyJIT_REP_PTR, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef has_init = emit_node(
        c, _PyJitB_arith_Ne(init_fn, konst(c, _PyJIT_REP_PTR, 0)),
        _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, has_init, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef fn_ver = emit_node(
        c, _PyJitB_obj_LoadField(init_fn, _PyJIT_NO_REF,
                                 _PyJIT_FIELD_Function_version, -1),
        _PyJIT_REP_I64, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef init_ok = emit_node(
        c, _PyJitB_arith_Eq(fn_ver, konst(c, _PyJIT_REP_I64, (int64_t)want_func_ver)),
        _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, init_ok, 1, 0) < 0) {
        return -1;
    }
    *out_init_nslots = init_nslots;
    return 0;
}

/* Materialize any pending virtual frames onto datastack_top and guard room
 * before BeforeCall flushes homes, so _PyRop_PushInit's unchecked push is in
 * bounds without clearing the verifier's flushed state before call.ResidualInit. */
static int
guard_residual_init_datastack(compiler *c, uint16_t init_nslots)
{
    if (_PyTraceVFrame_Materialize(c) < 0) {
        return -1;
    }
    int64_t need_bytes = (int64_t)((uint32_t)init_nslots + FRAME_SPECIALS_SIZE) *
                         (int64_t)sizeof(PyValue);
    _PyJitRef top = emit_node(
        c, _PyJitB_thread_Load(c->thread, _PyJIT_NO_REF,
                               _PyJIT_FIELD_Thread_datastack_top, -1),
        _PyJIT_REP_PTR, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef limit = emit_node(
        c, _PyJitB_thread_Load(c->thread, _PyJIT_NO_REF,
                               _PyJIT_FIELD_Thread_datastack_limit, -1),
        _PyJIT_REP_PTR, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef room = emit_node(
        c, _PyJitB_arith_Sub(limit, top),
        _PyJIT_REP_PTR, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef fits = emit_node(
        c, _PyJitB_arith_LtU(konst(c, _PyJIT_REP_PTR, need_bytes), room),
        _PyJIT_REP_BOOL, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, fits, 1, 0) < 0) {
        return -1;
    }
    return 0;
}

static int
close_residual_spent_temps(compiler *c, int family, int takes_call_temps,
                           const _PyIRWord *head, _PyIRWord w0,
                           int cont_handler, _PyJitRef z)
{
    _PyJitRef to_close[_PyJIT_MAX_ARGS * 4 + 3];
    int nclose = 0;
    int max_close = (int)Py_ARRAY_LENGTH(to_close) - 1;
    if (family == ROP_FAMILY_CallEx && !takes_call_temps) {
        int operands = _PyIR_CallSlotOperands(w0);
        int arg_slots[_PyJIT_MAX_ARGS * 4];
        int nargs_tmp = 0;
        for (int w = 1, left = operands; left > 0; w++, left -= IR_OPERANDS_PER_WORD) {
            _PyIRWord ops = head[w];
            uint64_t homes = ops >> 16;
            int count = Py_MIN(left, IR_OPERANDS_PER_WORD);
            for (int k = 0; k < count; k++, homes >>= 12) {
                int slot = (int)(homes & IR_FIELD_MAX);
                if (ops & (IR_F_LOCAL_A << k)) {
                    continue;
                }
                if (nargs_tmp >= (int)Py_ARRAY_LENGTH(arg_slots)) {
                    return refuse(c, "too many temporaries in residual op");
                }
                arg_slots[nargs_tmp++] = slot;
            }
        }
        for (int i = nargs_tmp; i-- > 0; ) {
            if (take_temp_for_close(c, arg_slots[i], to_close, &nclose, max_close) < 0 ||
                close_owner_with_publish_cont(c, to_close[--nclose], cont_handler, z) < 0)
            {
                return -1;
            }
        }
        int fn_slot = (int)IR_B(w0);
        if (!(w0 & IR_F_LOCAL_B)) {
            if (take_temp_for_close(c, fn_slot, to_close, &nclose, max_close) < 0 ||
                close_owner_with_publish_cont(c, to_close[--nclose], cont_handler, z) < 0)
            {
                return -1;
            }
        }
    }
    else if (family == ROP_FAMILY_GetAttr) {
        int obj_slot = (int)IR_B(w0);
        if (!(w0 & IR_F_LOCAL_B)) {
            if (take_temp_for_close(c, obj_slot, to_close, &nclose, max_close) < 0 ||
                close_owner_with_publish_cont(c, to_close[--nclose], cont_handler, z) < 0)
            {
                return -1;
            }
        }
    }
    else if (family == ROP_FAMILY_GetItem || family == ROP_FAMILY_Binary ||
             family == ROP_FAMILY_Add)
    {
        int b_slot = (int)IR_B(w0);
        int c_slot = (int)IR_C(w0);
        if (!(w0 & IR_F_LOCAL_C)) {
            if (take_temp_for_close(c, c_slot, to_close, &nclose, max_close) < 0 ||
                close_owner_with_publish_cont(c, to_close[--nclose], cont_handler, z) < 0)
            {
                return -1;
            }
        }
        if (!(w0 & IR_F_LOCAL_B) && b_slot != c_slot) {
            if (take_temp_for_close(c, b_slot, to_close, &nclose, max_close) < 0 ||
                close_owner_with_publish_cont(c, to_close[--nclose], cont_handler, z) < 0)
            {
                return -1;
            }
        }
    }
    return 0;
}

/* Expand a residual Call, CallKw, CallEx, GetAttr, GetItem, Binary, or Add
 * word cleanly in a trace.  For Call/CallKw/CallEx:
 *  - _PyTRACE_RESIDUAL_PYTHON guards call.PythonTarget == 1 and steals
 *    temporary operands into the child frame via call.ResidualPython{,Ex};
 *  - _PyTRACE_RESIDUAL_INIT guards Call.Init's class/init versions, absent
 *    self, and frame space and steals temporary arguments into __init__ via
 *    call.ResidualInit;
 *  - _PyTRACE_RESIDUAL_DEFAULT guards call.PythonTarget == 0 and retires
 *    temporaries after publishing dst. */
int
_PyTraceExpand_ResidualOp(compiler *c, int call_mode)
{
    int arm = c->w.entry->arm;
    int family = _PyRop_Arms[arm - ROP_FIRST_HANDLER].family;
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    _PyIRWord w0 = head[0];
    int dst = (int)IR_A(w0);
    c->w.effect = c->w.published = c->w.python = c->w.npending = c->w.nwrote = 0;

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (family == ROP_FAMILY_GetItem) {
        int inl = try_inline_residual_buffer_getitem(c, w0, dst);
        if (inl < 0) {
            return -1;
        }
        if (inl > 0) {
            return 0;
        }
    }
#endif

    /* Guard C stack room before entering a residual call */
    _PyJitRef ok = emit_node(c, _PyJitB_core_CStackOk(), _PyJIT_REP_BOOL, 0,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
        return -1;
    }

    int is_call_family = (family == ROP_FAMILY_Call ||
                          family == ROP_FAMILY_CallKw ||
                          family == ROP_FAMILY_CallEx);
    uint16_t init_nslots = 0;
    int row_op, cont_handler;
    _PyJitRef native_witness = _PyJIT_NO_REF;
    _PyJitRef args[5];
    int nargs = 0;
    if (is_call_family) {
        _PyJitRef fn_v = _PyTraceState_ReadSlot(c, (int)IR_B(w0), 0);
        if (failed(c)) {
            return -1;
        }
        if (call_mode == _PyTRACE_RESIDUAL_INIT) {
            if (emit_residual_init_guards(c, head, w0, fn_v, &init_nslots) < 0 ||
                guard_residual_init_datastack(c, init_nslots) < 0)
            {
                return -1;
            }
            row_op = _PyJIT_OP_call_ResidualInit;
        }
        else {
            _PyJitRef pt_args[4] = {
                c->thread,
                c->act.frame,
                fn_v,
                konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head),
            };
            if (failed(c) ||
                _PyTraceState_BeforeCall(c, _PyJIT_OP_call_PythonTarget, pt_args, 4) < 0)
            {
                return -1;
            }
            pt_args[1] = c->act.frame;
            _PyJitRef is_py = emit(c, _PyJIT_OP_call_PythonTarget, _PyJIT_REP_BOOL, 0,
                                   _PyJIT_NO_REF, _PyJIT_NO_SNAP, 0, 0, pt_args, 4);
            if (failed(c) ||
                _PyTraceExpand_GuardWith(c, is_py,
                                         call_mode == _PyTRACE_RESIDUAL_PYTHON ? 1 : 0, 0) < 0)
            {
                return -1;
            }
            native_witness = is_py;
            if (family == ROP_FAMILY_CallEx) {
                row_op = call_mode == _PyTRACE_RESIDUAL_PYTHON
                    ? _PyJIT_OP_call_ResidualPythonEx
                    : _PyJIT_OP_call_NativeExDirect;
            }
            else {
                row_op = _PyJIT_OP_call_ResidualPython;
            }
        }
        cont_handler = ROP_HANDLER_Call_BuiltinO;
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
    if (is_call_family) {
        args[1] = c->act.frame;
    }
    else {
        args[0] = c->act.frame;
    }
    uint16_t err_snap = _PyTraceState_SnapshotOf(c, _PyJIT_SNAP_RAISE, c->w.entry->word, 0);
    if (failed(c)) {
        return -1;
    }
    _PyJitRef z = emit(c, row_op, _PyJIT_REP_NONE, _PyJIT_OWN_OWNED,
                         _PyJIT_NO_REF, err_snap, 0, 0, args, nargs);
    if (failed(c)) {
        return -1;
    }
    if (_PyJit_Ops[row_op].nwitness > 0 && native_witness != _PyJIT_NO_REF &&
        _PyJitIR_Depend(c->ir, z, native_witness, 0) < 0)
    {
        return -1;
    }
    int takes_call_temps = _PyJitOp_TransfersCallHomes((uint16_t)row_op);
    if (takes_call_temps) {
        /* Residual Python calls moved/retired every temporary callable and
         * argument slot into the child frame before running the callee. */
        _PyTraceExpand_BinderTookOperands(c);
    }
    pending_add(c, z);
    c->w.effect = 1;
    if (after_python_publish_cont(c, cont_handler, z) < 0) {
        return -1;
    }
    /* Now undisturbed & no finalizers pending: close spent temporary operands
     * BEFORE publishing {dst = z} so operand finalizers see the old value of
     * dst (matching CPython and .rop publish-after-close order), then publish
     * dst and close old_dst. */
    if (close_residual_spent_temps(c, family, takes_call_temps, head, w0,
                                   cont_handler, z) < 0)
    {
        return -1;
    }
    _PyJitRef old_dst;
    if (publish_dst_home(c, dst, z, &old_dst) < 0) {
        return -1;
    }
    c->w.published = 1;
    if (_PyTraceExpand_CloseOwner(c, old_dst) < 0) {
        return -1;
    }
    return failed(c) ? -1 : 0;
}

/* ---- Inline polymorphic attribute & method expansion ---- */

/* Expand GetAttr.PolyShape[_TL], GetAttr.PolyInstance[_TL], and
 * GetMethod.PolyMethod[_TTL] directly into branchless polymorphic trace IR
 * from a compile-time snapshot of the site's poly table.  This avoids both
 * the out-of-line C helper call and the false virtual-frame escape caused by
 * passing %frame solely to locate frame->ir_words. */

static int
snapshot_poly_attr(compiler *c, _PyFbPolySnap *snap)
{
    const _PyTraceLogEntry *e = c->w.entry;
    _PyFbPolyKind kind = _PyFbPoly_KindOfArm(e->arm);
    if (kind == _PyFB_POLY_NONE || e->missed) {
        return 0;
    }
    const _PyIRWord *head = &c->act.words[e->word];
    if ((int)IR_HANDLER(head[0]) != e->arm) {
        return 0;
    }
    if (kind == _PyFB_POLY_METHOD) {
        int callable_slot = (int)IR_A(head[0]);
        int self_dst_slot = (int)IR_B(head[0]);
        int nslots = _PyFrame_NumSlotsForCodeObject(c->act.code);
        if (self_dst_slot >= nslots || callable_slot == self_dst_slot) {
            return 0;
        }
    }
    uint32_t fb_idx = kind == _PyFB_POLY_METHOD
                      ? (uint32_t)(head[1] & 0xffffu)
                      : (uint32_t)IR_D(head[0]);
    const _PyFbHeader *fh = _PyIR_FbEntry(c->act.words, fb_idx);
    if (fh == _PyIR_FbEntry(c->act.words, IR_FB_SHARED)) {
        return 0;
    }
    if (!_PyFbPoly_SnapshotFromWords(
            c->act.words, fh, kind,
            _PyFB_POLY_SNAP_CHECK_PAYLOAD | _PyFB_POLY_SNAP_BASIS_SIZE,
            snap))
    {
        return 0;
    }
    if (kind == _PyFB_POLY_METHOD && snap->all_values_layout < 0) {
        /* Mixed values_layout/NoDict receivers: fall back to template. */
        return 0;
    }
    return 1;
}

int
_PyTraceExpand_CanPolyAttr(compiler *c)
{
    _PyFbPolySnap snap;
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
    _PyFbPolySnap snap;
    if (!snapshot_poly_attr(c, &snap)) {
        return refuse(c, "poly attr feedback changed before expansion");
    }
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    _PyIRWord w0 = head[0];
    int obj_slot = snap.kind == _PyFB_POLY_METHOD ? (int)IR_C(w0) : (int)IR_B(w0);
    int obj_is_local = snap.kind == _PyFB_POLY_METHOD
                       ? ((w0 & IR_F_LOCAL_C) != 0)
                       : ((w0 & IR_F_LOCAL_B) != 0);

    c->w.effect = c->w.published = c->w.python = c->w.npending = c->w.nwrote = 0;

    _PyJitRef obj_v = _PyTraceState_ReadSlot(c, obj_slot, 0);
    if (failed(c) ||
        _PyTraceExpand_KindGuard(c, obj_v, _PyJIT_KIND_OBJECT,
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
    uint8_t vrep = _PyJitIR_Span(c->ir).ins[ver].rep;
    _PyJitRef match[FB_POLY_SIZE];
    _PyJitRef hit = _PyJIT_NO_REF;
    for (int i = 0; i < snap.count; i++) {
        match[i] = emit_node(
            c, _PyJitB_arith_Eq(ver, konst(c, vrep, (int64_t)snap.type_version[i])),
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

    if (snap.kind == _PyFB_POLY_METHOD) {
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
                c, _PyJitB_arith_Ne(valid, konst(c, _PyJitIR_Span(c->ir).ins[valid].rep, 0)),
                _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
                _PyJIT_NO_SNAP);
            if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
                return -1;
            }
        }
        _PyJitRef cached = emit_poly_select_word(
            c, match, hit, snap.class_value, snap.count, obj_v);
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
            if (!uncounted(c, obj_v) && _PyJitIR_Span(c->ir).ins[obj_v].own != _PyJIT_OWN_OWNED) {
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
    if (snap.kind == _PyFB_POLY_SHAPE) {
        _PyJitRef shape = emit_node(
            c, _PyJitB_obj_LoadField(iv, _PyJIT_NO_REF,
                                       _PyJIT_FIELD_InlineValues_shape, -1),
            _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
            _PyJIT_NO_SNAP);
        int64_t aux_vals[FB_POLY_SIZE];
        for (int i = 0; i < snap.count; i++) {
            aux_vals[i] = (int64_t)snap.aux[i];
        }
        _PyJitRef want_shape = emit_poly_select_i64(c, match, aux_vals, snap.count);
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
            c, _PyJitB_arith_Ne(valid, konst(c, _PyJitIR_Span(c->ir).ins[valid].rep, 0)),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
            _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, valid_ok, 1, 0) < 0) {
            return -1;
        }
    }
    int64_t offs[FB_POLY_SIZE];
    for (int i = 0; i < snap.count; i++) {
        offs[i] = (int64_t)snap.offset[i] - (int64_t)offsetof(PyDictValues, values);
    }
    _PyJitRef slot_off = emit_poly_select_i64(c, match, offs, snap.count);
    _PyJitRef slot_ptr = emit_node(
        c, _PyJitB_obj_AddressAt(o, slot_off),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef val = emit_node(
        c, _PyJitB_obj_LoadField(slot_ptr, _PyJIT_NO_REF,
                                   _PyJIT_FIELD_InlineValues_values, 0),
        _PyJIT_REP_WORD, _PyJIT_OWN_BORROWED, obj_v, _PyJIT_NO_SNAP);
    if (snap.kind == _PyFB_POLY_INSTANCE) {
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
    if (!obj_is_local) {
        _PyJitRef to_close[1];
        int nclose = 0;
        if (take_temp_for_close(c, obj_slot, to_close, &nclose, 1) < 0 ||
            close_owner_with_publish_cont(c, to_close[--nclose],
                                          ROP_HANDLER_GetAttr_GetSet, res) < 0)
        {
            return -1;
        }
    }
    _PyJitRef old_dst;
    if (publish_dst_home(c, dst, res, &old_dst) < 0) {
        return -1;
    }
    c->w.published = 1;
    if (_PyTraceExpand_CloseOwner(c, old_dst) < 0) {
        return -1;
    }
    return failed(c) ? -1 : 0;
}

/* Locate the obj.SlotStep CASES op inside ForIter.Slot's template so residual
 * ForIter.Generic shares its exhaustion/error continuation edges. */
static int
find_slot_step_op(const _PyJitTpl *t, int *block_out, int *op_out)
{
    if (t == NULL || !t->traceable) {
        return -1;
    }
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyJitTplBlock *b = TPL_BLOCK(t, bi);
        for (int oi = 0; oi < b->nops; oi++) {
            const _PyJitTplOp *op = TPL_OP(t, b->ops + oi);
            if (op->code == _PyJIT_TPL_CASES &&
                op->op == _PyJIT_OP_obj_SlotStep)
            {
                *block_out = bi;
                *op_out = oi;
                return 0;
            }
        }
    }
    return -1;
}

/* Expand a generic ForIter step on a non-generator, non-indexed object (e.g.
 * C iterators like itertools.permutations that lack tp_iternext_value) using
 * obj.SlotStep, sharing ForIter.Slot's ^Item/^Exhausted/^Failed continuations. */
int
_PyTraceExpand_ResidualForIter(compiler *c)
{
    const _PyJitTpl *slot_tpl = template_of(ROP_HANDLER_ForIter_Slot);
    int slot_block = -1, slot_op = -1;
    if (find_slot_step_op(slot_tpl, &slot_block, &slot_op) < 0) {
        return refuse(c, "ForIter.Slot has no obj.SlotStep op");
    }
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    _PyIRWord w0 = head[0];
    int item_slot = (int)IR_A(w0);
    int recv_slot = (int)IR_B(w0);
    int cur_slot = recv_slot + 1;
    c->w.effect = c->w.published = c->w.python = c->w.npending = c->w.nwrote = 0;

    _PyJitRef cur_v = _PyTraceState_ReadSlot(c, cur_slot, 0);
    if (failed(c)) {
        return -1;
    }
    _PyJitRef cur_vacant = emit_node(c, _PyJitB_val_CursorIsVacant(cur_v),
                                     _PyJIT_REP_BOOL, 0,
                                     _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, cur_vacant, 1, 0) < 0) {
        return -1;
    }
    _PyJitRef recv_v = _PyTraceState_ReadSlot(c, recv_slot, 0);
    if (failed(c) ||
        _PyTraceExpand_KindGuard(c, recv_v, _PyJIT_KIND_OBJECT,
                                 c->w.entry->word) < 0)
    {
        return -1;
    }
    _PyJitRef gen_args[1] = {recv_v};
    _PyJitRef is_gen = emit(c, _PyJIT_OP_obj_ExactGeneratorIter,
                            _PyJIT_REP_NONE, _PyJIT_OWN_NONE,
                            _PyJIT_NO_REF, _PyJIT_NO_SNAP, 0, 0, gen_args, 1);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_gen, 0, 0) < 0) {
        return -1;
    }
    _PyJitRef cstack_ok = emit_node(c, _PyJitB_core_CStackOk(),
                                    _PyJIT_REP_BOOL, 0,
                                    _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, cstack_ok, 1, 0) < 0) {
        return -1;
    }
    (void)_PyTraceState_ReadSlot(c, item_slot, 0);
    if (failed(c)) {
        return -1;
    }

    _PyJitRef args[3] = {c->thread, c->act.frame, recv_v};
    if (_PyTraceState_BeforeCall(c, _PyJIT_OP_obj_SlotStep, args, 3) < 0) {
        return -1;
    }
    args[1] = c->act.frame;

    uint16_t ret_snap = _PyTraceState_SnapshotOf(c, _PyJIT_SNAP_AT,
                                                 c->w.entry->word, 0);
    if (failed(c)) {
        return -1;
    }
    _PyTraceCont ret_cont = {
        .handler = (uint16_t)ROP_HANDLER_ForIter_Slot,
        .block = (uint16_t)slot_block,
        .op = (uint16_t)slot_op,
        .start = _PyTRACE_CONT_RETURNED,
        .ncase = 0,
        .payload = _PyJIT_NO_REF,
        .out = _PyJIT_NO_REF,
    };
    if (_PyJitIR_Continue(c->ir, ret_snap, &ret_cont, NULL, 0) < 0) {
        return refuse(c, "no memory");
    }
    _PyJitRef iv = emit(c, _PyJIT_OP_obj_SlotStep, _PyJIT_REP_NONE,
                        _PyJIT_OWN_OWNED, _PyJIT_NO_REF, ret_snap, 0, 0,
                        args, 3);
    if (failed(c)) {
        return -1;
    }
    pending_add(c, iv);
    c->w.effect = 1;

    uint16_t case_snap = _PyTraceState_SnapshotOf(c, _PyJIT_SNAP_AT,
                                                  c->w.entry->word, 0);
    if (failed(c)) {
        return -1;
    }
    _PyTraceCont case_cont = {
        .handler = (uint16_t)ROP_HANDLER_ForIter_Slot,
        .block = (uint16_t)slot_block,
        .op = (uint16_t)slot_op,
        .start = _PyTRACE_CONT_CASE,
        .ncase = 0,
        .payload = iv,
        .out = _PyJIT_NO_REF,
    };
    if (_PyJitIR_Continue(c->ir, case_snap, &case_cont, NULL, 0) < 0) {
        return refuse(c, "no memory");
    }
    if (_PyTraceExpand_GuardFinalizersEmpty(c, case_snap) < 0) {
        return -1;
    }
    c->w.python = 1;
    if (_PyTraceState_AfterPython(c, case_snap) < 0) {
        return -1;
    }

    _PyJitRef old_item;
    if (publish_dst_home(c, item_slot, iv, &old_item) < 0) {
        return -1;
    }
    c->w.published = 1;
    if (_PyTraceExpand_CloseOwner(c, old_item) < 0) {
        return -1;
    }
    return failed(c) ? -1 : 0;
}

#endif
