/*
 * Top-level Method JIT compilation driver (_PyMethodJit_Compile), diversion
 * and unit-teardown entry points, OSR site tracking, and runtime support
 * helpers called from Method JIT generated code.
 *
 * Orchestrates planning (plan.c), CFG/EBB expansion (expand.c), optimization
 * passes (passes/pass.c), and native code generation (codegen.c) for a
 * _PyCodeExec unit, while keeping watched-dict invalidation cells, live exec
 * tracking, and direct call-site rel32 patches consistent across unit
 * supersession and interpreter shutdown.
 */

#include "Python.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_list.h"            // PyList_AppendValue, PyList_SET_VALUE
#include "pycore_dict.h"
#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_DrainPending(), _PyValue_XCloseDraining()
#include "pycore_genobject.h"     // _PyMethodJit_MaterializeCoro()
#include "pycore_instruments.h"   // _PyIR_ObserveSwitchBranch()
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_jit.h"
#include "jit_log.h"
#include "pycore_jit_memory.h"
#include "jit_method.h"
#include "pycore_methodobject.h"
#include "pycore_pyerrors.h"
#include "pycore_pystate.h"
#include "pycore_rop_externs_call.h"
#include "pycore_rop_externs_ops.h"
#include "pycore_rop_metadata.h"
#include "pycore_tstate.h"
#include "pycore_tuple.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "pycore_ceval_jit.h"
#include "jit_intrinsic_emit.h"
#include "internal.h"

/* ---- Runtime helpers called from method-JIT generated code ---- */

PyValue
_PyMethodJit_BoxTuple2(PyThreadState *Py_UNUSED(tstate),
                       PyValue v0, PyValue v1)
{
    PyObject *t = PyTuple_New(2);
    if (t == NULL) {
        PyValue_CLOSE(v0);
        PyValue_CLOSE(v1);
        return PyValue_NULL;
    }
    PyTuple_SET_VALUE(t, 0, v0);
    PyTuple_SET_VALUE(t, 1, v1);
    return PyValue_PrepareOwned(t);
}

static int
mj_materialize_active_viters(_PyInterpreterFrame *frame,
                             const _PyJitUnit *unit, uint32_t viter_mask)
{
    if (viter_mask == 0u || unit == NULL || unit->method_meta == NULL) {
        return 0;
    }
    const MJUnitMeta *meta = (const MJUnitMeta *)unit->method_meta;
    if (meta->viters == NULL || meta->nviters == 0) {
        return 0;
    }
    PyValue *slots = _PyFrame_Slots(frame);
    while (viter_mask != 0u) {
        uint32_t vid = (uint32_t)__builtin_ctz(viter_mask);
        viter_mask &= viter_mask - 1u;
        if (vid < meta->nviters &&
            _PyMethodRuntime_MaterializeViter(slots, &meta->viters[vid]) < 0)
        {
            return -1;
        }
    }
    return 0;
}

int
_PyMethodJit_FastDrain(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       const _PyIRWord *resume_pc, const _PyJitUnit *unit,
                       uint32_t viter_mask)
{
    _PyInstr *resume_mut = (_PyInstr *)(uintptr_t)resume_pc;
    int switched = (frame->return_pc == &_PyEval_SwitchWord);
    if (switched) {
        _PyEval_SwitchDrop(tstate, frame);
    }
    frame->return_pc = resume_mut;
    if (_Py_eval_breaker_bit_is_set(tstate, _PY_FINALIZERS_PENDING_BIT)) {
        _PyJit_DrainFinalizers(tstate);
    }
    if (frame->return_pc == &_PyEval_SwitchWord) {
        _PyEval_SwitchDrop(tstate, frame);
        frame->return_pc = resume_mut;
        switched = 1;
    }
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    if (_Py_eval_breaker_bit_is_set(tstate, _PY_EVAL_LOOP_SWITCH_BIT)) {
        if (impl->eval_activation != NULL) {
            impl->eval_activation->switch_pending = 0;
        }
        int keep_bit = (impl->eval_switches.count != 0) ||
                       (impl->eval_activation != NULL &&
                        impl->eval_activation->previous != NULL &&
                        impl->eval_activation->previous->switch_pending);
        for (_PyInterpreterFrame *p = frame->previous;
             p != NULL && p->owner != FRAME_OWNED_BY_INTERPRETER && !keep_bit;
             p = p->previous)
        {
            if (p->return_pc == &_PyEval_SwitchWord) {
                keep_bit = 1;
                break;
            }
        }
        if (!keep_bit) {
            _Py_unset_eval_breaker_bit(tstate, _PY_EVAL_LOOP_SWITCH_BIT);
        }
    }
    const _PyCodeExec *exec = _PyFrame_Exec(frame);
    int observe = _PyObserver_FenceRequired(tstate, frame);
    int exiting = (observe || switched || exec->jit_entries == NULL);
    if (exiting && viter_mask != 0u) {
        /* Materialize active virtual iterators before leaving compiled code
         * for either the observing or standard interpreter, while preserving
         * frame->instr_ptr so LINE/BRANCH events see the closing word. */
        _PyInstr *saved_ip = frame->instr_ptr;
        if (mj_materialize_active_viters(frame, unit, viter_mask) < 0) {
            frame->instr_ptr = resume_mut;
            return 3;
        }
        frame->instr_ptr = saved_ip;
    }
    if (observe || switched) {
        if (observe) {
            _PyInstr *site = frame->instr_ptr;
            _PyInstr *next = resume_mut;
            if (site >= frame->ir_words && site < frame->ir_words + exec->nwords) {
                int taken = (next != site + _PyIR_WordLength(*site));
                _PyIRObserverResult br = _PyIR_ObserveSwitchBranch(
                    tstate, frame, site, next, taken);
                if (br.status < 0 && impl->eval_activation != NULL) {
                    impl->eval_activation->exit_next = br.next;
                    impl->eval_activation->exit_entry = 0;
                }
                else if (br.status > 0 && impl->eval_activation != NULL) {
                    frame->return_pc = br.next;
                    impl->eval_activation->switch_pending = 2;
                }
            }
        }
        return 2;
    }
    if (exec->jit_entries == NULL) {
        return 1;
    }
    return 0;
}

void
_PyMethodJit_TakeCallArgs(_PyInterpreterFrame *caller, _PyInterpreterFrame *child,
                          const _PyIRWord *head, int64_t dst_off, int64_t first,
                          int64_t count)
{
    PyValue *cslots = _PyFrame_Slots(caller);
    PyValue *dslots = _PyFrame_Slots(child);
    for (int64_t i = 0; i < count; i++) {
        int idx = (int)(first + i);
        _PyIRWord ops = head[1 + idx / IR_OPERANDS_PER_WORD];
        int k = idx % IR_OPERANDS_PER_WORD;
        int local = (ops & (IR_F_LOCAL_A << k)) != 0;
        int slot = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
        PyValue v = cslots[slot];
        if (local) {
            v = PyValue_XDUP(v);
        }
        else {
            cslots[slot] = PyValue_NULL;
        }
        dslots[dst_off + i] = v;
    }
}

void
_PyMethodJit_SpendArgs(_PyInterpreterFrame *frame, const _PyIRWord *head,
                       int64_t kept_slot)
{
    PyValue *slots = _PyFrame_Slots(frame);
    const PyValue *kept = kept_slot < 0 ? NULL : &slots[kept_slot];
    int operands = _PyIR_CallSlotOperands(head[0]);
    PyValue owners[operands + 1];
    int taken = 0;
    for (int w = 1, left = operands; left > 0;
         w++, left -= IR_OPERANDS_PER_WORD)
    {
        _PyIRWord ops = head[w];
        uint64_t homes = ops >> 16;
        int count = Py_MIN(left, IR_OPERANDS_PER_WORD);
        for (int k = 0; k < count; k++, homes >>= 12) {
            PyValue *home = &slots[homes & IR_FIELD_MAX];
            if (home != kept && !(ops & (IR_F_LOCAL_A << k))) {
                owners[taken++] = _PyFrame_TakeHome(frame, home);
            }
        }
    }
    while (taken > 0) {
        _PyValue_XCloseDraining(owners[--taken]);
    }
}

static _PyInterpreterFrame *
materialize_one_frame(PyThreadState *tstate, _PyInterpreterFrame *caller,
                      const _PyCodeExec *callee_exec, uint32_t call_w,
                      uint32_t ret_w, uint16_t return_slot, uint8_t flags,
                      uint32_t origin_cw, uint32_t resume_cw,
                      uint32_t raise_entry, uint64_t *vframe)
{
    _PyInterpreterFrame *child;
    if (flags & MJ_MAT_F_SYNC_CORO) {
        child = _PyMethodJit_MaterializeCoro(
            tstate, caller, callee_exec, call_w,
            (flags & MJ_MAT_F_FN_OWNED) != 0,
            (flags & MJ_MAT_F_BOUND_OWNED) != 0,
            (flags & MJ_MAT_F_RAISE) != 0,
            0,
            resume_cw, raise_entry, vframe);
        if (child == NULL) {
            return NULL;
        }
    }
    else {
        PyValue func_val = _PyValue_FromTransferWord(vframe[0]);
        if (!(flags & MJ_MAT_F_FN_OWNED)) {
            func_val = PyValue_DUP(func_val);
        }
        if (flags & MJ_MAT_F_BOUND_OWNED) {
            PyValue bound_val = _PyValue_FromTransferWord(vframe[1]);
            PyValue_XCLOSE(bound_val);
        }

        assert(_PyThreadState_HasFrameSpace(
            tstate, _PyFrame_NumSlotsForCodeObject(callee_exec->code)));
        child = _PyFrame_Materialize(
            tstate, caller, func_val, callee_exec);
        caller->instr_ptr = caller->ir_words + call_w;
        int use_completion = (flags & MJ_MAT_F_IS_INIT) != 0;
        if (use_completion) {
            typedef int (*_PyRopCompletionFn)(
                PyThreadState *, _PyInterpreterFrame *, _PyIRWord *, PyValue);
            extern const _PyRopCompletionFn _PyRop_Completions[];
            _PyIRWord cword = FT_ATOMIC_LOAD_UINT64_RELAXED(caller->ir_words[call_w]);
            int ch = IR_HANDLER(cword);
            if (ch < ROP_FIRST_HANDLER ||
                _PyRop_Completions[ch - ROP_FIRST_HANDLER] == NULL)
            {
                /* Pre-completion fallback (e.g. GetAttr.Property before its
                 * completion arm is merged): retire caller's kept non-local
                 * receiver home directly and return to ret_w. */
                if ((cword & IR_F_LOCAL_B) == 0) {
                    PyValue *pslots = _PyFrame_Slots(caller);
                    PyValue_XCLOSE(_PyFrame_TakeHome(caller, &pslots[IR_B(cword)]));
                }
                use_completion = 0;
            }
            else if ((_PyIR_HandlerFamily[ch] == IR_FAMILY_Binary ||
                      _PyIR_HandlerFamily[ch] == IR_FAMILY_Add) &&
                     (cword & (IR_F_LOCAL_B | IR_F_LOCAL_C)) != 0)
            {
                PyValue *pslots = _PyFrame_Slots(caller);
                _PyRop_SaveBinaryOperands(
                    tstate, caller, caller->ir_words + call_w,
                    PyValue_Borrow(pslots[IR_B(cword)]),
                    PyValue_Borrow(pslots[IR_C(cword)]));
            }
        }
        caller->return_slot = use_completion
            ? (uint16_t)_PyFrame_DiscardSlot(caller)
            : return_slot;
        caller->return_pc = use_completion
            ? IR_COMPLETE_HEAD
            : (caller->ir_words + ret_w);

        int nslots = _PyFrame_NumSlotsForCodeObject(callee_exec->code);
        int cfirst = (int)callee_exec->const_first;
        int cend = cfirst + (int)callee_exec->nconst;
        PyValue *cslots = _PyFrame_Slots(child);
        for (int s = 0; s < nslots; s++) {
            if (s >= cfirst && s < cend) {
                continue;
            }
            if (!PyValue_IsNull(cslots[s])) {
                /* _PyFrame_Materialize() -> _PyFrame_CopyFreeVars() XDUP'd each
                 * closure cell into cslots[], while vframe[2 + s] already holds
                 * the inlined frame's own reference (or NULL if already closed
                 * on return).  child->f_funcobj->func_closure keeps each cell
                 * alive (rc >= 2), so closing the duplicate cannot deallocate. */
                PyValue_CLOSE(cslots[s]);
            }
            cslots[s] = _PyValue_FromTransferWord(vframe[2 + s]);
        }
        child->instr_ptr = child->ir_words + resume_cw;
        tstate->current_frame = child;

        if (flags & MJ_MAT_F_RAISE) {
            _PyEvalActivation *act = ((_PyThreadStateImpl *)tstate)->eval_activation;
            act->exit_next = child->ir_words + resume_cw;
            act->exit_entry = raise_entry;
        }
    }
    if (flags & MJ_MAT_F_DRAIN) {
        _PyInstr *resume_pc = child->ir_words + resume_cw;
        if (!(flags & MJ_MAT_F_RAISE)) {
            assert(origin_cw < callee_exec->nwords);
            child->instr_ptr = child->ir_words + origin_cw;
            child->return_pc = resume_pc;
        }
        _PyFinalizerQueue_DrainPending(tstate);
        if (!(flags & MJ_MAT_F_RAISE)) {
            if (child->return_pc == &_PyEval_SwitchWord) {
                _PyEval_SwitchDrop(tstate, child);
            }
            child->return_pc = resume_pc;
            if ((flags & MJ_MAT_F_MISS) ||
                !_PyObserver_FenceRequired(tstate, child))
            {
                child->instr_ptr = resume_pc;
            }
        }
    }
    return child;
}

static void
mat_close_draining_at(PyThreadState *tstate, _PyInterpreterFrame *child,
                      uint32_t origin_cw, uint32_t resume_cw, PyValue val)
{
    if (PyValue_IsNull(val)) {
        return;
    }
    _PyInstr *resume_pc = child->ir_words + resume_cw;
    child->instr_ptr = child->ir_words + origin_cw;
    child->return_pc = resume_pc;
    _PyValue_XCloseDraining(val);
    if (child->return_pc == &_PyEval_SwitchWord) {
        _PyEval_SwitchDrop(tstate, child);
    }
    child->return_pc = resume_pc;
    if (!_PyObserver_FenceRequired(tstate, child)) {
        child->instr_ptr = resume_pc;
    }
}

static void
mat_discard_vframe(const _PyCodeExec *exec, uint8_t flags, uint64_t *vframe)
{
    if (flags & MJ_MAT_F_FN_OWNED) {
        PyValue_XCLOSE(_PyValue_FromTransferWord(vframe[0]));
    }
    if (flags & MJ_MAT_F_BOUND_OWNED) {
        PyValue_XCLOSE(_PyValue_FromTransferWord(vframe[1]));
    }
    int nslots = _PyFrame_NumSlotsForCodeObject(exec->code);
    int cfirst = (int)exec->const_first;
    int cend = cfirst + (int)exec->nconst;
    for (int s = 0; s < nslots; s++) {
        if (s >= cfirst && s < cend) {
            continue;
        }
        PyValue_XCLOSE(_PyValue_FromTransferWord(vframe[2 + s]));
    }
}

static void
mat_discard_chain_tail(PyThreadState *tstate, const MJMatChain *ch,
                       uint64_t *vframe, int discard_inner)
{
    PyObject *saved_exc = _PyErr_GetRaisedException(tstate);
    if (discard_inner) {
        mat_discard_vframe(ch->inner_exec, ch->inner_flags,
                           vframe + ch->inner_vframe_off);
    }
    for (uint8_t ci = 0; ci < ch->npost_closes; ci++) {
        PyValue_XCLOSE(_PyValue_FromTransferWord(vframe[ch->post_close_off[ci]]));
    }
    if (ch->has_pub) {
        PyValue_XCLOSE(_PyValue_FromTransferWord(vframe[ch->pub_val_off]));
    }
    _PyFinalizerQueue_DrainPending(tstate);
    if (saved_exc != NULL) {
        _PyErr_SetRaisedException(tstate, saved_exc);
    }
}

_PyInterpreterFrame *
_PyMethodJit_MaterializeInlined(PyThreadState *tstate,
                                _PyInterpreterFrame *caller,
                                const _PyCodeExec *callee_exec,
                                uint64_t packed_meta,
                                uint64_t packed_resume,
                                uint64_t *vframe)
{
    uint32_t call_w = (uint32_t)(packed_meta & 0xFFFFFu);
    uint32_t ret_w = (uint32_t)((packed_meta >> 20) & 0xFFFFFu);
    uint16_t return_slot = (uint16_t)((packed_meta >> 40) & 0xFFFFu);
    uint8_t flags = (uint8_t)(packed_meta >> 56);
    uint32_t resume_cw = (uint32_t)(packed_resume & 0xFFFFFFFFu);
    uint32_t packed_hi = (uint32_t)(packed_resume >> 32);
    uint32_t origin_cw = (flags & MJ_MAT_F_RAISE) ? resume_cw : packed_hi;
    uint32_t raise_entry = (flags & MJ_MAT_F_RAISE) ? packed_hi : 0;

    if (flags & MJ_MAT_F_CHAIN) {
        const MJMatChain *ch = (const MJMatChain *)(const void *)callee_exec;
        _PyInterpreterFrame *parent = caller;
        if (ch->outer_exec != NULL) {
            parent = materialize_one_frame(
                tstate, caller, ch->outer_exec, ch->outer_call_w, ch->outer_ret_w,
                ch->outer_return_slot, ch->outer_flags, ch->inner_call_w,
                ch->inner_call_w, 0, vframe);
            if (parent == NULL) {
                mat_discard_chain_tail(tstate, ch, vframe, 1);
                return NULL;
            }
        }
        uint8_t inner_fl = (uint8_t)(ch->inner_flags |
            (flags & (MJ_MAT_F_RAISE | MJ_MAT_F_DRAIN | MJ_MAT_F_MISS)));
        _PyInterpreterFrame *child = materialize_one_frame(
            tstate, parent, ch->inner_exec, ch->inner_call_w, ch->inner_ret_w,
            ch->inner_return_slot, inner_fl, origin_cw, resume_cw, raise_entry,
            vframe + ch->inner_vframe_off);
        if (child == NULL) {
            mat_discard_chain_tail(tstate, ch, vframe, 0);
            return NULL;
        }
        for (uint8_t ci = 0; ci < ch->npost_closes; ci++) {
            PyValue cv = _PyValue_FromTransferWord(vframe[ch->post_close_off[ci]]);
            mat_close_draining_at(tstate, child, origin_cw, resume_cw, cv);
        }
        if (ch->has_pub) {
            /* Pre-publish operand finalizers have drained while child->slots
             * still held the pre-op dst value. Publish the computed owned
             * result, close old dst, and drain any resulting finalizers. */
            PyValue res = _PyValue_FromTransferWord(vframe[ch->pub_val_off]);
            PyValue *cslots = _PyFrame_Slots(child);
            PyValue old_dst = cslots[ch->pub_dst_slot];
            cslots[ch->pub_dst_slot] = res;
            mat_close_draining_at(tstate, child, origin_cw, resume_cw, old_dst);
        }
        return child;
    }
    return materialize_one_frame(
        tstate, caller, callee_exec, call_w, ret_w, return_slot, flags,
        origin_cw, resume_cw, raise_entry, vframe);
}

PyObject *
_PyMethodJit_AllocInit(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyTypeObject *tp, const _PyIRWord *head)
{
    (void)tstate;
    PyObject *self_o = PyType_GenericAlloc(tp, 0);
    if (self_o == NULL) {
        if (head != NULL) {
            _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(head[0]);
            PyValue *slots = _PyFrame_Slots(frame);
            PyValue *home = &slots[IR_B(word)];
            PyValue class_owner = *home;
            *home = PyValue_NULL;
            _PyEval_rop_call_retire_operands(frame, head);
            *home = class_owner;
        }
        return NULL;
    }
    return self_o;
}

/* ---- Per-interpreter watched-dict invalidation registry ---- */

#define MJ_GLOBAL_WATCH_BUCKETS 256

typedef struct MJWatchedDict {
    PyObject *dict;                     /* borrowed while watched */
    struct _PyMJGlobalWatchState *ws;
    struct MJWatchedDict *next;         /* hash bucket chain */
    MJDictCell *cells;                  /* doubly-linked list of live cells */
} MJWatchedDict;

typedef struct MJLiveExecNode {
    const _PyCodeExec *exec;
    struct MJLiveExecNode *next;
} MJLiveExecNode;

struct _PyMJGlobalWatchState {
    MJWatchedDict *buckets[MJ_GLOBAL_WATCH_BUCKETS];
    MJLiveExecNode *live_execs[MJ_GLOBAL_WATCH_BUCKETS];
    /* Reusable Method-JIT compiler scratch zone bounded by _PyTRACE_ZONE_RETAIN
     * across compiles via _PyJitZone_Reset().  Owned by the interpreter and
     * freed in _PyMethodJit_FiniInterpreter(). */
    _PyJitZone scratch_zone;
    uint8_t scratch_checked_out;
};

static inline size_t
mj_ptr_bucket(const void *p)
{
    uintptr_t u = (uintptr_t)p;
    return (size_t)(((u >> 4) ^ (u >> 13)) & (MJ_GLOBAL_WATCH_BUCKETS - 1));
}

static struct _PyMJGlobalWatchState *
mj_ensure_watch_state(PyInterpreterState *interp)
{
    struct _PyMJGlobalWatchState *ws = interp->ceval.mj_globals;
    if (ws == NULL) {
        ws = PyMem_RawCalloc(1, sizeof(*ws));
        if (ws != NULL) {
            interp->ceval.mj_globals = ws;
        }
    }
    return ws;
}

void
_PyMethodJit_TrackLiveExec(PyInterpreterState *interp, const _PyCodeExec *exec)
{
    if (interp == NULL || exec == NULL) {
        return;
    }
    int is_main = _Py_IsMainInterpreter(interp);
    if (is_main && exec->jit_live_tracked) {
        return;
    }
    struct _PyMJGlobalWatchState *ws = mj_ensure_watch_state(interp);
    if (ws == NULL) {
        return;
    }
    size_t h = mj_ptr_bucket(exec);
    for (MJLiveExecNode *n = ws->live_execs[h]; n != NULL; n = n->next) {
        if (n->exec == exec) {
            if (is_main) {
                ((_PyCodeExec *)(uintptr_t)exec)->jit_live_tracked = 1;
            }
            return;
        }
    }
    MJLiveExecNode *node = PyMem_RawMalloc(sizeof(*node));
    if (node == NULL) {
        return;
    }
    node->exec = exec;
    node->next = ws->live_execs[h];
    ws->live_execs[h] = node;
    if (is_main) {
        ((_PyCodeExec *)(uintptr_t)exec)->jit_live_tracked = 1;
    }
}

void
_PyMethodJit_UntrackLiveExec(PyInterpreterState *interp, const _PyCodeExec *exec)
{
    if (interp == NULL || exec == NULL) {
        return;
    }
    int is_main = _Py_IsMainInterpreter(interp);
    if (is_main) {
        if (!exec->jit_live_tracked) {
            return;
        }
        ((_PyCodeExec *)(uintptr_t)exec)->jit_live_tracked = 0;
    }
    struct _PyMJGlobalWatchState *ws = interp->ceval.mj_globals;
    if (ws == NULL) {
        return;
    }
    size_t h = mj_ptr_bucket(exec);
    MJLiveExecNode **link = &ws->live_execs[h];
    while (*link != NULL) {
        if ((*link)->exec == exec) {
            MJLiveExecNode *dead = *link;
            *link = dead->next;
            PyMem_RawFree(dead);
            return;
        }
        link = &(*link)->next;
    }
}

int
_PyMethodJit_IsLiveExec(PyInterpreterState *interp, const _PyCodeExec *exec)
{
    if (interp == NULL || exec == NULL) {
        return 0;
    }
    struct _PyMJGlobalWatchState *ws = interp->ceval.mj_globals;
    if (ws == NULL) {
        return 0;
    }
    size_t h = mj_ptr_bucket(exec);
    for (MJLiveExecNode *n = ws->live_execs[h]; n != NULL; n = n->next) {
        if (n->exec == exec) {
            return 1;
        }
    }
    return 0;
}

static void
mj_remove_watched_dict(MJWatchedDict *wd, int unwatch)
{
    struct _PyMJGlobalWatchState *ws = wd->ws;
    size_t h = mj_ptr_bucket(wd->dict);
    MJWatchedDict **link = &ws->buckets[h];
    while (*link != NULL) {
        if (*link == wd) {
            *link = wd->next;
            break;
        }
        link = &(*link)->next;
    }
    if (unwatch) {
        (void)PyDict_Unwatch(GLOBALS_WATCHER_ID, wd->dict);
    }
    PyMem_RawFree(wd);
}

static void
mj_unlink_cell(MJDictCell *cell, int unwatch_if_empty)
{
    MJWatchedDict *wd = cell->watched;
    if (wd == NULL) {
        return;
    }
    if (cell->prev != NULL) {
        cell->prev->next = cell->next;
    }
    else {
        wd->cells = cell->next;
    }
    if (cell->next != NULL) {
        cell->next->prev = cell->prev;
    }
    cell->watched = NULL;
    cell->prev = NULL;
    cell->next = NULL;
    if (unwatch_if_empty && wd->cells == NULL) {
        mj_remove_watched_dict(wd, 1);
    }
}

static inline int
mj_cell_matches_hash(const MJDictCell *cell, Py_hash_t hash)
{
    for (uint32_t i = 0; i < cell->nhashes; i++) {
        if (cell->hashes[i] == hash) {
            return 1;
        }
    }
    return 0;
}

int
_PyMethodJit_DictCellAddKey(MJDictCell *cell, Py_hash_t hash)
{
    for (uint32_t i = 0; i < cell->nhashes; i++) {
        if (cell->hashes[i] == hash) {
            return 0;
        }
    }
    if (cell->nhashes == cell->cap) {
        uint32_t new_cap = cell->cap * 2;
        Py_hash_t *buf = PyMem_RawMalloc((size_t)new_cap * sizeof(Py_hash_t));
        if (buf == NULL) {
            return -1;
        }
        memcpy(buf, cell->hashes, (size_t)cell->nhashes * sizeof(Py_hash_t));
        if (cell->hashes != cell->inline_hashes) {
            PyMem_RawFree(cell->hashes);
        }
        cell->hashes = buf;
        cell->cap = new_cap;
    }
    cell->hashes[cell->nhashes++] = hash;
    return 0;
}

void
_PyMethodJit_ReleaseDictCell(MJDictCell *cell)
{
    if (cell == NULL) {
        return;
    }
    mj_unlink_cell(cell, 1);
    if (cell->hashes != NULL && cell->hashes != cell->inline_hashes) {
        PyMem_RawFree(cell->hashes);
    }
    PyMem_RawFree(cell);
}

static int
mj_globals_dict_watcher(PyDict_WatchEvent event, PyObject *dict,
                        PyValueBorrow key,
                        PyValueBorrow Py_UNUSED(new_value))
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    struct _PyMJGlobalWatchState *ws = interp->ceval.mj_globals;
    if (ws == NULL) {
        return 0;
    }
    size_t h = mj_ptr_bucket(dict);
    MJWatchedDict *wd = ws->buckets[h];
    while (wd != NULL && wd->dict != dict) {
        wd = wd->next;
    }
    if (wd == NULL) {
        return 0;
    }

    int match_all = 1;
    Py_hash_t khash = -1;
    if (event == PyDict_EVENT_ADDED ||
        event == PyDict_EVENT_MODIFIED ||
        event == PyDict_EVENT_DELETED)
    {
        if (PyValue_IsObject(key)) {
            PyObject *kobj = PyValue_AsKnownObjectBorrow(key);
            if (PyUnicode_CheckExact(kobj)) {
                Py_hash_t h = PyUnstable_Unicode_GET_CACHED_HASH(kobj);
                if (h != -1) {
                    khash = h;
                    match_all = 0;
                }
            }
        }
    }

    if (match_all) {
        MJDictCell *cell = wd->cells;
        wd->cells = NULL;
        while (cell != NULL) {
            MJDictCell *next = cell->next;
            FT_ATOMIC_STORE_UINT8_RELAXED(cell->valid, 0);
            cell->watched = NULL;
            cell->prev = NULL;
            cell->next = NULL;
            cell = next;
        }
        mj_remove_watched_dict(wd, event != PyDict_EVENT_DEALLOCATED);
        return 0;
    }

    MJDictCell *cell = wd->cells;
    while (cell != NULL) {
        MJDictCell *next = cell->next;
        if (mj_cell_matches_hash(cell, khash)) {
            FT_ATOMIC_STORE_UINT8_RELAXED(cell->valid, 0);
            mj_unlink_cell(cell, 0);
        }
        cell = next;
    }
    if (wd->cells == NULL) {
        mj_remove_watched_dict(wd, 1);
    }
    return 0;
}

MJDictCell *
_PyMethodJit_AcquireDictCell(PyInterpreterState *interp, PyObject *dict)
{
    if (dict == NULL || !PyDict_CheckExact(dict)) {
        return NULL;
    }
    struct _PyMJGlobalWatchState *ws = mj_ensure_watch_state(interp);
    if (ws == NULL) {
        return NULL;
    }
    if (interp->dict_state.watchers[GLOBALS_WATCHER_ID] == NULL) {
        FT_ATOMIC_STORE_PTR_RELEASE(
            interp->dict_state.watchers[GLOBALS_WATCHER_ID],
            mj_globals_dict_watcher);
    }
    else if (interp->dict_state.watchers[GLOBALS_WATCHER_ID] !=
             mj_globals_dict_watcher) {
        return NULL;
    }
    size_t h = mj_ptr_bucket(dict);
    MJWatchedDict *wd = ws->buckets[h];
    while (wd != NULL && wd->dict != dict) {
        wd = wd->next;
    }
    int created_wd = 0;
    if (wd == NULL) {
        wd = PyMem_RawMalloc(sizeof(*wd));
        if (wd == NULL) {
            return NULL;
        }
        wd->dict = dict;
        wd->ws = ws;
        wd->cells = NULL;
        wd->next = ws->buckets[h];
        ws->buckets[h] = wd;
        if (PyDict_Watch(GLOBALS_WATCHER_ID, dict) < 0) {
            PyErr_Clear();
            ws->buckets[h] = wd->next;
            PyMem_RawFree(wd);
            return NULL;
        }
        created_wd = 1;
    }
    MJDictCell *cell = PyMem_RawMalloc(sizeof(*cell));
    if (cell == NULL) {
        if (created_wd) {
            mj_remove_watched_dict(wd, 1);
        }
        return NULL;
    }
    cell->valid = 1;
    cell->nhashes = 0;
    cell->cap = MJ_DICT_CELL_INLINE_HASHES;
    cell->hashes = cell->inline_hashes;
    cell->watched = wd;
    cell->prev = NULL;
    cell->next = wd->cells;
    if (wd->cells != NULL) {
        wd->cells->prev = cell;
    }
    wd->cells = cell;
    return cell;
}

void
_PyMethodJit_FiniInterpreter(PyInterpreterState *interp)
{
    if (interp->dict_state.watchers[GLOBALS_WATCHER_ID] == mj_globals_dict_watcher) {
        FT_ATOMIC_STORE_PTR_RELEASE(
            interp->dict_state.watchers[GLOBALS_WATCHER_ID], NULL);
    }
    struct _PyMJGlobalWatchState *ws = interp->ceval.mj_globals;
    if (ws != NULL) {
        interp->ceval.mj_globals = NULL;
        for (size_t i = 0; i < MJ_GLOBAL_WATCH_BUCKETS; i++) {
            MJWatchedDict *wd = ws->buckets[i];
            while (wd != NULL) {
                MJWatchedDict *next_wd = wd->next;
                MJDictCell *cell = wd->cells;
                while (cell != NULL) {
                    MJDictCell *next_cell = cell->next;
                    FT_ATOMIC_STORE_UINT8_RELAXED(cell->valid, 0);
                    cell->watched = NULL;
                    cell->prev = NULL;
                    cell->next = NULL;
                    cell = next_cell;
                }
                PyMem_RawFree(wd);
                wd = next_wd;
            }
            MJLiveExecNode *ln = ws->live_execs[i];
            int is_main = _Py_IsMainInterpreter(interp);
            while (ln != NULL) {
                MJLiveExecNode *next_ln = ln->next;
                if (is_main && ln->exec != NULL) {
                    ((_PyCodeExec *)(uintptr_t)ln->exec)->jit_live_tracked = 0;
                }
                PyMem_RawFree(ln);
                ln = next_ln;
            }
        }
        assert(!ws->scratch_checked_out);
        _PyJitZone_Fini(&ws->scratch_zone);
        PyMem_RawFree(ws);
    }
    _PyJitPolicy_FiniInterpreter(interp);
    if (_Py_IsMainInterpreter(interp)) {
        _PyMethodTarget_FiniSharedDealloc();
    }
}

/* ---- Monomorphic direct-call site patching lifecycle ---- */

const void *
_PyMethodJit_CallSiteTarget(const _PyCodeExec *exec, uint8_t kind)
{
    if (exec == NULL) {
        return NULL;
    }
    switch ((MJCallPatchKind)kind) {
        case MJ_CALL_PATCH_FAST1:
            return _PyMethodTarget_DirectCallTarget(exec->jit_fast_entry);
        case MJ_CALL_PATCH_FAST2:
            return _PyMethodTarget_DirectCallTarget(exec->jit_fast_entry_tuple2);
        case MJ_CALL_PATCH_LEAF:
            return _PyMethodTarget_DirectCallTarget(exec->jit_leaf_entry);
        case MJ_CALL_PATCH_LEAF_PURE:
            return exec->jit_leaf_pure
                ? _PyMethodTarget_DirectCallTarget(exec->jit_leaf_entry)
                : NULL;
        default:
            return NULL;
    }
}

void
_PyMethodJit_AttachCallSites(_PyJitUnit *unit, const _PyCodeExec *self_exec,
                             int pre_patched)
{
    MJUnitMeta *meta = (MJUnitMeta *)unit->method_meta;
    if (meta == NULL || meta->call_sites == NULL || meta->ncall_sites == 0) {
        return;
    }
    int need_hot = 0, need_cold = 0;
    for (uint32_t i = 0; i < meta->ncall_sites; i++) {
        MJCallPatchSite *s = &meta->call_sites[i];
        _PyCodeExec *callee = s->callee;
        if (callee == NULL) {
            continue;
        }
        s->prev = NULL;
        s->next = callee->jit_call_sites;
        if (callee->jit_call_sites != NULL) {
            callee->jit_call_sites->prev = s;
        }
        callee->jit_call_sites = s;
        s->linked = 1;
        if (!pre_patched && callee != self_exec &&
            _PyMethodJit_CallSiteTarget(callee, s->kind) != NULL)
        {
            if (unit->code.start != NULL &&
                s->call_at >= unit->code.start &&
                s->call_at < unit->code.start + unit->code.size) {
                need_hot = 1;
            }
            else if (unit->cold_code.start != NULL &&
                     s->call_at >= unit->cold_code.start &&
                     s->call_at < unit->cold_code.start + unit->cold_code.size) {
                need_cold = 1;
            }
        }
    }
    if (need_hot && _PyJitMemory_Unseal(&unit->code) == 0) {
        for (uint32_t i = 0; i < meta->ncall_sites; i++) {
            MJCallPatchSite *s = &meta->call_sites[i];
            if (s->callee == NULL || s->callee == self_exec) {
                continue;
            }
            if (s->call_at >= unit->code.start &&
                s->call_at < unit->code.start + unit->code.size) {
                const void *tgt = _PyMethodJit_CallSiteTarget(s->callee, s->kind);
                if (tgt != NULL) {
                    (void)_PyMethodTarget_PatchDirectCallUnsealed(s->call_at, tgt);
                }
            }
        }
        if (_PyJitMemory_Seal(&unit->code) < 0) {
            Py_FatalError("method JIT: call-site attach cannot seal hot code");
        }
    }
    if (need_cold && _PyJitMemory_Unseal(&unit->cold_code) == 0) {
        for (uint32_t i = 0; i < meta->ncall_sites; i++) {
            MJCallPatchSite *s = &meta->call_sites[i];
            if (s->callee == NULL || s->callee == self_exec) {
                continue;
            }
            if (s->call_at >= unit->cold_code.start &&
                s->call_at < unit->cold_code.start + unit->cold_code.size) {
                const void *tgt = _PyMethodJit_CallSiteTarget(s->callee, s->kind);
                if (tgt != NULL) {
                    (void)_PyMethodTarget_PatchDirectCallUnsealed(s->call_at, tgt);
                }
            }
        }
        if (_PyJitMemory_Seal(&unit->cold_code) < 0) {
            Py_FatalError("method JIT: call-site attach cannot seal cold code");
        }
    }
}

void
_PyMethodJit_SyncCallSites(_PyCodeExec *exec)
{
    if (exec == NULL) {
        return;
    }
    for (MJCallPatchSite *s = exec->jit_call_sites; s != NULL; s = s->next) {
        const void *tgt = _PyMethodJit_CallSiteTarget(exec, s->kind);
        const void *dest = (tgt != NULL) ? tgt : s->fallback;
        if (_PyMethodTarget_PatchDirectCall(s->call_at, dest) < 0) {
            (void)_PyMethodTarget_PatchDirectCall(s->call_at, s->fallback);
        }
    }
}

void
_PyMethodJit_DetachCallSites(_PyCodeExec *exec)
{
    if (exec == NULL) {
        return;
    }
    MJCallPatchSite *s = exec->jit_call_sites;
    exec->jit_call_sites = NULL;
    while (s != NULL) {
        MJCallPatchSite *next = s->next;
        if (s->call_at != NULL && s->fallback != NULL) {
            (void)_PyMethodTarget_PatchDirectCall(s->call_at, s->fallback);
        }
        s->callee = NULL;
        s->prev = NULL;
        s->next = NULL;
        s->linked = 0;
        s = next;
    }
}

void
_PyMethodJit_UnlinkCallSites(_PyJitUnit *unit)
{
    if (unit == NULL) {
        return;
    }
    MJUnitMeta *meta = (MJUnitMeta *)unit->method_meta;
    if (meta == NULL || meta->call_sites == NULL) {
        return;
    }
    for (uint32_t i = 0; i < meta->ncall_sites; i++) {
        MJCallPatchSite *s = &meta->call_sites[i];
        if (s->linked && s->callee != NULL) {
            if (s->prev != NULL) {
                s->prev->next = s->next;
            }
            else if (s->callee->jit_call_sites == s) {
                s->callee->jit_call_sites = s->next;
            }
            if (s->next != NULL) {
                s->next->prev = s->prev;
            }
        }
        s->callee = NULL;
        s->prev = NULL;
        s->next = NULL;
        s->linked = 0;
    }
    PyMem_RawFree(meta->call_sites);
    meta->call_sites = NULL;
    meta->ncall_sites = 0;
}

/* ---- Diversion and metadata lifecycle ---- */

static inline int
mj_ptr_in_unit_code(const _PyJitUnit *unit, const void *ptr)
{
    const uint8_t *p = (const uint8_t *)ptr;
    return (unit->code.start != NULL &&
            p >= unit->code.start &&
            p < unit->code.start + unit->code.size) ||
           (unit->cold_code.start != NULL &&
            p >= unit->cold_code.start &&
            p < unit->cold_code.start + unit->cold_code.size);
}

int
_PyMethodJit_DivertWord(_PyJitUnit *unit, uint32_t i)
{
    assert(i < unit->nwords);
    if (unit->arms[i] == 0) {
        return 0;
    }
    if (unit->rejoin_bits != NULL) {
        unit->rejoin_bits[i >> 6] &= ~((uint64_t)1 << (i & 63));
    }
    if (i == 0 || unit->fast_entry_tuple2 != NULL || unit->leaf_entry != NULL) {
        if (i == 0) {
            unit->fast_entry = NULL;
        }
        unit->fast_entry_tuple2 = NULL;
        unit->leaf_entry = NULL;
        unit->leaf_pure = 0;
        _PyCodeExec *exec = (_PyCodeExec *)(uintptr_t)unit->words - 1;
        if (exec->jit_unit == unit) {
            if (i == 0) {
                exec->jit_entry0 = NULL;
                exec->jit_fast_entry = NULL;
            }
            exec->jit_fast_entry_tuple2 = NULL;
            exec->jit_leaf_entry = NULL;
            exec->jit_leaf_pure = 0;
            _PyMethodJit_SyncCallSites(exec);
        }
    }
    if (i == 0 && unit->entry0_saved != NULL) {
        ((const void **)(uintptr_t)unit->entries)[0] = unit->entry0_saved;
        unit->entry0_saved = NULL;
    }
    const MJUnitMeta *meta = (const MJUnitMeta *)unit->method_meta;
    const void *entry = unit->entries[i];
    if (mj_ptr_in_unit_code(unit, entry) &&
        (meta == NULL || entry != meta->shared_interpret_stub))
    {
        if (_PyJitTarget_DivertEntry((void *)(uintptr_t)entry,
                                     (const void *)_PyEval_JitDiverted) < 0) {
            Py_FatalError("method JIT: external entry cannot be diverted");
        }
    }
    else {
        /* Pruned/shared interpret entry: update the mutable table entry
         * atomically so sibling pruned words are unaffected. */
        _Py_atomic_store_ptr_release(
            (void **)(uintptr_t)&unit->entries[i],
            (void *)(uintptr_t)_PyEval_JitDiverted);
    }
    if (meta != NULL && meta->body_gate_off[i] != UINT32_MAX) {
        assert(meta->divert_stub_off[i] != UINT32_MAX);
        if (unit->rejoin_bits != NULL && meta->gate_word != NULL &&
            meta->gate_word[i] < unit->nwords) {
            uint32_t gw = meta->gate_word[i];
            unit->rejoin_bits[gw >> 6] &= ~((uint64_t)1 << (gw & 63));
            if (gw == 0 && unit->words != NULL) {
                _PyCodeExec *exec = (_PyCodeExec *)(uintptr_t)unit->words - 1;
                if (exec->jit_unit == unit) {
                    exec->jit_entry0 = NULL;
                }
            }
        }
        uint8_t *gate = _PyJitAsm_ResolveOffset(
            meta->body_gate_off[i], unit->hot_bytes,
            unit->code.start, unit->cold_code.start);
        const void *stub = _PyJitAsm_ResolveOffset(
            meta->divert_stub_off[i], unit->hot_bytes,
            unit->code.start, unit->cold_code.start);
        if (_PyJitTarget_DivertGate(gate, stub) < 0) {
            Py_FatalError("method JIT: internal body gate cannot be diverted");
        }
        return 1;
    }
    return 0;
}

void
_PyMethodJit_DivertAll(_PyJitUnit *unit)
{
    if (unit->entry0_saved != NULL) {
        if (unit->entries != NULL && unit->nwords > 0) {
            ((const void **)(uintptr_t)unit->entries)[0] = unit->entry0_saved;
        }
        unit->entry0_saved = NULL;
    }
    unit->fast_entry = NULL;
    unit->fast_entry_tuple2 = NULL;
    unit->leaf_entry = NULL;
    unit->leaf_pure = 0;
    if (unit->words != NULL) {
        _PyCodeExec *exec = (_PyCodeExec *)(uintptr_t)unit->words - 1;
        if (exec->jit_unit == unit) {
            exec->jit_entry0 = NULL;
            exec->jit_fast_entry = NULL;
            exec->jit_fast_entry_tuple2 = NULL;
            exec->jit_leaf_entry = NULL;
            exec->jit_leaf_pure = 0;
            _PyMethodJit_SyncCallSites(exec);
        }
    }
    if (unit->rejoin_bits != NULL) {
        memset(unit->rejoin_bits, 0,
               (((size_t)unit->nwords + 63u) / 64u) * sizeof(uint64_t));
    }
    if (unit->code.start != NULL && _PyJitMemory_Unseal(&unit->code) < 0) {
        Py_FatalError("method JIT: superseded unit cannot be unsealed");
    }
    if (unit->cold_code.start != NULL && _PyJitMemory_Unseal(&unit->cold_code) < 0) {
        Py_FatalError("method JIT: superseded unit cannot be unsealed");
    }
    const MJUnitMeta *meta = (const MJUnitMeta *)unit->method_meta;
    for (uint32_t i = 0; i < unit->nwords; i++) {
        if (unit->arms[i] == 0) {
            continue;
        }
        const void *entry = unit->entries[i];
        if (mj_ptr_in_unit_code(unit, entry) &&
            (meta == NULL || entry != meta->shared_interpret_stub))
        {
            if (_PyJitTarget_DivertEntryUnsealed((void *)(uintptr_t)entry,
                                                 (const void *)_PyEval_JitDiverted) < 0) {
                Py_FatalError("method JIT: external entry cannot be diverted");
            }
        }
        else {
            _Py_atomic_store_ptr_release(
                (void **)(uintptr_t)&unit->entries[i],
                (void *)(uintptr_t)_PyEval_JitDiverted);
        }
        if (meta != NULL && meta->body_gate_off[i] != UINT32_MAX) {
            uint8_t *gate = _PyJitAsm_ResolveOffset(
                meta->body_gate_off[i], unit->hot_bytes,
                unit->code.start, unit->cold_code.start);
            const void *stub = _PyJitAsm_ResolveOffset(
                meta->divert_stub_off[i], unit->hot_bytes,
                unit->code.start, unit->cold_code.start);
            if (_PyJitTarget_DivertGateUnsealed(gate, stub) < 0) {
                Py_FatalError("method JIT: internal body gate cannot be diverted");
            }
        }
    }
    if (unit->cold_code.start != NULL && _PyJitMemory_Seal(&unit->cold_code) < 0) {
        Py_FatalError("method JIT: superseded unit cannot be sealed");
    }
    if (unit->code.start != NULL && _PyJitMemory_Seal(&unit->code) < 0) {
        Py_FatalError("method JIT: superseded unit cannot be sealed");
    }
}

static void
mj_free_mat_chains(MJMatChain *ch)
{
    while (ch != NULL) {
        MJMatChain *next = ch->next;
        PyMem_RawFree(ch);
        ch = next;
    }
}

void
_PyMethodJit_FreeUnit(_PyJitUnit *unit)
{
    if (unit->rejoin_bits != NULL && unit->rejoin_bits != &unit->rejoin_inline) {
        PyMem_RawFree(unit->rejoin_bits);
    }
    unit->rejoin_bits = NULL;
    MJUnitMeta *meta = (MJUnitMeta *)unit->method_meta;
    if (meta != NULL) {
        _PyMethodJit_UnlinkCallSites(unit);
        _PyMethodJit_ReleaseDictCell(meta->globals_cell);
        _PyMethodJit_ReleaseDictCell(meta->builtins_cell);
        mj_free_mat_chains(meta->mat_chains);
        PyMem_RawFree(meta->body_gate_off);
        PyMem_RawFree(meta->divert_stub_off);
        PyMem_RawFree(meta->gate_word);
        PyMem_RawFree(meta->viters);
        if (meta->annot != NULL) {
            PyMem_RawFree(meta->annot->blocks);
            _PyJitAnnot_Free(meta->annot->shared);
            PyMem_RawFree(meta->annot);
        }
        PyMem_RawFree(meta);
        unit->method_meta = NULL;
    }
}

static const char *
mj_block_role_name(uint8_t role)
{
    switch (role) {
        case MJ_BLK_ROLE_PROLOGUE:    return "prologue";
        case MJ_BLK_ROLE_LOOP_HEADER: return "loop_header";
        case MJ_BLK_ROLE_LOOP_BODY:   return "loop_body";
        case MJ_BLK_ROLE_LOOP_LATCH:  return "loop_latch";
        case MJ_BLK_ROLE_GUARD_EXIT:  return "guard_exit";
        case MJ_BLK_ROLE_COLD_DEOPT:  return "cold_deopt";
        case MJ_BLK_ROLE_EPILOGUE:    return "epilogue";
        default:                      return "body";
    }
}

static const char *
mj_span_role_name(uint8_t role)
{
    switch ((JitSpanRole)role) {
        case JIT_SPAN_FRAME_SYNC:    return "frame_sync";
        case JIT_SPAN_TEMPLATE_SLOT: return "template_slot";
        case JIT_SPAN_SPILL:
        case JIT_SPAN_RELOAD:        return "alloc_spill";
        case JIT_SPAN_FIELD:         return "data_access";
        case JIT_SPAN_CALL:
        case JIT_SPAN_COLD_CLOSE:
        case JIT_SPAN_RC:            return "abi_call";
        case JIT_SPAN_GUARD:
        case JIT_SPAN_PROLOGUE:
        case JIT_SPAN_EPILOGUE:
        case JIT_SPAN_LOOP_EDGE:
        case JIT_SPAN_EXIT_STUB:
        case JIT_SPAN_EDGE_COPY:
        case JIT_SPAN_MATERIALIZE:
        case JIT_SPAN_TRAMPOLINE:    return "control";
        default:                     return "alu";
    }
}

static void
mj_annot_block_pc_range(const JitUnitAnnot *sua, uint32_t bid, uint8_t is_cold,
                        int32_t *out_start, int32_t *out_end)
{
    int32_t lo = -1;
    int32_t hi = -1;
    if (sua != NULL && sua->locs != NULL) {
        for (uint32_t i = 0; i < sua->nspans; i++) {
            const JitAsmSpan *sa = &sua->spans[i];
            if (sa->bid != (int32_t)bid || sa->is_cold != is_cold) {
                continue;
            }
            JitLocId cur = sa->loc;
            for (int depth = 0;
                 depth < 64 && cur != JIT_LOC_NONE && cur < sua->nlocs;
                 depth++)
            {
                const JitAnnotLoc *al = &sua->locs[cur];
                if (al->code == 0 && al->cw != JIT_LOC_NO_CW) {
                    int32_t cw = (int32_t)al->cw;
                    if (lo < 0 || cw < lo) {
                        lo = cw;
                    }
                    if (hi < 0 || cw + 1 > hi) {
                        hi = cw + 1;
                    }
                    break;
                }
                if (al->parent >= cur) {
                    break;
                }
                cur = al->parent;
            }
        }
    }
    *out_start = lo;
    *out_end = hi;
}

static int
mj_annot_append_note(PyObject *list, const char *note)
{
    PyObject *s = PyUnicode_FromString(note);
    if (s == NULL) {
        return -1;
    }
    int rc = PyList_AppendValue(list, PyValue_FromObjectBorrow(s));
    Py_DECREF(s);
    return rc;
}

PyObject *
_PyMethodJit_UnitAnnotations(const _PyJitUnit *unit)
{
    if (unit == NULL || unit->method_meta == NULL) {
        Py_RETURN_NONE;
    }
    const MJUnitMeta *meta = (const MJUnitMeta *)unit->method_meta;
    const MJUnitAnnot *ua = meta->annot;
    if (ua == NULL) {
        Py_RETURN_NONE;
    }

    const JitUnitAnnot *sua = ua->shared;
    if (sua == NULL) {
        Py_RETURN_NONE;
    }

    PyObject *shared_dict = _PyJitAnnot_ToPyDict(
        sua, (uintptr_t)unit->code.start, (uintptr_t)unit->cold_code.start);
    if (shared_dict == NULL) {
        return NULL;
    }
    PyValue spans_val = PyValue_NULL;
    int got_spans = PyDict_GetValueString(shared_dict, "spans", &spans_val);
    Py_DECREF(shared_dict);
    if (got_spans < 0) {
        return NULL;
    }
    PyObject *spans = NULL;
    if (got_spans > 0) {
        spans = PyValue_AsObject(spans_val);
        PyValue_CLOSE(spans_val);
    }
    if (spans == NULL || !PyList_Check(spans) ||
        (uint32_t)PyList_GET_SIZE(spans) != sua->nspans)
    {
        Py_XDECREF(spans);
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_RuntimeError, "invalid shared annotation payload");
        }
        return NULL;
    }

    for (uint32_t i = 0; i < sua->nspans; i++) {
        PyValue sv = PyList_GetValue(spans, (Py_ssize_t)i);
        PyObject *sdict = NULL;
        if (!PyValue_IsNull(sv)) {
            sdict = PyValue_AsObject(sv);
            PyValue_CLOSE(sv);
        }
        if (sdict == NULL) {
            Py_DECREF(spans);
            return NULL;
        }
        const JitAsmSpan *sa = &sua->spans[i];
        PyObject *shared_role = PyUnicode_FromString(_PyJitAnnot_RoleName(sa->role));
        PyObject *compat_role = PyUnicode_FromString(mj_span_role_name(sa->role));
        int rc = -1;
        if (shared_role != NULL && compat_role != NULL) {
            PyValue sr_v = PyValue_PrepareOwned(shared_role);
            PyValue cr_v = PyValue_PrepareOwned(compat_role);
            rc = (PyDict_SetValueString(sdict, "shared_role", sr_v) == 0 &&
                  PyDict_SetValueString(sdict, "role", cr_v) == 0) ? 0 : -1;
            PyValue_CLOSE(sr_v);
            PyValue_CLOSE(cr_v);
        }
        else {
            Py_XDECREF(shared_role);
            Py_XDECREF(compat_role);
        }
        Py_DECREF(sdict);
        if (rc < 0) {
            Py_DECREF(spans);
            return NULL;
        }
    }

    PyObject *blocks = PyList_New((Py_ssize_t)ua->nblocks);
    PyObject *pinned = PyList_New((Py_ssize_t)ua->npinned);
    if (blocks == NULL || pinned == NULL) {
        Py_XDECREF(blocks);
        Py_DECREF(spans);
        Py_XDECREF(pinned);
        return NULL;
    }

    for (uint8_t p = 0; p < ua->npinned; p++) {
        PyObject *v = PyLong_FromUnsignedLong(ua->pinned_slots[p]);
        if (v == NULL) {
            goto fail;
        }
        PyList_SET_VALUE(pinned, p, PyValue_PrepareOwned(v));
    }

    for (uint32_t i = 0; i < ua->nblocks; i++) {
        const MJBlockAnnot *ba = &ua->blocks[i];
        PyObject *notes = PyList_New(0);
        if (notes == NULL) {
            goto fail;
        }
        static const struct { uint32_t bit; const char *label; } note_map[] = {
            { MJ_ANNOT_F_MV2D_HOISTED,      "hoisted 2D memoryview bounds" },
            { MJ_ANNOT_F_FIXED_KEY_DICT,    "inline fixed-key dict alloc" },
            { MJ_ANNOT_F_INT_DICT_PROBE,    "4-byte int dict probe" },
            { MJ_ANNOT_F_EDGE_CARRY,        "edge register carry" },
            { MJ_ANNOT_F_FRAME_WB,          "frame writeback (wb_mask)" },
            { MJ_ANNOT_F_UNBOXED_F64,       "unboxed f64 arithmetic" },
            { MJ_ANNOT_F_BOUNDS_GUARD,      "bounds guard" },
            { MJ_ANNOT_F_PEA_SUNK,          "PEA sunk allocation" },
            { MJ_ANNOT_F_DEAD_STORE_ELIDED, "dead frame store elided" },
            { MJ_ANNOT_F_SUNK_TEMP_COPY,    "sunk temp copy" },
            { MJ_ANNOT_F_CONST_SHIFT_DIV,   "const power-of-2 shift/div" },
            { MJ_ANNOT_F_RC_ELIDED,         "post-dom RC elided" },
            { MJ_ANNOT_F_CONST_GUARD_FOLD,  "constant guard folded" },
        };
        for (size_t ni = 0; ni < sizeof(note_map) / sizeof(note_map[0]); ni++) {
            if ((ba->annot_flags & note_map[ni].bit) != 0) {
                if (mj_annot_append_note(notes, note_map[ni].label) < 0) {
                    Py_DECREF(notes);
                    goto fail;
                }
            }
        }
        PyObject *ho0 = ba->is_cold ? Py_NewRef(Py_None)
                                    : PyLong_FromUnsignedLong(ba->off_start);
        PyObject *ho1 = ba->is_cold ? Py_NewRef(Py_None)
                                    : PyLong_FromUnsignedLong(ba->off_end);
        if (ho0 == NULL || ho1 == NULL) {
            Py_XDECREF(ho0);
            Py_XDECREF(ho1);
            Py_DECREF(notes);
            goto fail;
        }
        int32_t pc0 = -1, pc1 = -1;
        mj_annot_block_pc_range(sua, ba->bid, ba->is_cold, &pc0, &pc1);
        PyObject *bdict = Py_BuildValue(
            "{"
            "sI" "sO" "ss" "si"
            "sN" "sN" "sI" "sI"
            "si" "si" "si" "si" "si" "si"
            "sN"
            "}",
            "bid", ba->bid,
            "is_cold", ba->is_cold ? Py_True : Py_False,
            "role", mj_block_role_name(ba->role),
            "loop_depth", (int)ba->loop_depth,
            "hot_off_start", ho0,
            "hot_off_end", ho1,
            "off_start", ba->off_start,
            "off_end", ba->off_end,
            "rop_pc_start", (int)pc0,
            "rop_pc_end", (int)pc1,
            "wb_mask", (int)ba->wb_mask,
            "ncarry_in", (int)ba->ncarry_in,
            "nsunk_copies", (int)ba->nsunk_copies,
            "nguards", (int)ba->nguards,
            "annotations", notes);
        if (bdict == NULL) {
            goto fail;
        }
        PyList_SET_VALUE(blocks, i, PyValue_PrepareOwned(bdict));
    }

    PyObject *stats = Py_BuildValue(
        "{sIsIsIsIsIsIsIsI}",
        "nblocks", ua->nblocks,
        "nhot_blocks", ua->nhot_blocks,
        "ncold_blocks", ua->ncold_blocks,
        "dead_stores_elided", ua->dead_stores_elided,
        "const_guards_folded", ua->const_guards_folded,
        "sunk_temp_copies", ua->sunk_temp_copies,
        "rc_ops_elided", ua->rc_ops_elided,
        "pea_tuples_sunk", ua->pea_tuples_sunk);
    if (stats == NULL) {
        goto fail;
    }

    return Py_BuildValue(
        "{sisKsIsKsIsisssIsIsNsNsNsN}",
        "schema_version", 1,
        "hot_addr", (unsigned long long)(uintptr_t)unit->code.start,
        "hot_bytes", unit->hot_bytes,
        "cold_addr", (unsigned long long)(uintptr_t)unit->cold_code.start,
        "cold_bytes", unit->cold_bytes,
        "tier", (int)ua->tier,
        "effort", _PyJit_EffortName(unit->effort),
        "compile_us", unit->compile_us,
        "nlocs", sua->nlocs,
        "stats", stats,
        "pinned_locals", pinned,
        "blocks", blocks,
        "spans", spans);

fail:
    Py_DECREF(blocks);
    Py_DECREF(spans);
    Py_DECREF(pinned);
    return NULL;
}

static int
alloc_osr_sites(MJMethod *m)
{
    if (m->plan.nsites == 0) {
        return 0;
    }
    if (m->unit->sites != NULL) {
        assert(m->unit->nsites == m->plan.nsites);
        return 0;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    m->unit->sites = PyMem_RawCalloc(m->plan.nsites, sizeof(m->unit->sites[0]));
    if (m->unit->sites == NULL) {
        return -1;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head || m->winfo[w].site_idx == UINT32_MAX) {
            continue;
        }
        _PyTraceSlot *slot = _PyTrace_SlotAlloc(interp);
        if (slot == NULL) {
            return -1;
        }
        slot->count = INT32_MAX;
        slot->word = w;
        slot->entries = 0;
        slot->header = UINT32_MAX;
        uint32_t idx = m->winfo[w].site_idx;
        m->unit->sites[idx].slot = slot;
        m->unit->nsites++;
    }
    assert(m->unit->nsites == m->plan.nsites);
    return 0;
}

static void
annotate_osr_site_inline_flags(MJMethod *m)
{
    if (m->tier == MJ_TIER_BASELINE || m->unit->sites == NULL) {
        return;
    }
    for (uint32_t idx = 0; idx < m->unit->nsites; idx++) {
        _PyTraceSite *site = &m->unit->sites[idx];
        if (site->slot == NULL) {
            continue;
        }
        uint32_t backedge = site->slot->word;
        if (backedge >= m->nwords) {
            continue;
        }
        int hdr = _PyIR_StaticTarget(m->words, backedge);
        if (hdr < 0 || (uint32_t)hdr >= backedge) {
            continue;
        }
        uint32_t inlined = 0;
        uint32_t uninlined_py = 0;
        for (uint32_t w = (uint32_t)hdr; w < backedge; ) {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
            if (wlen == 0) {
                break;
            }
            if (m->winfo[w].inlined_call) {
                inlined++;
            }
            else {
                int h = (int)IR_HANDLER(m->words[w]);
                if (h >= ROP_FIRST_HANDLER &&
                    h < ROP_FIRST_HANDLER + ROP_NUM_HANDLERS)
                {
                    if (_PyRop_Arms[h - ROP_FIRST_HANDLER].in_place ||
                        h == ROP_HANDLER_Call_Generic ||
                        h == ROP_HANDLER_CallKw_Generic ||
                        h == ROP_HANDLER_CallEx_Generic)
                    {
                        uninlined_py++;
                    }
                }
            }
            w += wlen;
        }
        if (inlined > 0) {
            site->mj_loop_flags |= _PyJIT_OSR_LOOP_FRAMELESS_INLINE;
        }
        site->mj_uninlined_py_calls =
            uninlined_py > UINT8_MAX ? UINT8_MAX : (uint8_t)uninlined_py;
    }
}

/* ---- Diagnostic dumping via _PyJitLog_* ---- */

static void
mj_dump_target(const PyInterpreterState *interp, const MJMethod *m,
               _PyJitLogChannel ch, MJTarget tgt)
{
    if (mj_target_is_exit(tgt)) {
        MJExitId eid = mj_target_exit(tgt);
        const MJExitAction *act = _PyMethodCfg_ExitAction(m, eid);
        const char *kname = (act->kind == MJ_EXIT_INTERPRET) ? "interp"
            : (act->kind == MJ_EXIT_MISS) ? "miss"
            : (act->kind == MJ_EXIT_RAISE) ? "raise" : "redirect";
        if (act->kind == MJ_EXIT_REDIRECT) {
            JIT_LOG_CONT(interp, ch, "E%u(%s)", eid.v, kname);
        }
        else {
            JIT_LOG_CONT(interp, ch, "E%u(%s w%u)", eid.v, kname, act->word);
        }
    }
    else {
        JIT_LOG_CONT(interp, ch, "%B", (int)mj_target_block(tgt).v);
    }
}

static void
mj_dump_term(const PyInterpreterState *interp, const MJMethod *m, JitBlockId bid)
{
    switch (_PyMethodCfg_TermKind(m, bid)) {
        case MJ_TERM_JUMP:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, "jump(");
            mj_dump_target(interp, m, _PyJIT_LOG_METHOD_CFG,
                           _PyMethodCfg_SuccTarget(m, bid, 0));
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, ")");
            break;
        case MJ_TERM_BRANCH: {
            const MJTermBranch *br = _PyMethodCfg_TermBranch(m, bid);
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, "branch(%R ? ",
                         (unsigned)br->cond);
            mj_dump_target(interp, m, _PyJIT_LOG_METHOD_CFG,
                           _PyMethodCfg_SuccTarget(m, bid, 0));
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, " : ");
            mj_dump_target(interp, m, _PyJIT_LOG_METHOD_CFG,
                           _PyMethodCfg_SuccTarget(m, bid, 1));
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, ")");
            break;
        }
        case MJ_TERM_CASES: {
            const MJTermCases *cs = _PyMethodCfg_TermCases(m, bid);
            const char *opname = cs->call_op < _PyJIT_OP_COUNT
                ? _PyJit_Ops[cs->call_op].name : "?";
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, "cases(%s", opname);
            for (int i = 0; i < cs->call_nargs; i++) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                             i == 0 ? " %R" : ",%R",
                             (unsigned)cs->call_args[i]);
            }
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, " ->");
            for (int ci = 0; ci < cs->ncases; ci++) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, ci == 0 ? " " : "|");
                mj_dump_target(interp, m, _PyJIT_LOG_METHOD_CFG,
                               _PyMethodCfg_SuccTarget(m, bid, ci));
                if (cs->payload_slot[ci] >= 0) {
                    JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                                 "[t%d]", (int)cs->payload_slot[ci]);
                }
                if (cs->second_slot[ci] >= 0) {
                    JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                                 "[t%d]", (int)cs->second_slot[ci]);
                }
            }
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, ")%s",
                         cs->drain_after ? " [drain]" : "");
            break;
        }
        case MJ_TERM_JUMP_WARM: {
            const MJTermJumpWarm *jw = _PyMethodCfg_TermJumpWarm(m, bid);
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "jump_warm(w%u->w%u %B site=%u)",
                         jw->word, jw->target,
                         (int)_PyMethodCfg_Succ(m, bid, 0).v, jw->site_idx);
            break;
        }
        case MJ_TERM_TAKE_ARGS: {
            const MJTermTakeArgs *ta = _PyMethodCfg_TermTakeArgs(m, bid);
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "take_args(w%u child=%R dst=%R first=%R n=%R -> %B)",
                         ta->word, (unsigned)ta->child,
                         (unsigned)ta->dst_off, (unsigned)ta->first,
                         (unsigned)ta->count,
                         (int)_PyMethodCfg_Succ(m, bid, 0).v);
            break;
        }
        case MJ_TERM_SPEND_ARGS: {
            const MJTermSpendArgs *sa = _PyMethodCfg_TermSpendArgs(m, bid);
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "spend_args(w%u kept=%lld -> %B)",
                         sa->word, (long long)sa->kept_slot,
                         (int)_PyMethodCfg_Succ(m, bid, 0).v);
            break;
        }
        case MJ_TERM_ALLOC_INIT: {
            const MJTermAllocInit *ai = _PyMethodCfg_TermAllocInit(m, bid);
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "alloc_init(w%u tp=%R -> %B[t%d]|%B)",
                         ai->word, (unsigned)ai->cls,
                         (int)_PyMethodCfg_Succ(m, bid, 0).v,
                         (int)ai->result_slot,
                         (int)_PyMethodCfg_Succ(m, bid, 1).v);
            break;
        }
        case MJ_TERM_MATERIALIZE: {
            const MJTermMaterialize *mt = _PyMethodCfg_TermMaterialize(m, bid);
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "materialize(w%u->cw%u base=t%u n=%u flags=0x%x)",
                         mt->desc->call_w, mt->desc->resume_cw,
                         (unsigned)mt->desc->tpl_base,
                         (unsigned)mt->desc->tpl_count,
                         (unsigned)mt->desc->flags);
            break;
        }
        case MJ_TERM_GEN_SUSPEND: {
            const MJTermGenSuspend *gs = _PyMethodCfg_TermGenSuspend(m, bid);
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "gen_suspend(w%u val=%R slot=%u state=%u)",
                         gs->word, (unsigned)gs->value,
                         (unsigned)gs->resume_slot,
                         (unsigned)gs->state);
            break;
        }
        case MJ_TERM_GEN_RETURN: {
            const MJTermGenReturn *gr = _PyMethodCfg_TermGenReturn(m, bid);
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "gen_return(w%u val=%R empty=%u)",
                         gr->word, (unsigned)gr->value,
                         (unsigned)gr->is_empty);
            break;
        }
        case MJ_TERM_EXIT_INTERPRET:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "exit_interpret(w%u)", _PyMethodCfg_TermExit(m, bid)->word);
            break;
        case MJ_TERM_EXIT_MISS:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "exit_miss(w%u)", _PyMethodCfg_TermExit(m, bid)->word);
            break;
        case MJ_TERM_EXIT_RAISE: {
            const MJTermExitRaise *er = _PyMethodCfg_TermExitRaise(m, bid);
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "exit_raise(w%u entry=%u%s)",
                         er->word, er->entry,
                         er->use_frame_ip ? " frame_ip" : "");
            break;
        }
        case MJ_TERM_EXIT_REDIRECT:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, "exit_redirect()");
            break;
        case MJ_TERM_EXIT_DISPATCH: {
            const MJTermDispatch *dp = _PyMethodCfg_TermDispatch(m, bid);
            if (dp->pc == _PyJIT_NO_REF) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                             "exit_dispatch(frame=%R, pc=frame->ip)",
                             (unsigned)dp->frame);
            }
            else {
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                             "exit_dispatch(frame=%R, pc=%R)",
                             (unsigned)dp->frame, (unsigned)dp->pc);
            }
            break;
        }
        case MJ_TERM_NONE:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, "NONE");
            break;
    }
}

static const char *
mj_effort_name(uint8_t tier, _PyJitCompileEffort effort)
{
    if (tier == MJ_TIER_BASELINE) {
        return "baseline";
    }
    switch (effort) {
        case _PyJIT_EFFORT_COMPACT: return "compact";
        case _PyJIT_EFFORT_NORMAL:  return "normal";
        case _PyJIT_EFFORT_FULL:
        default:                    return "full";
    }
}

static void
mj_dump_method(const PyInterpreterState *interp, const MJMethod *m,
               _PyJitCompileEffort effort, uint32_t est_blocks,
               uint32_t expanded_blocks, uint64_t compile_ns,
               uint64_t total_compile_ns)
{
    uint32_t nheads = 0, nlowered = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head) {
            nheads++;
            if (m->winfo[w].lowered) {
                nlowered++;
            }
        }
    }
    uint32_t nreach = 0, nhot_blk = 0, ncold_blk = 0;
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        if (m->plan.reachable != NULL && !m->plan.reachable[bi]) {
            continue;
        }
        nreach++;
        if (_PyMethodCfg_IsCold(m, jit_block_id((int32_t)bi))) {
            ncold_blk++;
        }
        else {
            nhot_blk++;
        }
    }
    JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_SUMMARY,
                 "[method-jit] %C words=%u lowered=%u/%u blocks=%u(%u/%u) hot=%u cold=%u miss_copies=%u sites=%u pea_tuples=%u tier=%u leaf=%u effort=%s est_blocks=%u exp_blocks=%u compile_ms=%.3f total_compile_ms=%.3f\n",
                 m->code, m->nwords, nlowered, nheads, nreach, nhot_blk, ncold_blk,
                 m->unit->hot_bytes, m->unit->cold_bytes, m->unit->miss_copies, m->plan.nsites,
                 m->stats.pea_tuples_sunk, (unsigned)m->tier, (unsigned)m->plan.has_leaf_entry,
                 mj_effort_name(m->tier, effort), est_blocks, expanded_blocks,
                 (double)compile_ns / 1e6, (double)total_compile_ns / 1e6);

    JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_ALL,
                 "  code=[%p, %p) cold=[%p, %p) frame_size=%u max_tpl_slots=%u\n",
                 (const void *)m->unit->code.start,
                 (const void *)(m->unit->code.start + m->unit->code.size),
                 (const void *)m->unit->cold_code.start,
                 (const void *)(m->unit->cold_code.start + m->unit->cold_code.size),
                 m->plan.frame_size, m->plan.max_tpl_slots);
    if (!_PyJitLog_ChannelOn(interp, _PyJIT_LOG_METHOD_CFG)) {
        return;
    }
    int dump_ir = _PyJitLog_ChannelOn(interp, _PyJIT_LOG_METHOD_IR);
    FILE *sink = _PyJitLog_Sink(interp);
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        if (m->plan.reachable != NULL && !m->plan.reachable[bi]) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        uint16_t nguards = _PyMethodCfg_NumGuards(m, bid);
        int32_t py_word = _PyMethodCfg_PyWord(m, bid);
        JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                     "  %B [%s]", (int)bi,
                     _PyMethodCfg_IsCold(m, bid) ? "cold" : "hot");
        if (py_word >= 0 && (uint32_t)py_word < m->nwords) {
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, " [w%d %W]",
                         py_word, m->words[py_word]);
        }
        if (_PyMethodCfg_HasBodyGate(m, bid)) {
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, " [gate]");
        }
        JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, " nins=%u guards=%u -> ",
                     ir != NULL ? _PyJitIR_NIns(ir) : 0u, (unsigned)nguards);
        mj_dump_term(interp, m, bid);
        JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, "\n");
        if (dump_ir && ir != NULL) {
            (void)_PyJitIR_WriteEx(sink, ir, 0);
            for (uint16_t gi = 0; gi < nguards; gi++) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_IR,
                             "    guard[%u] -> ", (unsigned)gi);
                mj_dump_target(interp, m, _PyJIT_LOG_METHOD_IR,
                               _PyMethodCfg_GuardTargetEx(m, bid, gi));
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_IR, "\n");
            }
        }
    }
}

_PyMethodJitCompileStatus
_PyMethodJit_Compile(PyCodeObject *code, _PyCodeExec *exec, _PyJitUnit *unit,
                     _PyInterpreterFrame *evaluating)
{
    /* Defer compilation when the C stack is already near its soft limit
     * (e.g. deep C recursion) so compiler frames never touch the guard page. */
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate != NULL) {
        uintptr_t here = _Py_get_machine_stack_pointer();
        uintptr_t limit = ((_PyThreadStateImpl *)tstate)->c_stack_soft_limit;
        if (limit != 0 && (here < limit || (here - limit) < 65536)) {
            return _PyMJ_COMPILE_DEFER;
        }
    }

    PyTime_t compile_t0 = 0;
    (void)PyTime_MonotonicRaw(&compile_t0);
    uint64_t seal_ns0 = _PyJitMemory_SealNs();
    int rc = -1;
    int force_no_leaf = 0;
    int spend_recorded = 0;
    uint32_t last_expanded_blocks = 0;
    _PyJitCompileEffort last_effort = _PyJIT_EFFORT_FULL;
    PyInterpreterState *top_interp = _PyInterpreterState_GET();
    for (int attempt = 0; attempt < 2; attempt++) {
        MJMethod m;
        memset(&m, 0, sizeof(m));
        m.code = code;
        m.exec = exec;
        m.unit = unit;
        m.words = exec->words;
        m.nwords = exec->nwords;
        mj_budget_init(&m.budget, m.nwords);
        if (unit->tier == _PyJIT_TIER_BASELINE) {
            m.tier = MJ_TIER_BASELINE;
        }
        else {
            unit->tier = _PyJIT_TIER_OPT;
            m.tier = MJ_TIER_OPT;
        }
        if (_PyJitAnnot_Enabled()) {
            m.stats.record_annotations = 1;
        }
        if (evaluating != NULL && _PyFrame_GetGlobals(evaluating) != NULL &&
            PyDict_CheckExact(_PyFrame_GetGlobals(evaluating))) {
            m.plan.compile_globals = _PyFrame_GetGlobals(evaluating);
            if (evaluating->f_funcobj != NULL &&
                PyFunction_Check(evaluating->f_funcobj)) {
                PyObject *b = ((PyFunctionObject *)evaluating->f_funcobj)->func_builtins;
                if (b != NULL && PyDict_CheckExact(b)) {
                    m.plan.compile_builtins = b;
                }
            }
        }
#ifndef Py_GIL_DISABLED
        if (evaluating != NULL && m.tier == MJ_TIER_OPT &&
            evaluating->instr_ptr != exec->words)
        {
            int nf = _PyCode_IRFixed(code);
            if (nf > 64) {
                nf = 64;
            }
            for (int sl = 0; sl < nf; sl++) {
                PyValueBorrow vb = PyValue_Borrow(evaluating->slots[sl]);
                if (!PyValue_IsObject(vb)) {
                    continue;
                }
                PyObject *o = PyValue_AsKnownObjectBorrow(vb);
                if (Py_IS_TYPE(o, &PyCFunction_Type)) {
                    PyCFunctionObject *cf = (PyCFunctionObject *)o;
                    if (cf->m_ml != NULL && cf->m_ml->ml_meth != NULL &&
                        (_PyCFunction_GET_RAW_FLAGS(o) & METH_VALUE) != 0)
                    {
                        m.plan.cfunc_ml_hint[sl] = cf->m_ml;
                    }
                }
                int fmt = _PyJitIntrinsic_ClassifyMemViewFormat(o, 2);
                if (fmt != _PyJIT_BUF_FMT_ANY) {
                    const Py_buffer *view = &((const PyMemoryViewObject *)o)->view;
                    uint8_t hint = (uint8_t)fmt;
                    m.plan.mv2d_fmt_hint[sl] = hint;
                    m.plan.mv2d_contig_hint[sl] =
                        (view->strides[1] == view->itemsize) ? 1 : 0;
                }
            }
        }
#endif
        PyInterpreterState *interp = _PyInterpreterState_GET();
        struct _PyMJGlobalWatchState *ws =
            (interp != NULL) ? mj_ensure_watch_state(interp) : NULL;
        int borrowed_zone = 0;
        if (ws != NULL && !ws->scratch_checked_out) {
            ws->scratch_checked_out = 1;
            borrowed_zone = 1;
            m.zone = ws->scratch_zone;
            _PyJitZone_Init(&ws->scratch_zone);
        }
        else {
            _PyJitZone_Init(&m.zone);
        }
        int want_macros = m.stats.record_annotations ||
            _PyJitLog_ChannelOn(interp, _PyJIT_LOG_METHOD_IR);
        m.loctab = _PyJitLocTable_New(&m.zone, code, want_macros);
        if (m.loctab == NULL || _PyMethodCfg_Init(&m) < 0) {
            goto attempt_done;
        }

        rc = -1;
        if (_PyMethodPlan_Build(&m) < 0) {
            goto attempt_done;
        }
        if (force_no_leaf) {
            m.plan.can_leaf_entry = 0;
        }
        if (alloc_osr_sites(&m) < 0) {
            goto attempt_done;
        }
        for (uint32_t wi = 0; wi < m.nwords; wi++) {
            m.winfo[wi].inlined_call = 0;
        }
        if (_PyMethodJit_ExpandMethod(&m) < 0 || m.failed) {
            last_expanded_blocks = _PyMethodCfg_NumBlocks(&m);
            if (m.budget.exhausted) {
                rc = MJ_PASS_BUDGET;
            }
            goto attempt_done;
        }
        last_expanded_blocks = _PyMethodCfg_NumBlocks(&m);
        uint32_t total_loops = m.plan.nsites + (uint32_t)m.regions.nviter_loops;
        last_effort = (m.tier == MJ_TIER_BASELINE)
            ? _PyJIT_EFFORT_COMPACT
            : _PyJitPolicy_SelectEffort(interp, exec, _PyMethodCfg_NumBlocks(&m), total_loops);
        unit->effort = (uint8_t)last_effort;
        unit->burst_downgraded =
            (m.tier == MJ_TIER_OPT &&
             _PyJitPolicy_IsBurstDowngraded(interp, exec, _PyMethodCfg_NumBlocks(&m),
                                            total_loops, last_effort))
            ? 1u : 0u;
        annotate_osr_site_inline_flags(&m);
        _PyMethodJit_VerifyIR(&m, MJ_VERIFY_EXPAND, NULL);
        rc = _PyMethodJit_EmitMethod(&m);
        if (m.budget.exhausted && rc != 0) {
            rc = MJ_PASS_BUDGET;
        }
        if (rc == 0) {
            PyTime_t compile_t1 = 0;
            uint64_t compile_ns = 0;
            if (PyTime_MonotonicRaw(&compile_t1) == 0 && compile_t1 > compile_t0) {
                compile_ns = (uint64_t)(compile_t1 - compile_t0);
                uint64_t seal_ns = _PyJitMemory_SealNs() - seal_ns0;
                compile_ns = compile_ns > seal_ns ? (compile_ns - seal_ns) : 0;
            }
            uint64_t compile_us = compile_ns / 1000ULL;
            unit->compile_us = compile_us > UINT32_MAX
                ? UINT32_MAX : (uint32_t)compile_us;
            _PyJitPolicy_RecordMethodCompile(
                interp, exec, compile_ns, last_expanded_blocks, last_effort, 1);
            spend_recorded = 1;
            if (_PyJitLog_Enabled(interp, _PyJIT_LOG_METHOD_SUMMARY, code)) {
                uint32_t est_blocks = exec->jit_est_blocks;
                if (est_blocks == 0) {
                    _PyJitCompileEstimate est;
                    _PyMethodPlan_EstimateCompile(exec, &est);
                    est_blocks = est.predicted_blocks;
                }
                mj_dump_method(interp, &m, last_effort, est_blocks,
                               last_expanded_blocks, compile_ns,
                               _PyJitPolicy_MethodCompileNs(interp));
            }
        }
        else if (rc == MJ_PASS_BUDGET) {
            if (_PyJitLog_Enabled(interp, _PyJIT_LOG_METHOD_SUMMARY, code)) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_SUMMARY,
                             "[method-jit] %C aborted: budget exhausted "
                             "(words=%u blocks=%u)\n",
                             m.code, m.nwords, _PyMethodCfg_NumBlocks(&m));
            }
        }

    attempt_done:
        mj_free_mat_chains(m.regions.mat_chains);
        _PyMethodJit_ReleaseDictCell(m.plan.globals_cell);
        _PyMethodJit_ReleaseDictCell(m.plan.builtins_cell);
        if (borrowed_zone) {
            _PyJitZone_Reset(&m.zone);
            ws->scratch_zone = m.zone;
            ws->scratch_checked_out = 0;
        }
        else {
            _PyJitZone_Fini(&m.zone);
        }
        if (rc == 0 || rc == MJ_PASS_BUDGET || m.budget.exhausted ||
            !m.plan.leaf_self_rejected || force_no_leaf)
        {
            break;
        }
        force_no_leaf = 1;
    }
    if (!spend_recorded && top_interp != NULL) {
        PyTime_t compile_t1 = 0;
        uint64_t compile_ns = 0;
        if (PyTime_MonotonicRaw(&compile_t1) == 0 && compile_t1 > compile_t0) {
            compile_ns = (uint64_t)(compile_t1 - compile_t0);
            uint64_t seal_ns = _PyJitMemory_SealNs() - seal_ns0;
            compile_ns = compile_ns > seal_ns ? (compile_ns - seal_ns) : 0;
        }
        _PyJitPolicy_RecordMethodCompile(
            top_interp, exec, compile_ns, last_expanded_blocks, last_effort, 0);
    }
    return rc == 0 ? _PyMJ_COMPILE_OK : _PyMJ_COMPILE_UNCOMPILABLE;
}

#endif  /* _PY_JIT_SUPPORTED */
