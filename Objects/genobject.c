/* Generator object implementation */

#define _PY_INTERPRETER

#include "Python.h"
#include "pycore_call.h"          // _PyObject_CallNoArgs()
#include "pycore_ceval.h"         // _PyEval_EvalFrameValue()
#include "pycore_dict.h"          // DK_IS_UNICODE()
#include "pycore_frame.h"         // _PyInterpreterFrame
#include "pycore_freelist.h"      // _Py_FREELIST_FREE()
#include "pycore_gc.h"            // _PyGC_CLEAR_FINALIZED()
#include "pycore_genobject.h"     // _PyGen_SetStopIterationValue()
#include "pycore_interpframe.h"   // _PyFrame_GetCode()
#include "pycore_instruments.h"   // _PyCoMonitoringData
#include "pycore_lock.h"          // _Py_yield()
#include "pycore_modsupport.h"    // _PyArg_CheckPositional()
#include "pycore_object.h"        // _PyObject_GC_UNTRACK()
#include "pycore_opcode_utils.h"  // RESUME_AFTER_YIELD_FROM
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_LOAD_UINT8_RELAXED()
#include "pycore_pyerrors.h"      // _PyErr_ClearExcState()
#include "pycore_pymem_init.h"    // _PyMem_RawFree()
#include "pycore_pystate.h"       // _PyThreadState_GET()
#include "pycore_runtime.h"       // _PyRuntime
#include "pycore_tuple.h"         // _PyTuple_FromValueStealOnSuccess()
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_value_slots.h"   // _Py_VALUE_THUNK_ITERNEXT()
#include "pycore_warnings.h"      // _PyErr_WarnUnawaitedCoroutine()
#include "pycore_weakref.h"       // FT_CLEAR_WEAKREFS()


#include "opcode_ids.h"           // RESUME, etc
#include "pydtrace.h"             // PyDTrace_FUNCTION_ENTRY_ENABLED()

// Forward declarations
static PyObject* gen_close(PyObject *, PyObject *);
static PyObject* async_gen_asend_new(PyAsyncGenObject *, PyObject *);
static PyObject* async_gen_athrow_new(PyAsyncGenObject *, PyObject *);


#define _PyGen_CAST(op) \
    _Py_CAST(PyGenObject*, (op))
#define _PyCoroObject_CAST(op) \
    (assert(PyCoro_CheckExact(op)), \
     _Py_CAST(PyCoroObject*, (op)))
#define _PyAsyncGenObject_CAST(op) \
    _Py_CAST(PyAsyncGenObject*, (op))

#ifdef Py_GIL_DISABLED
static bool
gen_try_set_frame_state(PyGenObject *gen, int8_t *expected, int8_t state)
{
    if (*expected == FRAME_SUSPENDED_YIELD_FROM_LOCKED) {
        // Wait for the in-progress gi_yieldfrom read to complete
        _Py_yield();
        *expected = _Py_atomic_load_int8_relaxed(&gen->gi_frame_state);
        return false;
    }
    return _Py_atomic_compare_exchange_int8(&gen->gi_frame_state, expected, state);
}

# define _Py_GEN_TRY_SET_FRAME_STATE(gen, expected, state) \
    gen_try_set_frame_state((gen), &(expected), (state))
#else
# define _Py_GEN_TRY_SET_FRAME_STATE(gen, expected, state) \
    ((gen)->gi_frame_state = (state), true)
#endif

#ifndef Py_GIL_DISABLED
static void
gen_delegation_begin(_PyGenDelegation *record)
{
    assert(!(record->sequence & 1));
    _Py_atomic_store_uint64_relaxed(&record->sequence, record->sequence + 1);
    _Py_atomic_fence_release();
}

static void
gen_delegation_commit(_PyGenDelegation *record)
{
    assert(record->sequence & 1);
    _Py_atomic_store_uint64_release(&record->sequence, record->sequence + 1);
}

static bool
gen_delegation_tools_clear(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    PyInterpreterState *interp = tstate->interp;
    if (interp->eval_frame != NULL ||
        interp->gen_delegation_epoch == _Py_GEN_DELEGATION_EPOCH_DISABLED ||
        tstate->c_tracefunc != NULL || tstate->c_profilefunc != NULL ||
        PyDTrace_FUNCTION_ENTRY_ENABLED() || PyDTrace_FUNCTION_RETURN_ENABLED() ||
        PyDTrace_LINE_ENABLED())
    {
        return false;
    }
    static const _Py_GlobalMonitors no_global_monitors = {0};
    if (memcmp(&interp->monitors, &no_global_monitors,
               sizeof(no_global_monitors)) != 0)
    {
        return false;
    }
    PyCodeObject *code = frame->f_executable;
    _PyCoMonitoringData *monitoring = code->_co_monitoring;
    if (monitoring != NULL) {
        static const _Py_LocalMonitors no_local_monitors = {0};
        if (memcmp(&monitoring->local_monitors, &no_local_monitors,
                   sizeof(no_local_monitors)) != 0 ||
            memcmp(&monitoring->active_monitors, &no_local_monitors,
                   sizeof(no_local_monitors)) != 0)
        {
            return false;
        }
    }
#ifdef Py_DEBUG
    /* Exact Unicode-only lookup cannot invoke a general key's equality.
     * Appended members share these globals, so resume/yield need one lookup. */
    PyObject *globals = frame->f_globals;
    if (frame->lltrace || !PyDict_CheckExact(globals) ||
        !DK_IS_UNICODE(((PyDictObject *)globals)->ma_keys))
    {
        return false;
    }
    int traced = PyDict_ContainsValue(globals,
                                     _PyValue_FromObjectKnown(&_Py_ID(__lltrace__)));
    assert(traced >= 0);
    const char *env = Py_GETENV("PYTHON_LLTRACE");
    if (traced != 0 || (env != NULL && *env >= '0')) {
        return false;
    }
#endif
    return true;
}

static _PyCodeExec *
gen_delegation_frame_image(PyGenObject *gen)
{
    _PyInterpreterFrame *frame = &gen->gi_iframe;
    if (Py_TYPE(gen) != &PyGen_Type ||
        frame->owner != FRAME_OWNED_BY_GENERATOR ||
        frame->base != frame->owned_slots || frame->frame_obj != NULL ||
        frame->f_locals != NULL || frame->pending_redirect ||
        frame->pending_kwargs != IR_NO_DST ||
        (frame->phase_state & _PyIR_PHASE_CAPTURED))
    {
        return NULL;
    }
    _PyCodeExec *exec = frame->f_executable->_co_exec;
    if (exec == NULL || frame->ir_words != exec->words ||
        frame->instr_ptr < exec->words ||
        frame->instr_ptr >= exec->words + exec->nwords ||
        (frame->return_slot != IR_NO_DST &&
         frame->return_slot >= _PyFrame_NumSlots(frame)))
    {
        return NULL;
    }
    return exec;
}

static bool
gen_delegation_can_resume(PyThreadState *tstate, _PyGenDelegation *record)
{
    assert(!(record->sequence & 1));
    if (record->state != _Py_GEN_DELEGATION_SUSPENDED ||
        record->instrumentation_version != tstate->interp->ceval.instrumentation_version ||
        record->evaluator_version != tstate->interp->gen_delegation_epoch ||
        gen_delegation_frame_image(record->root) == NULL ||
        gen_delegation_frame_image(record->leaf) == NULL ||
        !gen_delegation_tools_clear(tstate, &record->root->gi_iframe))
    {
        return false;
    }
    _PyInterpreterFrame *leaf = &record->leaf->gi_iframe;
#ifdef Py_DEBUG
    if (leaf->lltrace) {
        return false;
    }
#endif
    return IR_HANDLER(*leaf->instr_ptr) == RESUME;
}

static const _PyIRDelegationLoop *
gen_delegation_reached_loop(_PyCodeExec *exec, _PyInstr *site)
{
    const _PyIRCodePlan *plan = exec->semantic_plan;
    if (plan == NULL) {
        return NULL;
    }
    uint32_t pc = (uint32_t)(site - exec->words);
    const _PyIRDelegationLoop *rows = _PyIR_PlanLoops(plan);
    for (uint32_t i = 0; i < plan->nloops; i++) {
        if (rows[i].send == pc) {
            assert(rows[i].flags == _PyIR_DELEGATION_NULL_CONTROL);
            return &rows[i];
        }
    }
    return NULL;
}

static _PyInterpreterFrame *
gen_delegation_after_input(PyThreadState *tstate)
{
    _PyInterpreterFrame *frame = tstate->current_frame;
#ifdef Py_DEBUG
    assert(frame->owner == FRAME_OWNED_BY_GENERATOR);
    PyGenObject *gen = _PyGen_GetGeneratorFromFrame(frame);
    _PyGenDelegation *record = gen->gi_delegation;
    /* The setter's callback may change globals without an observer setter.
     * Dissolve before ordinary lltrace can compare a general dictionary key. */
    if (record != NULL &&
        (frame->lltrace ||
         !gen_delegation_tools_clear(tstate, &record->root->gi_iframe)))
    {
        _PyGen_MaterializeDelegationSlow(gen, record, tstate);
    }
#endif
    return frame;
}

static bool
gen_delegation_native_recipient_safe(_PyInterpreterFrame *frame)
{
    if (frame->pending_redirect) {
        return false;
    }
    uint16_t slot = frame->return_slot;
    if (slot == IR_NO_DST) {
        return true;
    }
    PyValueBorrow old = PyValue_Borrow(frame->base[slot]);
    if (slot >= frame->f_executable->co_nlocalsplus) {
        return PyValue_IsNull(old);
    }
    return !PyValue_IsObject(old) ||
        !_PyFrame_ObjectMayReenter(PyValue_AsKnownObjectBorrow(old));
}

static bool
gen_delegation_claim_native(PyThreadState *tstate, PyGenObject *gen,
                            PyValueBorrow input)
{
    _PyGenDelegation *record = gen->gi_delegation;
    if (record == NULL || gen != record->root ||
        (!PyValue_IsNull(input) && !PyValue_IsNone(input)) ||
        !gen_delegation_can_resume(tstate, record) ||
        (record->count == 1 &&
         !gen_delegation_native_recipient_safe(&gen->gi_iframe)))
    {
        return false;
    }
    gen_delegation_begin(record);
    record->state = _Py_GEN_DELEGATION_ENTERING;
    if (gen == record->leaf) {
        gen->gi_frame_state = FRAME_EXECUTING;
    }
    _PyGen_ResetProfileAnchor(tstate);
    gen_delegation_commit(record);
    return true;
}

bool
_PyGen_EnterRetainedGenerator(PyThreadState *tstate, _PyInterpreterFrame *root)
{
    PyGenObject *gen = _PyGen_GetGeneratorFromFrame(root);
    _PyGenDelegation *record = gen->gi_delegation;
    if (record == NULL) {
        return false;
    }
    assert(record->root == gen && record->state == _Py_GEN_DELEGATION_ENTERING);
    assert(record->recursion_debt == 0 && root == tstate->current_frame);
    if (tstate->py_recursion_remaining < record->count) {
        _PyGen_MaterializeDelegationSlow(gen, record, tstate);
        return false;
    }
    gen_delegation_begin(record);
    record->external_frame = root->previous;
    record->external_exc = gen->gi_exc_state.previous_item;
    record->state = _Py_GEN_DELEGATION_RUNNING;
    record->recursion_debt = record->count;
    tstate->py_recursion_remaining -= record->count;
    PyGenObject *leaf = record->leaf;
    leaf->gi_frame_state = FRAME_EXECUTING;
    tstate->current_frame = &leaf->gi_iframe;
    tstate->exc_info = &leaf->gi_exc_state;
    _PyGen_ResetProfileAnchor(tstate);
    gen_delegation_commit(record);
    _PyFrame_SetReturnValue(&leaf->gi_iframe, PyValue_None);
    (void)gen_delegation_after_input(tstate);
    return true;
}

_PyInstr *
_PyGen_TryYieldDelegationSlow(PyThreadState *tstate, PyGenObject *gen,
                             _PyGenDelegation *record, _PyInstr *next,
                             uint16_t recipient, bool delegated, PyValue value)
{
    assert(gen->gi_delegation == record);
    assert(_PyValue_IsHome(value));
    _PyInterpreterFrame *leaf = &gen->gi_iframe;
    _PyCodeExec *exec = gen_delegation_frame_image(gen);
    if (record->state != _Py_GEN_DELEGATION_RUNNING || record->leaf != gen ||
        record->instrumentation_version != tstate->interp->ceval.instrumentation_version ||
        record->evaluator_version != tstate->interp->gen_delegation_epoch ||
        exec == NULL || next < exec->words || next >= exec->words + exec->nwords ||
        IR_HANDLER(*next) != RESUME ||
        !gen_delegation_tools_clear(tstate, &record->root->gi_iframe))
    {
        _PyGen_MaterializeDelegationSlow(gen, record, tstate);
        return NULL;
    }
#ifdef Py_DEBUG
    if (leaf->lltrace) {
        _PyGen_MaterializeDelegationSlow(gen, record, tstate);
        return NULL;
    }
#endif
    assert(tstate->current_frame == leaf && tstate->exc_info == &gen->gi_exc_state);
    assert(record->recursion_debt == record->count);
    assert(record->links[record->count - 1].generator == gen &&
           record->links[record->count - 1].loop == NULL);
    assert(recipient == IR_NO_DST || recipient < _PyFrame_NumSlots(leaf));
    _PyInterpreterFrame *external = record->external_frame;
    _PyErr_StackItem *external_exc = record->external_exc;
    assert(external != NULL && external_exc != NULL);
    gen_delegation_begin(record);
    leaf->instr_ptr = next;
    leaf->return_slot = recipient;
    leaf->phase_state = delegated ? _PyIR_PHASE_YIELD_DELEGATED : 0;
    gen->gi_frame_state = delegated ? FRAME_SUSPENDED_YIELD_FROM : FRAME_SUSPENDED;
    record->root->gi_iframe.previous = NULL;
    record->root->gi_exc_state.previous_item = NULL;
    tstate->py_recursion_remaining += record->recursion_debt;
    record->recursion_debt = 0;
    record->state = _Py_GEN_DELEGATION_SUSPENDED;
    record->external_frame = NULL;
    record->external_exc = NULL;
    tstate->current_frame = external;
    tstate->exc_info = external_exc;
    _PyGen_ResetProfileAnchor(tstate);
    gen_delegation_commit(record);
    /* The external local may retire its last owner and resume or close any
     * suspended member. Do not inspect the record or root after this setter. */
    _PyFrame_SetReturnValue(external, value);
    return tstate->current_frame->return_pc;
}

static void
gen_delegation_enter_leaf(PyThreadState *tstate, _PyGenDelegation *record,
                          _PyInterpreterFrame *caller, _PyInstr *continuation,
                          int base, int recipient, bool is_send)
{
    assert(record->state == _Py_GEN_DELEGATION_SUSPENDED);
    assert(tstate->py_recursion_remaining >= record->count);
    gen_delegation_begin(record);
    if (is_send) {
        assert(PyValue_IsNone(caller->base[base + 2]));
        caller->base[base + 2] = PyValue_NULL;
    }
    caller->return_slot = (uint16_t)(is_send ? base + 2 : recipient);
    caller->return_pc = continuation;
    record->external_frame = caller;
    record->external_exc = tstate->exc_info;
    record->root->gi_iframe.previous = caller;
    record->root->gi_exc_state.previous_item = tstate->exc_info;
    record->state = _Py_GEN_DELEGATION_RUNNING;
    record->recursion_debt = record->count;
    tstate->py_recursion_remaining -= record->count;
    PyGenObject *leaf = record->leaf;
    leaf->gi_frame_state = FRAME_EXECUTING;
    tstate->current_frame = &leaf->gi_iframe;
    tstate->exc_info = &leaf->gi_exc_state;
    _PyGen_ResetProfileAnchor(tstate);
    gen_delegation_commit(record);
    /* A local recipient may retire an owner or honor a debugger redirect.
     * All real links/debt are committed before that callback boundary. */
    _PyFrame_SetReturnValue(&leaf->gi_iframe, PyValue_None);
}

_PyGenDelegationEnterResult
_PyGen_TryEnterDelegation(PyThreadState *tstate, _PyInterpreterFrame *caller,
                          PyGenObject *gen, _PyInstr *site,
                          _PyInstr *continuation, int base, int recipient,
                          bool is_send, _PyInterpreterFrame **entered)
{
    if (Py_TYPE(gen) != &PyGen_Type ||
        (is_send && !PyValue_IsNone(caller->base[base + 2])))
    {
        return _Py_GEN_DELEGATION_DECLINED;
    }
    _PyGenDelegation *record = gen->gi_delegation;
    PyGenObject *parent = caller->owner == FRAME_OWNED_BY_GENERATOR
        ? _PyGen_GetGeneratorFromFrame(caller) : NULL;
    if (record != NULL) {
        /* An already-member child never merges two retained prefixes. */
        if (parent != NULL && parent->gi_delegation != NULL) {
            _PyGen_MaterializeDelegation(parent, tstate);
            _PyGen_MaterializeDelegation(gen, NULL);
            return _Py_GEN_DELEGATION_DECLINED;
        }
        if (gen != record->root || !gen_delegation_can_resume(tstate, record) ||
            tstate->py_recursion_remaining < record->count)
        {
            _PyGen_MaterializeDelegation(gen, NULL);
            return _Py_GEN_DELEGATION_DECLINED;
        }
        gen_delegation_enter_leaf(tstate, record, caller, continuation,
                                  base, recipient, is_send);
        *entered = gen_delegation_after_input(tstate);
        return _Py_GEN_DELEGATION_ENTERED;
    }
    if (!is_send || parent == NULL || tstate->current_frame != caller ||
        tstate->py_recursion_remaining < 1)
    {
        return _Py_GEN_DELEGATION_DECLINED;
    }
    record = parent->gi_delegation;
    if (record != NULL &&
        (record->state != _Py_GEN_DELEGATION_RUNNING || record->leaf != parent ||
         record->instrumentation_version != tstate->interp->ceval.instrumentation_version ||
         record->evaluator_version != tstate->interp->gen_delegation_epoch))
    {
        _PyGen_MaterializeDelegation(parent, tstate);
        return _Py_GEN_DELEGATION_DECLINED;
    }
    _PyCodeExec *parent_exec = gen_delegation_frame_image(parent);
    _PyCodeExec *child_exec = gen_delegation_frame_image(gen);
    if (parent_exec == NULL || child_exec == NULL ||
        parent->gi_exc_state.exc_value != NULL ||
        tstate->exc_info != &parent->gi_exc_state ||
        caller->previous == NULL || parent->gi_exc_state.previous_item == NULL ||
        gen->gi_iframe.previous != NULL || gen->gi_exc_state.previous_item != NULL ||
        parent->gi_frame_state != FRAME_EXECUTING ||
        caller->instr_ptr != site ||
        (gen->gi_frame_state != FRAME_CREATED &&
         !FRAME_STATE_SUSPENDED(gen->gi_frame_state)) ||
        IR_HANDLER(*gen->gi_iframe.instr_ptr) != RESUME ||
        !gen_delegation_tools_clear(tstate, caller) ||
        !gen_delegation_tools_clear(tstate, &gen->gi_iframe))
    {
        return _Py_GEN_DELEGATION_DECLINED;
    }
#ifdef Py_DEBUG
    if (gen->gi_iframe.f_globals !=
        (record == NULL ? caller : &record->root->gi_iframe)->f_globals)
    {
        return _Py_GEN_DELEGATION_DECLINED;
    }
#endif
    const _PyIRDelegationLoop *loop = gen_delegation_reached_loop(parent_exec, site);
    if (loop == NULL || loop->receiver != base ||
        continuation != caller->ir_words + loop->send + 1 ||
        caller->base[base].bits != (uintptr_t)gen ||
        !PyValue_IsNull(caller->base[base + 1]) ||
        !PyValue_IsNone(caller->base[loop->transfer]) ||
        (record != NULL && record->count == _Py_GEN_DELEGATION_MAX_MEMBERS))
    {
        return _Py_GEN_DELEGATION_DECLINED;
    }
    bool initial = record == NULL;
    _PyGenDelegationLink *old_links = NULL;
    _PyGenDelegationLink *new_links = NULL;
    uint16_t capacity = initial ? 4 : record->capacity;
    if (initial) {
        record = _PyMem_RawMalloc(NULL, sizeof(*record));
        if (record == NULL) {
            return _Py_GEN_DELEGATION_DECLINED;
        }
    }
    if (initial || record->count == capacity) {
        capacity = initial ? 4 : capacity * 2;
        new_links = _PyMem_RawMalloc(NULL, capacity * sizeof(*new_links));
        if (new_links == NULL) {
            if (initial) {
                _PyMem_RawFree(NULL, record);
            }
            return _Py_GEN_DELEGATION_DECLINED;
        }
        memset(new_links, 0, capacity * sizeof(*new_links));
        if (!initial) {
            old_links = record->links;
            memcpy(new_links, old_links, record->count * sizeof(*new_links));
        }
    }
    if (initial) {
        *record = (_PyGenDelegation){
            .root = parent, .leaf = parent, .links = new_links,
            .external_frame = caller->previous,
            .external_exc = parent->gi_exc_state.previous_item,
            .instrumentation_version = tstate->interp->ceval.instrumentation_version,
            .evaluator_version = tstate->interp->gen_delegation_epoch,
            .count = 1, .capacity = capacity, .recursion_debt = 1,
            .state = _Py_GEN_DELEGATION_RUNNING,
        };
        record->links[0].generator = parent;
    }
    gen_delegation_begin(record);
    if (!initial && new_links != NULL) {
        record->links = new_links;
        record->capacity = capacity;
        _Py_atomic_fence_release();
        _PyMem_RawFree(NULL, old_links);
    }
    record->links[record->count - 1].loop = loop;
    record->links[record->count++] = (_PyGenDelegationLink){.generator = gen};
    record->leaf = gen;
    record->recursion_debt++;
    if (initial) {
        _Py_atomic_store_ptr_release(&parent->gi_delegation, record);
    }
    _Py_atomic_store_ptr_release(&gen->gi_delegation, record);
    /* New membership must be visible before new ordinary authority changes. */
    _Py_atomic_fence_release();
    caller->base[loop->transfer] = PyValue_NULL;
    caller->return_pc = continuation;
    caller->return_slot = loop->transfer;
    caller->phase_state = _PyIR_PHASE_CHILD_WAIT;
    gen->gi_iframe.previous = caller;
    gen->gi_frame_state = FRAME_EXECUTING;
    gen->gi_exc_state.previous_item = tstate->exc_info;
    tstate->exc_info = &gen->gi_exc_state;
    tstate->current_frame = &gen->gi_iframe;
    tstate->py_recursion_remaining--;
    _PyGen_ResetProfileAnchor(tstate);
    gen_delegation_commit(record);
    _PyFrame_SetReturnValue(&gen->gi_iframe, PyValue_None);
    /* No record, row or saved PC survives publication's possible callback. */
    *entered = gen_delegation_after_input(tstate);
    return _Py_GEN_DELEGATION_ENTERED;
}

int8_t
_PyGen_GetEffectiveStateSlow(PyGenObject *gen, const _PyGenDelegation *record)
{
    assert(gen->gi_delegation == record);
    if (record->state == _Py_GEN_DELEGATION_RUNNING ||
        (record->state == _Py_GEN_DELEGATION_ENTERING && gen == record->root))
    {
        return FRAME_EXECUTING;
    }
    assert(record->state == _Py_GEN_DELEGATION_SUSPENDED ||
           record->state == _Py_GEN_DELEGATION_ENTERING);
    if (gen != record->leaf) {
        return FRAME_SUSPENDED_YIELD_FROM;
    }
    return FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state);
}

static uint16_t
gen_delegation_index(const _PyGenDelegation *record, PyGenObject *gen)
{
    assert(record->count > 0 && record->count <= _Py_GEN_DELEGATION_MAX_MEMBERS);
    assert(record->count <= record->capacity);
    assert(record->links[0].generator == record->root);
    assert(record->links[record->count - 1].generator == record->leaf);
    for (uint16_t i = 0; i < record->count; i++) {
        if (record->links[i].generator == gen) {
            return i;
        }
    }
    Py_FatalError("generator absent from its delegation record");
}

static void
gen_delegation_view(const _PyGenDelegation *record, uint16_t index,
                    _PyGenDelegationView *view)
{
    assert(index < record->count);
    PyGenObject *gen = record->links[index].generator;
    _PyInterpreterFrame *frame = &gen->gi_iframe;
    *view = (_PyGenDelegationView){
        .instr_ptr = frame->instr_ptr,
        .return_pc = frame->return_pc,
        .return_slot = frame->return_slot,
        .phase_state = frame->phase_state,
        .frame_state = _PyGen_GetEffectiveState(gen),
        .home_authority = _PyIR_HOME_NULL_CONTROL_READABLE,
    };
    if (index + 1 == record->count) {
        assert(gen == record->leaf && record->links[index].loop == NULL);
        _PyFrame_GetNullControlHomeView(frame, _PyFrame_NumSlots(frame), &view->homes);
        return;
    }
    const _PyIRDelegationLoop *loop = record->links[index].loop;
    assert(loop != NULL && loop->flags == _PyIR_DELEGATION_NULL_CONTROL);
    _PyCodeExec *exec = FT_ATOMIC_LOAD_PTR_ACQUIRE(frame->f_executable->_co_exec);
    assert(exec != NULL && exec->words == frame->ir_words);
    const _PyIRCodePlan *plan = exec->semantic_plan;
    assert(plan != NULL && loop >= _PyIR_PlanLoops(plan) &&
           loop < _PyIR_PlanLoops(plan) + plan->nloops);
    assert(loop->first <= plan->nranges &&
           loop->count <= plan->nranges - loop->first);
    view->homes = (_PyIRHomeView){
        .nbindings = (uint16_t)exec->nlocalsplus,
        .scratch_limit = (uint16_t)(_PyFrame_NumSlots(frame) - exec->nlocalsplus),
        .nranges = loop->count,
        .ranges = _PyIR_PlanRanges(plan) + loop->first,
    };
    bool running = record->state == _Py_GEN_DELEGATION_RUNNING;
    view->instr_ptr = frame->ir_words + (running ? loop->send : loop->resume);
    view->return_pc = frame->ir_words + loop->send + 1;
    view->return_slot = running ? loop->transfer : loop->resume_input;
    view->phase_state = running ? _PyIR_PHASE_CHILD_WAIT : _PyIR_PHASE_YIELD_DELEGATED;
}

static PyThreadState *
gen_delegation_owner(_PyGenDelegation *record, PyThreadState *owner_hint)
{
    if (owner_hint != NULL) {
        return owner_hint;
    }
    PyThreadState *current = _PyThreadState_GET();
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)current;
    int lock_head = impl->head_locked_frame_walk == 0;
    if (lock_head) {
        HEAD_LOCK(&_PyRuntime);
    }
    PyThreadState *found = NULL;
    _Py_FOR_EACH_TSTATE_UNLOCKED(current->interp, owner) {
        for (_PyInterpreterFrame *frame = owner->current_frame;
             frame != NULL; frame = frame->previous)
        {
            if (frame == &record->root->gi_iframe) {
                found = owner;
                break;
            }
        }
        if (found != NULL) {
            break;
        }
    }
    if (lock_head) {
        HEAD_UNLOCK(&_PyRuntime);
    }
    if (found == NULL && record->state != _Py_GEN_DELEGATION_ENTERING) {
        Py_FatalError("running generator delegation has no owning thread");
    }
    /* Before its evaluator sentinel is linked, ENTERING publishes no retained
     * ancestry to invalidate. A foreign observer is not the claiming owner. */
    return found;
}
#endif

int
_PyGen_GetDelegationView(PyGenObject *gen, _PyGenDelegationView *view)
{
#ifndef Py_GIL_DISABLED
    _PyGenDelegation *record = gen->gi_delegation;
    if (record != NULL) {
        assert(!(record->sequence & 1));
        gen_delegation_view(record, gen_delegation_index(record, gen), view);
        return 1;
    }
#endif
    return 0;
}

#ifndef Py_GIL_DISABLED
void
_PyGen_MaterializeDelegationSlow(PyGenObject *gen, _PyGenDelegation *record,
                                PyThreadState *owner_hint)
{
    assert(gen->gi_delegation == record);
    assert(!(record->sequence & 1));
    (void)gen_delegation_index(record, gen);
    assert(record->state == _Py_GEN_DELEGATION_RUNNING
           ? record->recursion_debt == record->count
           : record->recursion_debt == 0);
    PyThreadState *owner = record->state == _Py_GEN_DELEGATION_SUSPENDED
        ? NULL : gen_delegation_owner(record, owner_hint);
    /* A stopped remote reader must reject every partially converted chain.
     * No callback or Python-owner release can occur until all memberships
     * have gone and the ordinary authority below is complete. */
    _Py_atomic_store_uint64(&record->sequence, record->sequence + 1);
    if (owner != NULL) {
        _PyGen_ResetProfileAnchor(owner);
    }
    for (uint16_t i = 0; i < record->count; i++) {
        PyGenObject *member = record->links[i].generator;
        assert(member->gi_delegation == record);
        _PyInterpreterFrame *frame = &member->gi_iframe;
        _PyGenDelegationView view;
        gen_delegation_view(record, i, &view);
        member->gi_frame_state = view.frame_state;
        frame->instr_ptr = view.instr_ptr;
        frame->return_pc = view.return_pc;
        frame->return_slot = view.return_slot;
        frame->phase_state = view.phase_state;
        bool suspended = record->state == _Py_GEN_DELEGATION_SUSPENDED ||
            (record->state == _Py_GEN_DELEGATION_ENTERING && i != 0);
        if (suspended) {
            frame->previous = NULL;
            member->gi_exc_state.previous_item = NULL;
        }
        _Py_atomic_store_ptr_release(&member->gi_delegation, NULL);
    }
    /* ENTERING leaves the original input owner in place. Its continuation
     * publishes None once with the existing setter only if entry proceeds.
     * RUNNING transfers its unchanged recursion debt to ordinary exits. */
    _Py_atomic_fence_release();
    _PyMem_RawFree(NULL, record->links);
    _PyMem_RawFree(NULL, record);
}

void
_PyGen_InvalidateDelegationsLocked(PyInterpreterState *interp)
{
    ASSERT_HEAD_IS_LOCKED(interp->runtime);
    /* Saturation disables future retention instead of reaccepting an ancient
     * suspended record after wrap. It introduces no new Python error. */
    if (interp->gen_delegation_epoch != _Py_GEN_DELEGATION_EPOCH_DISABLED) {
        interp->gen_delegation_epoch++;
    }
    _Py_FOR_EACH_TSTATE_UNLOCKED(interp, owner) {
        for (_PyInterpreterFrame *frame = owner->current_frame;
             frame != NULL; frame = frame->previous)
        {
            if (frame->owner == FRAME_OWNED_BY_GENERATOR) {
                _PyGen_MaterializeDelegation(_PyGen_GetGeneratorFromFrame(frame), owner);
            }
        }
    }
}

void
_PyGen_InvalidateDelegations(PyInterpreterState *interp)
{
    HEAD_LOCK(interp->runtime);
    _PyGen_InvalidateDelegationsLocked(interp);
    HEAD_UNLOCK(interp->runtime);
}

_PyGenDelegation *
_PyGen_PrepareDelegationReturnSlow(PyGenObject *gen, _PyGenDelegation *record,
                                  PyThreadState *tstate, uint8_t reason)
{
    assert(gen->gi_delegation == record);
    if (reason != _PyIR_RETIRE_NORMAL_RETURN ||
        record->state != _Py_GEN_DELEGATION_RUNNING || record->leaf != gen)
    {
        _PyGen_MaterializeDelegationSlow(gen, record, tstate);
        return NULL;
    }
    assert(record->count > 0 && record->count <= _Py_GEN_DELEGATION_MAX_MEMBERS);
    assert(record->recursion_debt == record->count);
    assert(record->links[record->count - 1].generator == gen);
    assert(record->links[record->count - 1].loop == NULL);
    /* RETURN already credited this child's one ordinary Python debit. */
    gen_delegation_begin(record);
    record->links[--record->count] = (_PyGenDelegationLink){0};
    record->recursion_debt--;
    if (record->count != 0) {
        _PyGenDelegationLink *tail = &record->links[record->count - 1];
        const _PyIRDelegationLoop *loop = tail->loop;
        PyGenObject *parent = tail->generator;
        assert(loop != NULL && parent->gi_delegation == record);
        assert(tstate->current_frame == &parent->gi_iframe);
        record->leaf = parent;
        tail->loop = NULL;
        _PyInterpreterFrame *frame = &parent->gi_iframe;
        frame->instr_ptr = frame->ir_words + loop->send;
        frame->return_pc = frame->ir_words + loop->send + 1;
        frame->return_slot = loop->transfer;
        frame->phase_state = _PyIR_PHASE_CHILD_WAIT;
        parent->gi_frame_state = FRAME_EXECUTING;
        assert(PyValue_IsNull(frame->base[loop->transfer]));
    }
    else {
        assert(record->root == gen);
    }
    _PyGen_ResetProfileAnchor(tstate);
    return record;
}

void
_PyGen_CommitDelegationReturnSlow(_PyGenDelegation *record, PyGenObject *gen)
{
    /* The caller has completed the child's ordinary state/exception unlink;
     * callbacks in retirement may now observe the new tail or dissolve it. */
    assert(record->sequence & 1);
    assert(record->recursion_debt == record->count);
    assert(gen->gi_delegation == record && gen->gi_frame_state == FRAME_CLEARED);
    assert(gen->gi_iframe.previous == NULL && gen->gi_exc_state.previous_item == NULL);
    /* A fresh stopped reader must see either odd membership or complete
     * ordinary CLEARED authority, never NULL membership with stale fields. */
    _Py_atomic_store_ptr_release(&gen->gi_delegation, NULL);
    if (record->count != 0) {
        gen_delegation_commit(record);
        return;
    }
    _Py_atomic_fence_release();
    _PyMem_RawFree(NULL, record->links);
    _PyMem_RawFree(NULL, record);
}
#endif


static const char *NON_INIT_CORO_MSG = "can't send non-None value to a "
                                 "just-started coroutine";

static const char *ASYNC_GEN_IGNORED_EXIT_MSG =
                                 "async generator ignored GeneratorExit";

/* Returns a borrowed reference */
static inline PyCodeObject *
_PyGen_GetCode(PyGenObject *gen) {
    return _PyFrame_GetCode(&gen->gi_iframe);
}

PyCodeObject *
PyGen_GetCode(PyGenObject *gen) {
    assert(PyGen_Check(gen));
    PyCodeObject *res = _PyGen_GetCode(gen);
    Py_INCREF(res);
    return res;
}

static int
gen_traverse(PyObject *self, visitproc visit, void *arg)
{
    PyGenObject *gen = _PyGen_CAST(self);
    Py_VISIT(gen->gi_name);
    Py_VISIT(gen->gi_qualname);
    if (_PyGen_GetEffectiveState(gen) != FRAME_CLEARED) {
        _PyInterpreterFrame *frame = &gen->gi_iframe;
        assert(frame->frame_obj == NULL ||
               frame->frame_obj->f_frame->owner == FRAME_OWNED_BY_GENERATOR);
        int err = _PyFrame_Traverse(frame, visit, arg);
        if (err) {
            return err;
        }
    }
    else {
        // We still need to visit the code object when the frame is cleared to
        // ensure that the independent code owner remains reachable.
        Py_VISIT(gen->gi_iframe.f_executable);
    }
    /* cr_origin holds only tuples, strings and ints, which cannot form a
       cycle, but the tracing mark must reach them. */
    if (PyCoro_CheckExact(self)) {
        Py_VISIT(((PyCoroObject *)self)->cr_origin_or_finalizer);
    }
    Py_VISIT(gen->gi_exc_state.exc_value);
    return 0;
}

static void
gen_finalize(PyObject *self)
{
    PyGenObject *gen = (PyGenObject *)self;
    _PyGen_MaterializeDelegation(gen, NULL);

    if (FRAME_STATE_FINISHED(gen->gi_frame_state)) {
        /* Generator isn't paused, so no need to close */
        return;
    }

    if (PyAsyncGen_CheckExact(self)) {
        PyAsyncGenObject *agen = (PyAsyncGenObject*)self;
        PyObject *finalizer = agen->ag_origin_or_finalizer;
        if (finalizer && !agen->ag_closed) {
            /* Save the current exception, if any. */
            PyObject *exc = PyErr_GetRaisedException();

            PyObject *res = PyObject_CallOneArg(finalizer, self);
            if (res == NULL) {
                PyErr_FormatUnraisable("Exception ignored while "
                                       "finalizing generator %R", self);
            }
            else {
                Py_DECREF(res);
            }
            /* Restore the saved exception. */
            PyErr_SetRaisedException(exc);
            return;
        }
    }

    /* Save the current exception, if any. */
    PyObject *exc = PyErr_GetRaisedException();

    /* If `gen` is a coroutine, and if it was never awaited on,
       issue a RuntimeWarning. */
    assert(_PyGen_GetCode(gen) != NULL);
    if (_PyGen_GetCode(gen)->co_flags & CO_COROUTINE &&
        gen->gi_frame_state == FRAME_CREATED)
    {
        _PyErr_WarnUnawaitedCoroutine((PyObject *)gen);
    }
    else {
        PyObject *res = gen_close((PyObject*)gen, NULL);
        if (res == NULL) {
            if (PyErr_Occurred()) {
                PyErr_FormatUnraisable("Exception ignored while "
                                       "closing generator %R", self);
            }
        }
        else {
            Py_DECREF(res);
        }
    }

    /* Restore the saved exception. */
    PyErr_SetRaisedException(exc);
}

static void
gen_clear_frame(PyGenObject *gen)
{
    assert(FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state) == FRAME_CLEARED);
    _PyInterpreterFrame *frame = &gen->gi_iframe;
    _PyThreadState_UpdateLastProfiledFrame(_PyThreadState_GET(), frame, frame->previous);
    frame->previous = NULL;
    (void)_PyFrame_ClearGenerator(gen, PyValue_NULL, _PyIR_RETIRE_HEAP_CLEAR);
}

int
_PyGen_ClearFrame(PyGenObject *gen)
{
    _PyGen_MaterializeDelegation(gen, NULL);
    int8_t frame_state = FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state);
    do {
        if (FRAME_STATE_FINISHED(frame_state)) {
            return 0;
        }
        else if (frame_state == FRAME_EXECUTING) {
            PyErr_SetString(PyExc_RuntimeError,
                            "cannot clear an executing frame");
            return -1;
        }
        else if (FRAME_STATE_SUSPENDED(frame_state)) {
            PyErr_SetString(PyExc_RuntimeError,
                            "cannot clear an suspended frame");
            return -1;
        }
        assert(frame_state == FRAME_CREATED);
    } while (!_Py_GEN_TRY_SET_FRAME_STATE(gen, frame_state, FRAME_CLEARED));

    if (_PyGen_GetCode(gen)->co_flags & CO_COROUTINE) {
        _PyErr_WarnUnawaitedCoroutine((PyObject *)gen);
    }
    gen_clear_frame(gen);
    return 0;
}

static void
gen_dealloc(PyObject *self)
{
    PyGenObject *gen = _PyGen_CAST(self);

    /* Weakref callbacks may inspect or resume a surviving interior member. */
    _PyGen_MaterializeDelegation(gen, NULL);

    _PyObject_GC_UNTRACK(gen);

    FT_CLEAR_WEAKREFS(self, gen->gi_weakreflist);

    _PyObject_GC_TRACK(self);

    if (PyObject_CallFinalizerFromDealloc(self))
        return;                     /* resurrected.  :( */

    _PyObject_GC_UNTRACK(self);
    if (PyAsyncGen_CheckExact(gen)) {
        /* We have to handle this case for asynchronous generators
           right here, because this code has to be between UNTRACK
           and GC_Del. */
        Py_CLEAR(((PyAsyncGenObject*)gen)->ag_origin_or_finalizer);
    }
    if (PyCoro_CheckExact(gen)) {
        Py_CLEAR(((PyCoroObject *)gen)->cr_origin_or_finalizer);
    }
    if (gen->gi_frame_state != FRAME_CLEARED) {
        gen->gi_frame_state = FRAME_CLEARED;
        gen_clear_frame(gen);
    }
    assert(gen->gi_exc_state.exc_value == NULL);
    Py_CLEAR(gen->gi_iframe.f_executable);
    Py_CLEAR(gen->gi_name);
    Py_CLEAR(gen->gi_qualname);

    PyObject_GC_Del(gen);
}

static void
gen_raise_already_executing_error(PyGenObject *gen)
{
    const char *msg = "generator already executing";
    if (PyCoro_CheckExact(gen)) {
        msg = "coroutine already executing";
    }
    else if (PyAsyncGen_CheckExact(gen)) {
        msg = "async generator already executing";
    }
    PyErr_SetString(PyExc_ValueError, msg);
}

/* The caller holds either a suspended read claim or the successful execution
 * claim whose saved state was delegated suspension. The selector reads only
 * the admitted instruction; keep the claim through reference acquisition. */
static PyObject *
gen_yieldfrom_ref(PyGenObject *gen, int8_t prior_state)
{
    assert(prior_state == FRAME_SUSPENDED_YIELD_FROM);
    assert(_PyGen_GetEffectiveState(gen) == FRAME_EXECUTING ||
           _PyGen_GetEffectiveState(gen) == FRAME_SUSPENDED_YIELD_FROM ||
           _PyGen_GetEffectiveState(gen) == FRAME_SUSPENDED_YIELD_FROM_LOCKED);
    _PyInterpreterFrame *frame = &gen->gi_iframe;
    int home = _PyIR_DelegatedReceiverHome(frame);
    if (home < 0) {
        PyErr_SetString(PyExc_SystemError, "invalid delegated generator suspension");
        return NULL;
    }
    PyValueBorrow receiver = PyValue_Borrow(frame->base[home]);
    assert(!PyValue_IsNull(receiver));
    return PyValue_AsPyObjectNew(receiver);
}

// Send 'arg' into 'gen', or with 'exc' throw the pending exception into it.
// The generator must be in the FRAME_EXECUTING state when this function is
// called. The result is {PYGEN_NEXT, v} for a yield of v, {PYGEN_RETURN, v}
// for a return of v, or {PYGEN_ERROR, PyValue_NULL} with an exception set.
// PyValue_NULL as 'arg' marks a call from an iternext slot, for which a
// generator's `return None` gives {PYGEN_RETURN, PyValue_NULL} (R11); a
// send gives None, as am_send does.
static _PyStatusValue
(gen_send_value_ex)(PyGenObject *gen, PyValueBorrow arg, int exc)
{
    assert(FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state) == FRAME_EXECUTING);

    PyThreadState *tstate = _PyThreadState_GET();
    _PyInterpreterFrame *frame = &gen->gi_iframe;

    /* arg goes to the slot of the yield that suspended the frame, or of
       the value that RETURN_GENERATOR returned */
    bool retained = false;
#ifndef Py_GIL_DISABLED
    retained = gen->gi_delegation != NULL;
    assert(!retained || (!exc && gen->gi_delegation->root == gen &&
           gen->gi_delegation->state == _Py_GEN_DELEGATION_ENTERING));
#endif
    if (!retained) {
        _PyFrame_SetReturnValue(frame,
                                PyValue_IsNull(arg) ? PyValue_None
                                                    : PyValue_DUP(arg));
    }

    _PyErr_StackItem *prev_exc_info = tstate->exc_info;
    gen->gi_exc_state.previous_item = prev_exc_info;
    tstate->exc_info = &gen->gi_exc_state;
    /* The entry frame carries its actual interpreter-exit continuation. */

    if (exc) {
        assert(_PyErr_Occurred(tstate));
        _PyErr_ChainStackItem();
    }

    EVAL_CALL_STAT_INC(EVAL_CALL_GENERATOR);
    PyValue result;
#ifndef Py_GIL_DISABLED
    if (retained) {
        result = _PyEval_EvalRetainedGenerator(tstate, frame);
    }
    else
#endif
    {
        result = _PyEval_EvalFrameValue(tstate, frame, exc);
    }
    assert(tstate->exc_info == prev_exc_info);
#ifndef Py_GIL_DISABLED
    assert(gen->gi_exc_state.previous_item == NULL);
    assert(frame->previous == NULL);
    assert(_PyGen_GetEffectiveState(gen) != FRAME_EXECUTING);
#endif

    // The generator_return_kind field is used to distinguish between a
    // yield and a return from within _PyEval_EvalFrameValue(). Earlier versions
    // of CPython (prior to 3.15) used gi_frame_state for this purpose, but
    // that requires the GIL for thread-safety.
    int return_kind = ((_PyThreadStateImpl *)tstate)->generator_return_kind;

    if (return_kind == GENERATOR_YIELD) {
        assert(!PyValue_IsNull(result) && !_PyErr_Occurred(tstate));
#ifndef Py_GIL_DISABLED
        assert(FRAME_STATE_SUSPENDED(_PyGen_GetEffectiveState(gen)));
#endif
        return (_PyStatusValue){PYGEN_NEXT, result};
    }

    assert(return_kind == GENERATOR_RETURN);
    assert(gen->gi_exc_state.exc_value == NULL);
    assert(FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state) == FRAME_CLEARED);

    if (PyValue_IsNull(result)) {
        assert(!PyErr_ExceptionMatches(PyExc_StopIteration));
        assert(!PyAsyncGen_CheckExact(gen) ||
            !PyErr_ExceptionMatches(PyExc_StopAsyncIteration));
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }

    /* The generator just returned (as opposed to yielding): it is
     * exhausted. */
    assert(PyValue_IsNone(result) || !PyAsyncGen_CheckExact(gen));
    if (PyValue_IsNone(result) && !PyAsyncGen_CheckExact(gen) &&
        PyValue_IsNull(arg))
    {
        /* No value if called by gen_iternext_value() */
        return (_PyStatusValue){PYGEN_RETURN, PyValue_NULL};
    }
    return (_PyStatusValue){PYGEN_RETURN, result};
}
#define gen_send_value_ex(GEN, ARG, EXC) \
    (gen_send_value_ex)(GEN, PyValue_Borrow(ARG), EXC)

// Set the generator 'gen' to the executing state and send 'arg' into it.
// See gen_send_value_ex() for details. An exhausted generator gives
// {PYGEN_RETURN, None} to a send and {PYGEN_RETURN, PyValue_NULL} to an
// iternext call.
static _PyStatusValue
(gen_send_value)(PyGenObject *gen, PyValueBorrow arg)
{
#ifndef Py_GIL_DISABLED
    if (gen_delegation_claim_native(_PyThreadState_GET(), gen, arg)) {
        return (gen_send_value_ex)(gen, arg, 0);
    }
#endif
    /* Retained entry intercepts before this ordinary execution claim. */
    _PyGen_MaterializeDelegation(gen, NULL);
    int8_t frame_state = FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state);
    do {
        if (frame_state == FRAME_CREATED && !PyValue_IsNull(arg) &&
            !PyValue_IsNone(arg))
        {
            const char *msg = "can't send non-None value to a "
                                "just-started generator";
            if (PyCoro_CheckExact(gen)) {
                msg = NON_INIT_CORO_MSG;
            }
            else if (PyAsyncGen_CheckExact(gen)) {
                msg = "can't send non-None value to a "
                        "just-started async generator";
            }
            PyErr_SetString(PyExc_TypeError, msg);
            return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
        }
        if (frame_state == FRAME_EXECUTING) {
            gen_raise_already_executing_error(gen);
            return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
        }
        if (FRAME_STATE_FINISHED(frame_state)) {
            if (PyCoro_CheckExact(gen)) {
                /* `gen` is an exhausted coroutine: raise an error,
                except when called from gen_close(), which should
                always be a silent method. */
                PyErr_SetString(
                    PyExc_RuntimeError,
                    "cannot reuse already awaited coroutine");
                return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
            }
            /* `gen` is an exhausted generator:
            only return value if called from send(). */
            return (_PyStatusValue){
                PYGEN_RETURN, PyValue_IsNull(arg) ? PyValue_NULL
                                                  : PyValue_None};
        }

        assert((frame_state == FRAME_CREATED) ||
               FRAME_STATE_SUSPENDED(frame_state));
    } while (!_Py_GEN_TRY_SET_FRAME_STATE(gen, frame_state, FRAME_EXECUTING));

    return gen_send_value_ex(gen, arg, 0);
}
#define gen_send_value(GEN, ARG) (gen_send_value)(GEN, PyValue_Borrow(ARG))

/* The value send slot of generators, coroutines and async generators. */
static _PyStatusValue
gen_am_send_value(PyObject *self, PyValueBorrow arg)
{
    return gen_send_value(_PyGen_CAST(self), arg);
}

_Py_VALUE_THUNK_SEND(PyGen_am_send, gen_am_send_value)

/* The object of an owned value, for an object-form result: an inline value
   is boxed, which can fail. PyValue_NULL gives NULL. */
static inline PyObject *
gen_value_as_object(PyValue value)
{
    if (PyValue_IsNull(value)) {
        return NULL;
    }
    if (PyValue_IsInline(value)) {
        // An inline value owns nothing, so there is nothing to release.
        return _PyValue_AsObjectAt(value, BOX_SITE_ITERATION);
    }
    return PyValue_AsKnownObjectSteal(value);
}

/* The object result of send() and throw() for r: the yielded value, or
   NULL with StopIteration(value) set for a return (StopAsyncIteration for
   an async generator). An end with no value, which only an iternext-mode
   call gives, is NULL with nothing set. */
static PyObject *
gen_send_result(PyGenObject *gen, _PyStatusValue r)
{
    if (r.status != PYGEN_RETURN || PyValue_IsNull(r.value)) {
        return gen_value_as_object(r.value);
    }
    if (PyAsyncGen_CheckExact(gen)) {
        assert(PyValue_IsNone(r.value));
        PyErr_SetNone(PyExc_StopAsyncIteration);
    }
    else if (PyValue_IsNone(r.value)) {
        PyErr_SetNone(PyExc_StopIteration);
    }
    else {
        _PyGen_SetStopIterationValue(r.value);
    }
    PyValue_CLOSE(r.value);
    return NULL;
}

PyDoc_STRVAR(send_doc,
"send(value) -> send 'value' into generator,\n\
return next yielded value or raise StopIteration.");

static PyObject *
gen_send(PyObject *op, PyObject *arg)
{
    PyGenObject *gen = _PyGen_CAST(op);
    return gen_send_result(gen, gen_send_value(gen, _Py_VALUE_ARG(arg)));
}

PyDoc_STRVAR(close_doc,
"close() -> raise GeneratorExit inside generator.");

/*
 *   This helper function is used by gen_close and gen_throw to
 *   close a subiterator being delegated to by yield-from.
 */

static int
gen_close_iter(PyObject *yf)
{
    PyObject *retval = NULL;

    if (PyGen_CheckExact(yf) || PyCoro_CheckExact(yf)) {
        retval = gen_close((PyObject *)yf, NULL);
        if (retval == NULL)
            return -1;
    }
    else {
        PyObject *meth;
        if (PyObject_GetOptionalAttr(yf, &_Py_ID(close), &meth) < 0) {
            PyErr_FormatUnraisable("Exception ignored while "
                                   "closing generator %R", yf);
        }
        if (meth) {
            retval = _PyObject_CallNoArgs(meth);
            Py_DECREF(meth);
            if (retval == NULL)
                return -1;
        }
    }
    Py_XDECREF(retval);
    return 0;
}

static inline bool
is_resume(_PyInstr *instr)
{
    int code = IR_HANDLER(FT_ATOMIC_LOAD_UINT64_RELAXED(*instr));
    return (
        code == RESUME ||
        code == INSTRUMENTED_RESUME
    );
}

static PyObject *
gen_close(PyObject *self, PyObject *args)
{
    PyGenObject *gen = _PyGen_CAST(self);
    _PyGen_MaterializeDelegation(gen, NULL);

    int8_t frame_state = FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state);
    do {
        if (frame_state == FRAME_CREATED) {
            // && (1) to avoid -Wunreachable-code warning on Clang
            if (!_Py_GEN_TRY_SET_FRAME_STATE(gen, frame_state, FRAME_CLEARED) && (1)) {
                continue;
            }
            gen_clear_frame(gen);
            Py_RETURN_NONE;
        }

        if (FRAME_STATE_FINISHED(frame_state)) {
            Py_RETURN_NONE;
        }

        if (frame_state == FRAME_EXECUTING) {
            gen_raise_already_executing_error(gen);
            return NULL;
        }

        assert(FRAME_STATE_SUSPENDED(frame_state));
    } while (!_Py_GEN_TRY_SET_FRAME_STATE(gen, frame_state, FRAME_EXECUTING));

    int err = 0;
    _PyInterpreterFrame *frame = &gen->gi_iframe;
    if (frame_state == FRAME_SUSPENDED_YIELD_FROM) {
        PyObject *yf = gen_yieldfrom_ref(gen, frame_state);
        if (yf == NULL) {
            FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, frame_state);
            return NULL;
        }
        err = gen_close_iter(yf);
        Py_DECREF(yf);
    }

    if (is_resume(frame->instr_ptr)) {
        bool no_unwind_tools = _PyEval_NoToolsForUnwind(_PyThreadState_GET(), frame);
        /* We can safely ignore the outermost try block
         * as it is automatically generated to handle
         * StopIteration. */
        int oparg = _PyCode_InstrOparg(_PyFrame_GetCode(frame),
                                       _PyFrame_InstrOffset(frame, frame->instr_ptr));
        if (oparg & RESUME_OPARG_DEPTH1_MASK && no_unwind_tools) {
            // RESUME after YIELD_VALUE and exception depth is 1
            assert((oparg & RESUME_OPARG_LOCATION_MASK) != RESUME_AT_FUNC_START);
            FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, FRAME_CLEARED);
            gen_clear_frame(gen);
            Py_RETURN_NONE;
        }
    }
    if (err == 0) {
        PyErr_SetNone(PyExc_GeneratorExit);
    }

    _PyStatusValue r = gen_send_value_ex(gen, PyValue_None, 1);
    if (r.status == PYGEN_RETURN) {
        // the generator returned a value while closing, return the value here
        assert(!PyErr_Occurred());
        return gen_value_as_object(r.value);
    }
    else if (r.status == PYGEN_NEXT) {
        const char *msg = "generator ignored GeneratorExit";
        if (PyCoro_CheckExact(gen)) {
            msg = "coroutine ignored GeneratorExit";
        } else if (PyAsyncGen_CheckExact(gen)) {
            msg = ASYNC_GEN_IGNORED_EXIT_MSG;
        }
        PyValue_CLOSE(r.value);
        PyErr_SetString(PyExc_RuntimeError, msg);
        return NULL;
    }
    assert(PyErr_Occurred());

    if (PyErr_ExceptionMatches(PyExc_GeneratorExit)) {
        PyErr_Clear();          /* ignore this error */
        Py_RETURN_NONE;
    }
    return NULL;
}

// Set an exception for a gen.throw() call.
// Return 0 on success, -1 on failure.
int
_PyGen_SetException(PyObject *typ, PyObject *val, PyObject *tb)
{
    /* First, check the traceback argument, replacing None with
       NULL. */
    if (tb == Py_None) {
        tb = NULL;
    }
    else if (tb != NULL && !PyTraceBack_Check(tb)) {
        PyErr_SetString(PyExc_TypeError,
            "throw() third argument must be a traceback object");
        return -1;
    }

    Py_INCREF(typ);
    Py_XINCREF(val);
    Py_XINCREF(tb);

    if (PyExceptionClass_Check(typ)) {
        PyErr_NormalizeException(&typ, &val, &tb);
    }
    else if (PyExceptionInstance_Check(typ)) {
        /* Raising an instance.  The value should be a dummy. */
        if (val && val != Py_None) {
            PyErr_SetString(PyExc_TypeError,
              "instance exception may not have a separate value");
            goto failed_throw;
        }
        else {
            /* Normalize to raise <class>, <instance> */
            Py_XSETREF(val, typ);
            typ = Py_NewRef(PyExceptionInstance_Class(typ));

            if (tb == NULL)
                /* Returns NULL if there's no traceback */
                tb = PyException_GetTraceback(val);
        }
    }
    else {
        /* Not something you can raise.  throw() fails. */
        PyErr_Format(PyExc_TypeError,
                     "exceptions must be classes or instances "
                     "deriving from BaseException, not %s",
                     Py_TYPE(typ)->tp_name);
            goto failed_throw;
    }

    PyErr_Restore(typ, val, tb);
    return 0;

failed_throw:
    /* Didn't use our arguments, so restore their original refcounts */
    Py_DECREF(typ);
    Py_XDECREF(val);
    Py_XDECREF(tb);
    return -1;
}

static PyObject *
gen_throw_current_exception(PyGenObject *gen)
{
    assert(FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state) == FRAME_EXECUTING);

    return gen_send_result(gen, gen_send_value_ex(gen, PyValue_None, 1));
}

PyDoc_STRVAR(throw_doc,
"throw(value)\n\
throw(type[,value[,tb]])\n\
\n\
Raise exception in generator, return next yielded value or raise\n\
StopIteration.\n\
the (type, val, tb) signature is deprecated, \n\
and may be removed in a future version of Python.");

static PyObject *
_gen_throw(PyGenObject *gen, int close_on_genexit,
           PyObject *typ, PyObject *val, PyObject *tb)
{
    _PyGen_MaterializeDelegation(gen, NULL);
    int8_t frame_state = FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state);
    do {
        if (frame_state == FRAME_EXECUTING) {
            gen_raise_already_executing_error(gen);
            return NULL;
        }

        if (FRAME_STATE_FINISHED(frame_state)) {
            if (PyCoro_CheckExact(gen)) {
                /* `gen` is an exhausted coroutine: raise an error */
                PyErr_SetString(
                    PyExc_RuntimeError,
                    "cannot reuse already awaited coroutine");
                return NULL;
            }
            _PyGen_SetException(typ, val, tb);
            return NULL;
        }

        assert((frame_state == FRAME_CREATED) ||
               FRAME_STATE_SUSPENDED(frame_state));
    } while (!_Py_GEN_TRY_SET_FRAME_STATE(gen, frame_state, FRAME_EXECUTING));

    if (frame_state == FRAME_SUSPENDED_YIELD_FROM) {
        _PyInterpreterFrame *frame = &gen->gi_iframe;
        PyObject *yf = gen_yieldfrom_ref(gen, frame_state);
        if (yf == NULL) {
            FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, frame_state);
            return NULL;
        }
        PyObject *ret;
        int err;
        if (PyErr_GivenExceptionMatches(typ, PyExc_GeneratorExit) &&
            close_on_genexit
        ) {
            /* Asynchronous generators *should not* be closed right away.
               We have to allow some awaits to work it through, hence the
               `close_on_genexit` parameter here.
            */
            err = gen_close_iter(yf);
            Py_DECREF(yf);
            if (err < 0) {
                return gen_throw_current_exception(gen);
            }
            goto throw_here;
        }
        PyThreadState *tstate = _PyThreadState_GET();
        assert(tstate != NULL);
        if (PyGen_CheckExact(yf) || PyCoro_CheckExact(yf)) {
            /* `yf` is a generator or a coroutine. */

            /* Link frame into the stack to enable complete backtraces. */
            /* XXX We should probably be updating the current frame somewhere in
               ceval.c. */
            _PyInterpreterFrame *prev = tstate->current_frame;
            frame->previous = prev;
            tstate->current_frame = frame;
            /* Close the generator that we are currently iterating with
               'yield from' or awaiting on with 'await'. */
            ret = _gen_throw((PyGenObject *)yf, close_on_genexit,
                             typ, val, tb);
            _PyThreadState_UpdateLastProfiledFrame(tstate, frame, prev);
            tstate->current_frame = prev;
            frame->previous = NULL;
        }
        else {
            /* `yf` is an iterator or a coroutine-like object. */
            PyObject *meth;
            if (PyObject_GetOptionalAttr(yf, &_Py_ID(throw), &meth) < 0) {
                Py_DECREF(yf);
                FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, frame_state);
                return NULL;
            }
            if (meth == NULL) {
                Py_DECREF(yf);
                goto throw_here;
            }

            _PyInterpreterFrame *prev = tstate->current_frame;
            frame->previous = prev;
            tstate->current_frame = frame;
            ret = PyObject_CallFunctionObjArgs(meth, typ, val, tb, NULL);
            _PyThreadState_UpdateLastProfiledFrame(tstate, frame, prev);
            tstate->current_frame = prev;
            frame->previous = NULL;
            Py_DECREF(meth);
        }
        Py_DECREF(yf);
        if (!ret) {
            return gen_throw_current_exception(gen);
        }
        FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, frame_state);
        return ret;
    }

throw_here:
    assert(FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state) == FRAME_EXECUTING);
    if (_PyGen_SetException(typ, val, tb) < 0) {
        FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, frame_state);
        return NULL;
    }
    return gen_throw_current_exception(gen);
}


static PyObject *
gen_throw(PyObject *op, PyObject *const *args, Py_ssize_t nargs)
{
    PyGenObject *gen = _PyGen_CAST(op);
    PyObject *typ;
    PyObject *tb = NULL;
    PyObject *val = NULL;

    if (!_PyArg_CheckPositional("throw", nargs, 1, 3)) {
        return NULL;
    }
    if (nargs > 1) {
        if (PyErr_WarnEx(PyExc_DeprecationWarning,
                            "the (type, exc, tb) signature of throw() is deprecated, "
                            "use the single-arg signature instead.",
                            1) < 0) {
            return NULL;
        }
    }
    typ = args[0];
    if (nargs == 3) {
        val = args[1];
        tb = args[2];
    }
    else if (nargs == 2) {
        val = args[1];
    }
    return _gen_throw(gen, 1, typ, val, tb);
}


/* The value iternext slot of generators (R11): a `return None` ends with
   PyValue_NULL; the thunk raises StopIteration(v) for a `return v`. */
static _PyStatusValue
gen_iternext_value(PyObject *self)
{
    assert(PyGen_CheckExact(self) || PyCoro_CheckExact(self));
    return gen_send_value(_PyGen_CAST(self), PyValue_NULL);
}

_Py_VALUE_THUNK_ITERNEXT(gen_iternext, gen_iternext_value)

/*
 * Set StopIteration with specified value.  Value can be arbitrary object
 * or PyValue_NULL, for a StopIteration with no arguments.
 *
 * Returns 0 if StopIteration is set and -1 if any other exception is set.
 */
int
(_PyGen_SetStopIterationValue)(PyValueBorrow value)
{
    assert(!PyErr_Occurred());
    // Construct an exception instance manually with PyObject_Call()
    // but use PyErr_SetRaisedException() instead of PyErr_SetObject() as
    // PyErr_SetObject(exc_type, value) has a fast path when 'value'
    // is a tuple, where the value of the StopIteration exception would be
    // set to 'value[0]' instead of 'value'. The arguments tuple holds the
    // word, so StopIteration's init makes the only box of an inline value.
    PyObject *exc;
    if (PyValue_IsNull(value)) {
        exc = PyObject_CallNoArgs(PyExc_StopIteration);
    }
    else {
        PyValue item = PyValue_DUP(value);
        PyObject *args = _PyTuple_FromValueStealOnSuccess(&item, 1);
        if (args == NULL) {
            PyValue_CLOSE(item);
            return -1;
        }
        exc = PyObject_Call(PyExc_StopIteration, args, NULL);
        Py_DECREF(args);
    }
    if (exc == NULL) {
        return -1;
    }
    PyErr_SetRaisedException(exc /* stolen */);
    return 0;
}

/*
 *   If StopIteration exception is set, fetches and clears it and returns
 *   its 'value' attribute if any, otherwise returns None.
 *
 *   Returns None if no exception is set. If any other exception is set,
 *   returns PyValue_NULL and leaves the exception.
 */

PyValue
_PyGen_FetchStopIterationValue(void)
{
    PyValue value = PyValue_NULL;
    if (PyErr_ExceptionMatches(PyExc_StopIteration)) {
        PyObject *exc = PyErr_GetRaisedException();
        value = PyValue_XDUP(((PyStopIterationObject *)exc)->value);
        Py_DECREF(exc);
    } else if (PyErr_Occurred()) {
        return PyValue_NULL;
    }
    if (PyValue_IsNull(value)) {
        return PyValue_None;
    }
    return value;
}

static PyObject *
gen_repr(PyObject *self)
{
    PyGenObject *gen = _PyGen_CAST(self);
    return PyUnicode_FromFormat("<generator object %S at %p>",
                                gen->gi_qualname, gen);
}

static PyObject *
gen_get_name(PyObject *self, void *Py_UNUSED(ignored))
{
    PyGenObject *op = _PyGen_CAST(self);
    PyObject *name = FT_ATOMIC_LOAD_PTR_ACQUIRE(op->gi_name);
    return Py_NewRef(name);
}

static int
gen_set_name(PyObject *self, PyObject *value, void *Py_UNUSED(ignored))
{
    PyGenObject *op = _PyGen_CAST(self);
    /* Not legal to del gen.gi_name or to set it to anything
     * other than a string object. */
    if (value == NULL || !PyUnicode_Check(value)) {
        PyErr_SetString(PyExc_TypeError,
                        "__name__ must be set to a string object");
        return -1;
    }
    Py_BEGIN_CRITICAL_SECTION(self);
    // gh-133931: To prevent use-after-free from other threads that reference
    // the gi_name.
    _PyObject_XSetRefDelayed(&op->gi_name, Py_NewRef(value));
    Py_END_CRITICAL_SECTION();
    return 0;
}

static PyObject *
gen_get_qualname(PyObject *self, void *Py_UNUSED(ignored))
{
    PyGenObject *op = _PyGen_CAST(self);
    PyObject *qualname = FT_ATOMIC_LOAD_PTR_ACQUIRE(op->gi_qualname);
    return Py_NewRef(qualname);
}

static int
gen_set_qualname(PyObject *self, PyObject *value, void *Py_UNUSED(ignored))
{
    PyGenObject *op = _PyGen_CAST(self);
    /* Not legal to del gen.__qualname__ or to set it to anything
     * other than a string object. */
    if (value == NULL || !PyUnicode_Check(value)) {
        PyErr_SetString(PyExc_TypeError,
                        "__qualname__ must be set to a string object");
        return -1;
    }
    Py_BEGIN_CRITICAL_SECTION(self);
    // gh-133931: To prevent use-after-free from other threads that reference
    // the gi_qualname.
    _PyObject_XSetRefDelayed(&op->gi_qualname, Py_NewRef(value));
    Py_END_CRITICAL_SECTION();
    return 0;
}

static PyObject *
gen_getyieldfrom(PyObject *self, void *Py_UNUSED(ignored))
{
    PyGenObject *gen = _PyGen_CAST(self);
    int8_t frame_state = _PyGen_GetEffectiveState(gen);
#ifdef Py_GIL_DISABLED
    for (;;) {
        if (frame_state == FRAME_SUSPENDED_YIELD_FROM_LOCKED) {
            _Py_yield();
            frame_state = FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state);
            continue;
        }
        if (frame_state != FRAME_SUSPENDED_YIELD_FROM) {
            Py_RETURN_NONE;
        }
        if (_Py_GEN_TRY_SET_FRAME_STATE(gen, frame_state,
                                        FRAME_SUSPENDED_YIELD_FROM_LOCKED))
        {
            break;
        }
    }
    PyObject *result = gen_yieldfrom_ref(gen, FRAME_SUSPENDED_YIELD_FROM);
    FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, FRAME_SUSPENDED_YIELD_FROM);
    return result;
#else
    if (frame_state != FRAME_SUSPENDED_YIELD_FROM) {
        Py_RETURN_NONE;
    }
    return gen_yieldfrom_ref(gen, frame_state);
#endif
}


static PyObject *
gen_getrunning(PyObject *self, void *Py_UNUSED(ignored))
{
    PyGenObject *gen = _PyGen_CAST(self);
    int8_t frame_state = _PyGen_GetEffectiveState(gen);
    return frame_state == FRAME_EXECUTING ? Py_True : Py_False;
}

static PyObject *
gen_getsuspended(PyObject *self, void *Py_UNUSED(ignored))
{
    PyGenObject *gen = _PyGen_CAST(self);
    int8_t frame_state = _PyGen_GetEffectiveState(gen);
    return FRAME_STATE_SUSPENDED(frame_state) ? Py_True : Py_False;
}

static PyObject *
gen_getstate(PyObject *self, void *Py_UNUSED(ignored))
{
    PyGenObject *gen = _PyGen_CAST(self);
    int8_t frame_state = _PyGen_GetEffectiveState(gen);

    static PyObject *const state_strings[] = {
        [FRAME_CREATED] = &_Py_ID(GEN_CREATED),
        [FRAME_SUSPENDED] = &_Py_ID(GEN_SUSPENDED),
        [FRAME_SUSPENDED_YIELD_FROM] = &_Py_ID(GEN_SUSPENDED),
        [FRAME_SUSPENDED_YIELD_FROM_LOCKED] = &_Py_ID(GEN_SUSPENDED),
        [FRAME_EXECUTING] = &_Py_ID(GEN_RUNNING),
        [FRAME_CLEARED] = &_Py_ID(GEN_CLOSED),
    };

    assert(frame_state >= 0 &&
           (size_t)frame_state < Py_ARRAY_LENGTH(state_strings));
    return state_strings[frame_state];
}

static PyObject *
_gen_getframe(PyGenObject *gen, const char *const name)
{
    if (PySys_Audit("object.__getattr__", "Os", gen, name) < 0) {
        return NULL;
    }
    _PyGen_MaterializeDelegation(gen, NULL);
    int8_t frame_state = FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state);
    if (FRAME_STATE_FINISHED(frame_state)) {
        Py_RETURN_NONE;
    }
    PyObject *frame = NULL;
    Py_BEGIN_CRITICAL_SECTION(gen);
    frame_state = FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state);
    if (FRAME_STATE_FINISHED(frame_state)) {
        frame = Py_None;
    }
    else {
        frame = _Py_XNewRef((PyObject *)_PyFrame_GetFrameObject(&gen->gi_iframe));
    }
    Py_END_CRITICAL_SECTION();
    return frame;
}

static PyObject *
gen_getframe(PyObject *self, void *Py_UNUSED(ignored))
{
    PyGenObject *gen = _PyGen_CAST(self);
    return _gen_getframe(gen, "gi_frame");
}

static PyObject *
_gen_getcode(PyGenObject *gen, const char *const name)
{
    if (PySys_Audit("object.__getattr__", "Os", gen, name) < 0) {
        return NULL;
    }
    return Py_NewRef(_PyGen_GetCode(gen));
}

static PyObject *
gen_getcode(PyObject *self, void *Py_UNUSED(ignored))
{
    PyGenObject *gen = _PyGen_CAST(self);
    return _gen_getcode(gen, "gi_code");
}

static PyGetSetDef gen_getsetlist[] = {
    {"__name__", gen_get_name, gen_set_name,
     PyDoc_STR("name of the generator")},
    {"__qualname__", gen_get_qualname, gen_set_qualname,
     PyDoc_STR("qualified name of the generator")},
    {"gi_yieldfrom", gen_getyieldfrom, NULL,
     PyDoc_STR("object being iterated by yield from, or None")},
    {"gi_running", gen_getrunning, NULL, NULL},
    {"gi_frame", gen_getframe,  NULL, NULL},
    {"gi_suspended", gen_getsuspended,  NULL, NULL},
    {"gi_code", gen_getcode,  NULL, NULL},
    {"gi_state", gen_getstate, NULL,
     PyDoc_STR("state of the generator")},
    {NULL} /* Sentinel */
};

static PyMemberDef gen_memberlist[] = {
    {NULL}      /* Sentinel */
};

static PyObject *
gen_sizeof(PyObject *op, PyObject *Py_UNUSED(ignored))
{
    PyGenObject *gen = _PyGen_CAST(op);
    Py_ssize_t res;
    res = offsetof(PyGenObject, gi_iframe) + offsetof(_PyInterpreterFrame, owned_slots);
    PyCodeObject *code = _PyGen_GetCode(gen);
    res += _PyFrame_NumSlotsForCodeObject(code) * sizeof(PyObject *);
    return PyLong_FromSsize_t(res);
}

PyDoc_STRVAR(sizeof__doc__,
"gen.__sizeof__() -> size of gen in memory, in bytes");

static PyMethodDef gen_methods[] = {
    {"send", gen_send, METH_O, send_doc},
    {"throw", _PyCFunction_CAST(gen_throw), METH_FASTCALL, throw_doc},
    {"close", gen_close, METH_NOARGS, close_doc},
    {"__sizeof__", gen_sizeof, METH_NOARGS, sizeof__doc__},
    {"__class_getitem__", Py_GenericAlias, METH_O|METH_CLASS,
     PyDoc_STR("generators are generic over the types of their yield, send, and return values")},
    {NULL, NULL}        /* Sentinel */
};

static PyAsyncMethods gen_as_async = {
    0,                                          /* am_await */
    0,                                          /* am_aiter */
    0,                                          /* am_anext */
    PyGen_am_send,                              /* am_send  */
};


PyTypeObject PyGen_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "generator",                                /* tp_name */
    offsetof(PyGenObject, gi_iframe.owned_slots), /* tp_basicsize */
    sizeof(PyObject *),                         /* tp_itemsize */
    /* methods */
    gen_dealloc,                                /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    &gen_as_async,                              /* tp_as_async */
    gen_repr,                                   /* tp_repr */
    0,                                          /* tp_as_number */
    0,                                          /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    0,                                          /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,    /* tp_flags */
    0,                                          /* tp_doc */
    gen_traverse,                               /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    offsetof(PyGenObject, gi_weakreflist),      /* tp_weaklistoffset */
    PyObject_SelfIter,                          /* tp_iter */
    gen_iternext,                               /* tp_iternext */
    gen_methods,                                /* tp_methods */
    gen_memberlist,                             /* tp_members */
    gen_getsetlist,                             /* tp_getset */
    0,                                          /* tp_base */
    0,                                          /* tp_dict */

    0,                                          /* tp_descr_get */
    0,                                          /* tp_descr_set */
    0,                                          /* tp_dictoffset */
    0,                                          /* tp_init */
    0,                                          /* tp_alloc */
    0,                                          /* tp_new */
    0,                                          /* tp_free */
    0,                                          /* tp_is_gc */
    0,                                          /* tp_bases */
    0,                                          /* tp_mro */
    0,                                          /* tp_cache */
    0,                                          /* tp_subclasses */
    0,                                          /* tp_weaklist */
    0,                                          /* tp_del */
    0,                                          /* tp_version_tag */
    gen_finalize,                               /* tp_finalize */
    .tp_value = {
        .iternext = _Py_VALUE_SLOT_INIT(iternext, gen_iternext_value),
        .send = _Py_VALUE_SLOT_INIT(send, gen_am_send_value),
    },
};

static PyObject *
make_gen(PyTypeObject *type, PyFunctionObject *func, PyCodeObject *code)
{
    int slots = _PyFrame_NumSlotsForCodeObject(code);
    PyGenObject *gen = PyObject_GC_NewVar(PyGenObject, type, slots);
    if (gen == NULL) {
        return NULL;
    }
    gen->gi_delegation = NULL;
    gen->gi_frame_state = FRAME_CLEARED;
    gen->gi_weakreflist = NULL;
    gen->gi_exc_state.exc_value = NULL;
    gen->gi_exc_state.previous_item = NULL;
    gen->gi_iframe.f_executable = NULL;
    PyObject *name = FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_name);
    assert(name != NULL);
    gen->gi_name = Py_NewRef(name);
    PyObject *qualname = FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname);
    assert(qualname != NULL);
    gen->gi_qualname = Py_NewRef(qualname);
    _PyObject_GC_TRACK(gen);
    return (PyObject *)gen;
}

PyObject *
_Py_MakeCoro(PyFunctionObject *func, PyCodeObject *code)
{
    /* The executing frame pins code independently of mutable func_code. */
    int coro_flags = code->co_flags &
        (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR);
    assert(coro_flags);
    if (coro_flags == CO_GENERATOR) {
        return make_gen(&PyGen_Type, func, code);
    }
    if (coro_flags == CO_ASYNC_GENERATOR) {
        PyAsyncGenObject *ag;
        ag = (PyAsyncGenObject *)make_gen(&PyAsyncGen_Type, func, code);
        if (ag == NULL) {
            return NULL;
        }
        ag->ag_origin_or_finalizer = NULL;
        ag->ag_closed = 0;
        ag->ag_hooks_inited = 0;
        ag->ag_running_async = 0;
        return (PyObject*)ag;
    }

    assert (coro_flags == CO_COROUTINE);
    PyObject *coro = make_gen(&PyCoro_Type, func, code);
    if (!coro) {
        return NULL;
    }
    PyThreadState *tstate = _PyThreadState_GET();
    int origin_depth = tstate->coroutine_origin_tracking_depth;

    if (origin_depth == 0) {
        ((PyCoroObject *)coro)->cr_origin_or_finalizer = NULL;
    } else {
        _PyInterpreterFrame *frame = tstate->current_frame;
        assert(frame);
        assert(_PyFrame_IsIncomplete(frame));
        frame = _PyFrame_GetFirstComplete(frame->previous);
        PyObject *cr_origin = _PyCoro_ComputeOrigin(origin_depth, frame);
        ((PyCoroObject *)coro)->cr_origin_or_finalizer = cr_origin;
        if (!cr_origin) {
            Py_DECREF(coro);
            return NULL;
        }
    }
    return coro;
}

static PyObject *
gen_new_with_qualname(PyTypeObject *type, PyFrameObject *f,
                      PyObject *name, PyObject *qualname)
{
    PyCodeObject *code = _PyFrame_GetCode(f->f_frame);
    int size = code->co_nlocalsplus + code->co_stacksize;
    PyGenObject *gen = PyObject_GC_NewVar(PyGenObject, type, size);
    if (gen == NULL) {
        Py_DECREF(f);
        return NULL;
    }
    gen->gi_delegation = NULL;
    PyObject *origin = NULL;
    if (type == &PyCoro_Type) {
        int depth = _PyThreadState_GET()->coroutine_origin_tracking_depth;
        if (depth != 0) {
            origin = _PyCoro_ComputeOrigin(depth, _PyEval_GetFrame());
            if (origin == NULL) {
                PyObject_GC_Del(gen);
                Py_DECREF(f);
                return NULL;
            }
        }
    }
    /* Copy the frame */
    assert(f->f_frame->frame_obj == NULL);
    assert(f->f_frame->owner == FRAME_OWNED_BY_FRAME_OBJECT);
    _PyInterpreterFrame *frame = &gen->gi_iframe;
    Py_BEGIN_CRITICAL_SECTION(f);
    /* Like RETURN_GENERATOR, discard the first None input instead of using
     * the ordinary frame initializer's default slot zero. */
    f->f_frame->return_slot = IR_NO_DST;
    _PyIRHomeView copy_view;
    _PyIRHomeAuthority copy_authority =
        _PyFrame_GetCopyViewUnderNullControl(f->f_frame, &copy_view);
    _PyFrame_Copy((_PyInterpreterFrame *)f->_f_frame_data, frame,
                  &copy_view, copy_authority);
    gen->gi_frame_state = FRAME_CREATED;
    frame->frame_obj = (PyFrameObject *)Py_NewRef(f);
    frame->owner = FRAME_OWNED_BY_GENERATOR;
    f->f_capture = copy_view;
    f->f_capture_authority = (uint8_t)copy_authority;
    assert(frame->phase_state == 0 ||
           frame->phase_state == _PyIR_PHASE_YIELD_DELEGATED);
    frame->phase_state = _PyIR_PHASE_CAPTURED |
        (frame->phase_state & _PyIR_PHASE_YIELD_DELEGATED);
    assert(PyObject_GC_IsTracked((PyObject *)f));
    gen->gi_weakreflist = NULL;
    gen->gi_exc_state.exc_value = NULL;
    gen->gi_exc_state.previous_item = NULL;
    gen->gi_origin_or_finalizer = origin;
    gen->gi_closed = 0;
    gen->gi_hooks_inited = 0;
    gen->gi_running_async = 0;
    if (name != NULL)
        gen->gi_name = Py_NewRef(name);
    else
        gen->gi_name = Py_NewRef(_PyGen_GetCode(gen)->co_name);
    if (qualname != NULL)
        gen->gi_qualname = Py_NewRef(qualname);
    else
        gen->gi_qualname = Py_NewRef(_PyGen_GetCode(gen)->co_qualname);
    f->f_frame = frame;
    _PyObject_GC_TRACK(gen);
    Py_END_CRITICAL_SECTION();
    Py_DECREF(f);
    return (PyObject *)gen;
}

PyObject *
PyGen_NewWithQualName(PyFrameObject *f, PyObject *name, PyObject *qualname)
{
    return gen_new_with_qualname(&PyGen_Type, f, name, qualname);
}

PyObject *
PyGen_New(PyFrameObject *f)
{
    return gen_new_with_qualname(&PyGen_Type, f, NULL, NULL);
}

/* Coroutine Object */

typedef struct {
    PyObject_HEAD
    PyCoroObject *cw_coroutine;
} PyCoroWrapper;

#define _PyCoroWrapper_CAST(op) \
    (assert(Py_IS_TYPE((op), &_PyCoroWrapper_Type)), \
     _Py_CAST(PyCoroWrapper*, (op)))


static int
gen_is_coroutine(PyObject *o)
{
    if (PyGen_CheckExact(o)) {
        PyCodeObject *code = _PyGen_GetCode((PyGenObject*)o);
        if (code->co_flags & CO_ITERABLE_COROUTINE) {
            return 1;
        }
    }
    return 0;
}

/*
 *   This helper function returns an awaitable for `o`:
 *     - `o` if `o` is a coroutine-object;
 *     - `type(o)->tp_as_async->am_await(o)`
 *
 *   Raises a TypeError if it's not possible to return
 *   an awaitable and returns NULL.
 */
PyObject *
_PyCoro_GetAwaitableIter(PyObject *o)
{
    unaryfunc getter = NULL;
    PyTypeObject *ot;

    if (PyCoro_CheckExact(o) || gen_is_coroutine(o)) {
        /* 'o' is a coroutine. */
        return Py_NewRef(o);
    }

    ot = Py_TYPE(o);
    if (ot->tp_as_async != NULL) {
        getter = ot->tp_as_async->am_await;
    }
    if (getter != NULL) {
        PyObject *res = (*getter)(o);
        if (res != NULL) {
            if (PyCoro_CheckExact(res) || gen_is_coroutine(res)) {
                /* __await__ must return an *iterator*, not
                   a coroutine or another awaitable (see PEP 492) */
                PyErr_Format(PyExc_TypeError,
                             "%T.__await__() must return an iterator, "
                             "not coroutine", o);
                Py_CLEAR(res);
            } else if (!PyIter_Check(res)) {
                PyErr_Format(PyExc_TypeError,
                             "%T.__await__() must return an iterator, "
                             "not %T", o, res);
                Py_CLEAR(res);
            }
        }
        return res;
    }

    PyErr_Format(PyExc_TypeError,
                 "'%.100s' object can't be awaited",
                 ot->tp_name);
    return NULL;
}

static PyObject *
coro_repr(PyObject *self)
{
    PyCoroObject *coro = _PyCoroObject_CAST(self);
    return PyUnicode_FromFormat("<coroutine object %S at %p>",
                                coro->cr_qualname, coro);
}

static PyObject *
coro_await(PyObject *coro)
{
    PyCoroWrapper *cw = PyObject_GC_New(PyCoroWrapper, &_PyCoroWrapper_Type);
    if (cw == NULL) {
        return NULL;
    }
    cw->cw_coroutine = (PyCoroObject*)Py_NewRef(coro);
    _PyObject_GC_TRACK(cw);
    return (PyObject *)cw;
}

static PyObject *
cr_getframe(PyObject *coro, void *Py_UNUSED(ignored))
{
    return _gen_getframe(_PyGen_CAST(coro), "cr_frame");
}

static PyObject *
cr_getcode(PyObject *coro, void *Py_UNUSED(ignored))
{
    return _gen_getcode(_PyGen_CAST(coro), "cr_code");
}

static PyObject *
cr_getstate(PyObject *self, void *Py_UNUSED(ignored))
{
    PyGenObject *gen = _PyGen_CAST(self);
    int8_t frame_state = _PyGen_GetEffectiveState(gen);

    static PyObject *const state_strings[] = {
        [FRAME_CREATED] = &_Py_ID(CORO_CREATED),
        [FRAME_SUSPENDED] = &_Py_ID(CORO_SUSPENDED),
        [FRAME_SUSPENDED_YIELD_FROM] = &_Py_ID(CORO_SUSPENDED),
        [FRAME_SUSPENDED_YIELD_FROM_LOCKED] = &_Py_ID(CORO_SUSPENDED),
        [FRAME_EXECUTING] = &_Py_ID(CORO_RUNNING),
        [FRAME_CLEARED] = &_Py_ID(CORO_CLOSED),
    };

    assert(frame_state >= 0 &&
           (size_t)frame_state < Py_ARRAY_LENGTH(state_strings));
    return state_strings[frame_state];
}

static PyGetSetDef coro_getsetlist[] = {
    {"__name__", gen_get_name, gen_set_name,
     PyDoc_STR("name of the coroutine")},
    {"__qualname__", gen_get_qualname, gen_set_qualname,
     PyDoc_STR("qualified name of the coroutine")},
    {"cr_await", gen_getyieldfrom, NULL,
     PyDoc_STR("object being awaited on, or None")},
    {"cr_running", gen_getrunning, NULL, NULL},
    {"cr_frame", cr_getframe, NULL, NULL},
    {"cr_code", cr_getcode, NULL, NULL},
    {"cr_suspended", gen_getsuspended, NULL, NULL},
    {"cr_state", cr_getstate, NULL,
     PyDoc_STR("state of the coroutine")},
    {NULL} /* Sentinel */
};

static PyMemberDef coro_memberlist[] = {
    {"cr_origin",    _Py_T_OBJECT, offsetof(PyCoroObject, cr_origin_or_finalizer),   Py_READONLY},
    {NULL}      /* Sentinel */
};

PyDoc_STRVAR(coro_send_doc,
"send(arg) -> send 'arg' into coroutine,\n\
return next iterated value or raise StopIteration.");

PyDoc_STRVAR(coro_throw_doc,
"throw(value)\n\
throw(type[,value[,traceback]])\n\
\n\
Raise exception in coroutine, return next iterated value or raise\n\
StopIteration.\n\
the (type, val, tb) signature is deprecated, \n\
and may be removed in a future version of Python.");


PyDoc_STRVAR(coro_close_doc,
"close() -> raise GeneratorExit inside coroutine.");

static PyMethodDef coro_methods[] = {
    {"send", gen_send, METH_O, coro_send_doc},
    {"throw",_PyCFunction_CAST(gen_throw), METH_FASTCALL, coro_throw_doc},
    {"close", gen_close, METH_NOARGS, coro_close_doc},
    {"__sizeof__", gen_sizeof, METH_NOARGS, sizeof__doc__},
    {"__class_getitem__", Py_GenericAlias, METH_O|METH_CLASS,
     PyDoc_STR("coroutines are generic over the types of their yield, send, and return values")},
    {NULL, NULL}        /* Sentinel */
};

static PyAsyncMethods coro_as_async = {
    coro_await,                                 /* am_await */
    0,                                          /* am_aiter */
    0,                                          /* am_anext */
    PyGen_am_send,                              /* am_send  */
};

PyTypeObject PyCoro_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "coroutine",                                /* tp_name */
    offsetof(PyCoroObject, cr_iframe.owned_slots),/* tp_basicsize */
    sizeof(PyObject *),                         /* tp_itemsize */
    /* methods */
    gen_dealloc,                                /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    &coro_as_async,                             /* tp_as_async */
    coro_repr,                                  /* tp_repr */
    0,                                          /* tp_as_number */
    0,                                          /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    0,                                          /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,    /* tp_flags */
    0,                                          /* tp_doc */
    gen_traverse,                               /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    offsetof(PyCoroObject, cr_weakreflist),     /* tp_weaklistoffset */
    0,                                          /* tp_iter */
    0,                                          /* tp_iternext */
    coro_methods,                               /* tp_methods */
    coro_memberlist,                            /* tp_members */
    coro_getsetlist,                            /* tp_getset */
    0,                                          /* tp_base */
    0,                                          /* tp_dict */
    0,                                          /* tp_descr_get */
    0,                                          /* tp_descr_set */
    0,                                          /* tp_dictoffset */
    0,                                          /* tp_init */
    0,                                          /* tp_alloc */
    0,                                          /* tp_new */
    0,                                          /* tp_free */
    0,                                          /* tp_is_gc */
    0,                                          /* tp_bases */
    0,                                          /* tp_mro */
    0,                                          /* tp_cache */
    0,                                          /* tp_subclasses */
    0,                                          /* tp_weaklist */
    0,                                          /* tp_del */
    0,                                          /* tp_version_tag */
    gen_finalize,                               /* tp_finalize */
    .tp_value = { .send = _Py_VALUE_SLOT_INIT(send, gen_am_send_value) },
};

static void
coro_wrapper_dealloc(PyObject *self)
{
    PyCoroWrapper *cw = _PyCoroWrapper_CAST(self);
    _PyObject_GC_UNTRACK((PyObject *)cw);
    Py_CLEAR(cw->cw_coroutine);
    PyObject_GC_Del(cw);
}

static _PyStatusValue
coro_wrapper_iternext_value(PyObject *self)
{
    PyCoroWrapper *cw = _PyCoroWrapper_CAST(self);
    return gen_iternext_value((PyObject *)cw->cw_coroutine);
}

_Py_VALUE_THUNK_ITERNEXT(coro_wrapper_iternext, coro_wrapper_iternext_value)

static PyObject *
coro_wrapper_send(PyObject *self, PyObject *arg)
{
    PyCoroWrapper *cw = _PyCoroWrapper_CAST(self);
    return gen_send((PyObject *)cw->cw_coroutine, arg);
}

static PyObject *
coro_wrapper_throw(PyObject *self, PyObject *const *args, Py_ssize_t nargs)
{
    PyCoroWrapper *cw = _PyCoroWrapper_CAST(self);
    return gen_throw((PyObject*)cw->cw_coroutine, args, nargs);
}

static PyObject *
coro_wrapper_close(PyObject *self, PyObject *args)
{
    PyCoroWrapper *cw = _PyCoroWrapper_CAST(self);
    return gen_close((PyObject *)cw->cw_coroutine, args);
}

static int
coro_wrapper_traverse(PyObject *self, visitproc visit, void *arg)
{
    PyCoroWrapper *cw = _PyCoroWrapper_CAST(self);
    Py_VISIT((PyObject *)cw->cw_coroutine);
    return 0;
}

static PyMethodDef coro_wrapper_methods[] = {
    {"send", coro_wrapper_send, METH_O, coro_send_doc},
    {"throw", _PyCFunction_CAST(coro_wrapper_throw), METH_FASTCALL,
     coro_throw_doc},
    {"close", coro_wrapper_close, METH_NOARGS, coro_close_doc},
    {NULL, NULL}        /* Sentinel */
};

PyTypeObject _PyCoroWrapper_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "coroutine_wrapper",
    sizeof(PyCoroWrapper),                      /* tp_basicsize */
    0,                                          /* tp_itemsize */
    coro_wrapper_dealloc,                       /* destructor tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    0,                                          /* tp_as_async */
    0,                                          /* tp_repr */
    0,                                          /* tp_as_number */
    0,                                          /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    0,                                          /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,    /* tp_flags */
    "A wrapper object implementing __await__ for coroutines.",
    coro_wrapper_traverse,                      /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    PyObject_SelfIter,                          /* tp_iter */
    coro_wrapper_iternext,                      /* tp_iternext */
    coro_wrapper_methods,                       /* tp_methods */
    0,                                          /* tp_members */
    0,                                          /* tp_getset */
    0,                                          /* tp_base */
    0,                                          /* tp_dict */
    0,                                          /* tp_descr_get */
    0,                                          /* tp_descr_set */
    0,                                          /* tp_dictoffset */
    0,                                          /* tp_init */
    0,                                          /* tp_alloc */
    0,                                          /* tp_new */
    0,                                          /* tp_free */
    .tp_value = {
        .iternext = _Py_VALUE_SLOT_INIT(iternext, coro_wrapper_iternext_value),
    },
};

PyObject *
_PyCoro_ComputeOrigin(int origin_depth, _PyInterpreterFrame *current_frame)
{
    _PyInterpreterFrame *frame = current_frame;
    /* First count how many frames we have */
    int frame_count = 0;
    for (; frame && frame_count < origin_depth; ++frame_count) {
        frame = _PyFrame_GetFirstComplete(frame->previous);
    }

    /* Now collect them */
    PyObject *cr_origin = PyTuple_New(frame_count);
    if (cr_origin == NULL) {
        return NULL;
    }
    frame = current_frame;
    for (int i = 0; i < frame_count; ++i) {
        PyCodeObject *code = _PyFrame_GetCode(frame);
        int line = PyUnstable_InterpreterFrame_GetLine(frame);
        PyObject *frameinfo = Py_BuildValue("OiO", code->co_filename, line,
                                            code->co_name);
        if (!frameinfo) {
            Py_DECREF(cr_origin);
            return NULL;
        }
        PyTuple_SET_VALUE(cr_origin, i, PyValue_PrepareOwned(frameinfo));
        frame = _PyFrame_GetFirstComplete(frame->previous);
    }

    return cr_origin;
}

PyObject *
PyCoro_New(PyFrameObject *f, PyObject *name, PyObject *qualname)
{
    return gen_new_with_qualname(&PyCoro_Type, f, name, qualname);
}


/* ========= Asynchronous Generators ========= */


typedef enum {
    AWAITABLE_STATE_INIT,   /* new awaitable, has not yet been iterated */
    AWAITABLE_STATE_ITER,   /* being iterated */
    AWAITABLE_STATE_CLOSED, /* closed */
} AwaitableState;

#ifdef Py_GIL_DISABLED
static bool
async_gen_try_set_state(int8_t *state, int8_t *expected, int8_t new_state)
{
    return _Py_atomic_compare_exchange_int8(state, expected, new_state);
}

# define _Py_ASYNC_GEN_TRY_SET_STATE(state, expected, new_state) \
    async_gen_try_set_state(&(state), &(expected), (new_state))
#else
# define _Py_ASYNC_GEN_TRY_SET_STATE(state, expected, new_state) \
    ((state) = (new_state), true)
#endif

// Try to transition the async generator to the running state.
// Returns false if it is already running.
//
// There are two ways to concurrently iterate an async generator: by
// sharing a single asend()/athrow() object across threads, or with
// multiple asend()/athrow() objects sending to the same generator.
// The CAS on ags_state/agt_state handles the first case; the CAS on
// ag_running_async here handles the second.
static bool
async_gen_try_claim_running(PyAsyncGenObject *agen)
{
#ifdef Py_GIL_DISABLED
    int8_t expected = 0;
    return _Py_atomic_compare_exchange_int8(&agen->ag_running_async,
                                            &expected, 1);
#else
    if (agen->ag_running_async) {
        return false;
    }
    agen->ag_running_async = 1;
    return true;
#endif
}


typedef struct PyAsyncGenASend {
    PyObject_HEAD
    PyAsyncGenObject *ags_gen;

    /* Can be NULL, when in the __anext__() mode
       (equivalent of "asend(None)") */
    PyObject *ags_sendval;

    int8_t ags_state;
} PyAsyncGenASend;

#define _PyAsyncGenASend_CAST(op) \
    _Py_CAST(PyAsyncGenASend*, (op))


typedef struct PyAsyncGenAThrow {
    PyObject_HEAD
    PyAsyncGenObject *agt_gen;

    /* Can be NULL, when in the "aclose()" mode
       (equivalent of "athrow(GeneratorExit)") */
    PyObject *agt_typ;
    PyObject *agt_tb;
    PyObject *agt_val;

    int8_t agt_state;
} PyAsyncGenAThrow;


typedef struct _PyAsyncGenWrappedValue {
    PyObject_HEAD
    PyObject *agw_val;
} _PyAsyncGenWrappedValue;


#define _PyAsyncGenWrappedValue_CheckExact(o) \
                    Py_IS_TYPE(o, &_PyAsyncGenWrappedValue_Type)
#define _PyAsyncGenWrappedValue_CAST(op) \
    (assert(_PyAsyncGenWrappedValue_CheckExact(op)), \
     _Py_CAST(_PyAsyncGenWrappedValue*, (op)))


static int
async_gen_traverse(PyObject *self, visitproc visit, void *arg)
{
    PyAsyncGenObject *ag = _PyAsyncGenObject_CAST(self);
    Py_VISIT(ag->ag_origin_or_finalizer);
    return gen_traverse((PyObject*)ag, visit, arg);
}


static PyObject *
async_gen_repr(PyObject *self)
{
    PyAsyncGenObject *o = _PyAsyncGenObject_CAST(self);
    return PyUnicode_FromFormat("<async_generator object %S at %p>",
                                o->ag_qualname, o);
}


static int
async_gen_init_hooks(PyAsyncGenObject *o)
{
    PyThreadState *tstate;
    PyObject *finalizer;
    PyObject *firstiter;

#ifdef Py_GIL_DISABLED
    if (_Py_atomic_exchange_int8(&o->ag_hooks_inited, 1)) {
        return 0;
    }
#else
    if (o->ag_hooks_inited) {
        return 0;
    }

    o->ag_hooks_inited = 1;
#endif

    tstate = _PyThreadState_GET();

    finalizer = tstate->async_gen_finalizer;
    if (finalizer) {
        o->ag_origin_or_finalizer = Py_NewRef(finalizer);
    }

    firstiter = tstate->async_gen_firstiter;
    if (firstiter) {
        PyObject *res;

        Py_INCREF(firstiter);
        res = PyObject_CallOneArg(firstiter, (PyObject *)o);
        Py_DECREF(firstiter);
        if (res == NULL) {
            return 1;
        }
        Py_DECREF(res);
    }

    return 0;
}


static PyObject *
async_gen_anext(PyObject *self)
{
    PyAsyncGenObject *ag = _PyAsyncGenObject_CAST(self);
    if (async_gen_init_hooks(ag)) {
        return NULL;
    }
    return async_gen_asend_new(ag, NULL);
}


static PyObject *
async_gen_asend(PyObject *op, PyObject *arg)
{
    PyAsyncGenObject *o = (PyAsyncGenObject*)op;
    if (async_gen_init_hooks(o)) {
        return NULL;
    }
    return async_gen_asend_new(o, arg);
}


static PyObject *
async_gen_aclose(PyObject *op, PyObject *arg)
{
    PyAsyncGenObject *o = (PyAsyncGenObject*)op;
    if (async_gen_init_hooks(o)) {
        return NULL;
    }
    return async_gen_athrow_new(o, NULL);
}

static PyObject *
async_gen_athrow(PyObject *op, PyObject *args)
{
    PyAsyncGenObject *o = (PyAsyncGenObject*)op;
    if (PyTuple_GET_SIZE(args) > 1) {
        if (PyErr_WarnEx(PyExc_DeprecationWarning,
                            "the (type, exc, tb) signature of athrow() is deprecated, "
                            "use the single-arg signature instead.",
                            1) < 0) {
            return NULL;
        }
    }
    if (async_gen_init_hooks(o)) {
        return NULL;
    }
    return async_gen_athrow_new(o, args);
}

static PyObject *
ag_getframe(PyObject *ag, void *Py_UNUSED(ignored))
{
    return _gen_getframe((PyGenObject *)ag, "ag_frame");
}

static PyObject *
ag_getcode(PyObject *gen, void *Py_UNUSED(ignored))
{
    return _gen_getcode((PyGenObject*)gen, "ag_code");
}

static PyObject *
ag_getstate(PyObject *self, void *Py_UNUSED(ignored))
{
    PyGenObject *gen = _PyGen_CAST(self);
    int8_t frame_state = _PyGen_GetEffectiveState(gen);

    static PyObject *const state_strings[] = {
        [FRAME_CREATED] = &_Py_ID(AGEN_CREATED),
        [FRAME_SUSPENDED] = &_Py_ID(AGEN_SUSPENDED),
        [FRAME_SUSPENDED_YIELD_FROM] = &_Py_ID(AGEN_SUSPENDED),
        [FRAME_SUSPENDED_YIELD_FROM_LOCKED] = &_Py_ID(AGEN_SUSPENDED),
        [FRAME_EXECUTING] = &_Py_ID(AGEN_RUNNING),
        [FRAME_CLEARED] = &_Py_ID(AGEN_CLOSED),
    };

    assert(frame_state >= 0 &&
           (size_t)frame_state < Py_ARRAY_LENGTH(state_strings));
    return state_strings[frame_state];
}

static PyGetSetDef async_gen_getsetlist[] = {
    {"__name__", gen_get_name, gen_set_name,
     PyDoc_STR("name of the async generator")},
    {"__qualname__", gen_get_qualname, gen_set_qualname,
     PyDoc_STR("qualified name of the async generator")},
    {"ag_await", gen_getyieldfrom, NULL,
     PyDoc_STR("object being awaited on, or None")},
     {"ag_frame", ag_getframe, NULL, NULL},
     {"ag_code", ag_getcode, NULL, NULL},
     {"ag_suspended", gen_getsuspended, NULL, NULL},
     {"ag_state", ag_getstate, NULL,
      PyDoc_STR("state of the async generator")},
    {NULL} /* Sentinel */
};

static PyMemberDef async_gen_memberlist[] = {
    {"ag_running", Py_T_BOOL,   offsetof(PyAsyncGenObject, ag_running_async),
        Py_READONLY},
    {NULL}      /* Sentinel */
};

PyDoc_STRVAR(async_aclose_doc,
"aclose() -> raise GeneratorExit inside generator.");

PyDoc_STRVAR(async_asend_doc,
"asend(v) -> send 'v' in generator.");

PyDoc_STRVAR(async_athrow_doc,
"athrow(value)\n\
athrow(type[,value[,tb]])\n\
\n\
raise exception in generator.\n\
the (type, val, tb) signature is deprecated, \n\
and may be removed in a future version of Python.");

static PyMethodDef async_gen_methods[] = {
    {"asend", async_gen_asend, METH_O, async_asend_doc},
    {"athrow", async_gen_athrow, METH_VARARGS, async_athrow_doc},
    {"aclose", async_gen_aclose, METH_NOARGS, async_aclose_doc},
    {"__sizeof__", gen_sizeof, METH_NOARGS, sizeof__doc__},
    {"__class_getitem__",    Py_GenericAlias,
    METH_O|METH_CLASS,       PyDoc_STR("async generators are generic over the types of their yield and send values")},
    {NULL, NULL}        /* Sentinel */
};


static PyAsyncMethods async_gen_as_async = {
    0,                                          /* am_await */
    PyObject_SelfIter,                          /* am_aiter */
    async_gen_anext,                            /* am_anext */
    PyGen_am_send,                              /* am_send  */
};


PyTypeObject PyAsyncGen_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "async_generator",                          /* tp_name */
    offsetof(PyAsyncGenObject, ag_iframe.owned_slots), /* tp_basicsize */
    sizeof(PyObject *),                         /* tp_itemsize */
    /* methods */
    gen_dealloc,                                /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    &async_gen_as_async,                        /* tp_as_async */
    async_gen_repr,                             /* tp_repr */
    0,                                          /* tp_as_number */
    0,                                          /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    0,                                          /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,    /* tp_flags */
    0,                                          /* tp_doc */
    async_gen_traverse,                         /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    offsetof(PyAsyncGenObject, ag_weakreflist), /* tp_weaklistoffset */
    0,                                          /* tp_iter */
    0,                                          /* tp_iternext */
    async_gen_methods,                          /* tp_methods */
    async_gen_memberlist,                       /* tp_members */
    async_gen_getsetlist,                       /* tp_getset */
    0,                                          /* tp_base */
    0,                                          /* tp_dict */
    0,                                          /* tp_descr_get */
    0,                                          /* tp_descr_set */
    0,                                          /* tp_dictoffset */
    0,                                          /* tp_init */
    0,                                          /* tp_alloc */
    0,                                          /* tp_new */
    0,                                          /* tp_free */
    0,                                          /* tp_is_gc */
    0,                                          /* tp_bases */
    0,                                          /* tp_mro */
    0,                                          /* tp_cache */
    0,                                          /* tp_subclasses */
    0,                                          /* tp_weaklist */
    0,                                          /* tp_del */
    0,                                          /* tp_version_tag */
    gen_finalize,                               /* tp_finalize */
    .tp_value = { .send = _Py_VALUE_SLOT_INIT(send, gen_am_send_value) },
};


PyObject *
PyAsyncGen_New(PyFrameObject *f, PyObject *name, PyObject *qualname)
{
    return gen_new_with_qualname(&PyAsyncGen_Type, f, name, qualname);
}

// Whether value is the wrapper of an async yield (_PyAsyncGenValueWrapperNew).
static inline int
(async_gen_is_wrapped_value)(PyValueBorrow value)
{
    return !PyValue_IsInline(value) &&
        _PyAsyncGenWrappedValue_CheckExact(PyValue_AsKnownObjectBorrow(value));
}
#define async_gen_is_wrapped_value(V) \
    (async_gen_is_wrapped_value)(PyValue_Borrow(V))

// Report an async yield as PYGEN_RETURN with the yielded value. r is a
// result of the async generator's send or throw: its return (None, or no
// value from an iternext-mode call) is StopAsyncIteration, as send()
// raises it.
static _PyStatusValue
async_gen_unwrap_send(PyAsyncGenObject *gen, _PyStatusValue r)
{
    if (r.status != PYGEN_NEXT) {
        PyValue_XCLOSE(r.value);
        if (!PyErr_Occurred()) {
            PyErr_SetNone(PyExc_StopAsyncIteration);
        }

        if (PyErr_ExceptionMatches(PyExc_StopAsyncIteration)
            || PyErr_ExceptionMatches(PyExc_GeneratorExit)
        ) {
            FT_ATOMIC_STORE_INT8_RELAXED(gen->ag_closed, 1);
        }

        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }

    if (async_gen_is_wrapped_value(r.value)) {
        /* async yield */
        _PyAsyncGenWrappedValue *wrapper =
            (_PyAsyncGenWrappedValue *)PyValue_AsKnownObjectBorrow(r.value);
        PyValue value = PyValue_DUP(PyValue_FromObjectBorrow(wrapper->agw_val));
        PyValue_CLOSE(r.value);
        return (_PyStatusValue){PYGEN_RETURN, value};
    }

    return r;
}

// The status of an object result of a generator's throw(): a yield, or
// NULL with an exception set.
static inline _PyStatusValue
gen_status_from_object(PyObject *result)
{
    if (result == NULL) {
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }
    return (_PyStatusValue){PYGEN_NEXT, PyValue_FromObjectSteal(result)};
}

/* The object result of an asend() or athrow() awaitable for r, as its
   send(), throw() and __next__() give it: the item for PYGEN_NEXT, NULL with
   StopIteration(value) set for PYGEN_RETURN (an async yield), NULL with the
   exception for PYGEN_ERROR. */
static PyObject *
async_gen_awaitable_result(_PyStatusValue r)
{
    if (r.status == PYGEN_RETURN) {
        assert(!PyValue_IsNull(r.value));
        _PyGen_SetStopIterationValue(r.value);
        PyValue_CLOSE(r.value);
        return NULL;
    }
    return gen_value_as_object(r.value);
}

static PyObject *
async_gen_unwrap_value(PyAsyncGenObject *gen, PyObject *result)
{
    return async_gen_awaitable_result(
        async_gen_unwrap_send(gen, gen_status_from_object(result)));
}


/* ---------- Async Generator ASend Awaitable ------------ */


static void
async_gen_asend_dealloc(PyObject *self)
{
    assert(PyAsyncGenASend_CheckExact(self));
    PyAsyncGenASend *ags = _PyAsyncGenASend_CAST(self);

    // The finalizer only warns about an asend() that was never awaited.
    if (ags->ags_state == AWAITABLE_STATE_INIT
        && PyObject_CallFinalizerFromDealloc(self))
    {
        return;
    }

    _PyObject_GC_UNTRACK(self);
    Py_CLEAR(ags->ags_gen);
    Py_CLEAR(ags->ags_sendval);

    _PyGC_CLEAR_FINALIZED(self);

    _Py_FREELIST_FREE(async_gen_asends, self, PyObject_GC_Del);
}

static int
async_gen_asend_traverse(PyObject *self, visitproc visit, void *arg)
{
    PyAsyncGenASend *ags = _PyAsyncGenASend_CAST(self);
    Py_VISIT(ags->ags_gen);
    Py_VISIT(ags->ags_sendval);
    return 0;
}


/* The value send slot of asend() awaitables. */
static _PyStatusValue
async_gen_asend_send_value(PyObject *self, PyValueBorrow arg)
{
    PyAsyncGenASend *o = _PyAsyncGenASend_CAST(self);

    int8_t state = FT_ATOMIC_LOAD_INT8_RELAXED(o->ags_state);
    do {
        if (state == AWAITABLE_STATE_CLOSED) {
            PyErr_SetString(
                PyExc_RuntimeError,
                "cannot reuse already awaited __anext__()/asend()");
            return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
        }
        if (state == AWAITABLE_STATE_ITER) {
            goto do_send;
        }
        assert(state == AWAITABLE_STATE_INIT);
    } while (!_Py_ASYNC_GEN_TRY_SET_STATE(o->ags_state, state,
                                          AWAITABLE_STATE_ITER));

    // The transition above only guards this object, the generator may
    // still be running through another asend()/athrow() object so
    // try to claim it before running.
    if (!async_gen_try_claim_running(o->ags_gen)) {
        FT_ATOMIC_STORE_INT8_RELAXED(o->ags_state, AWAITABLE_STATE_CLOSED);
        PyErr_SetString(
            PyExc_RuntimeError,
            "anext(): asynchronous generator is already running");
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }

    if (PyValue_IsNull(arg) || PyValue_IsNone(arg)) {
        // ags_sendval is NULL for __anext__(), which sends in iternext mode
        arg = PyValue_FromObjectBorrow(o->ags_sendval);
    }

    _PyStatusValue res;
do_send:
    res = gen_send_value((PyGenObject *)o->ags_gen, arg);
    res = async_gen_unwrap_send(o->ags_gen, res);

    if (res.status != PYGEN_NEXT) {
        FT_ATOMIC_STORE_INT8_RELAXED(o->ags_state, AWAITABLE_STATE_CLOSED);
        FT_ATOMIC_STORE_INT8_RELEASE(o->ags_gen->ag_running_async, 0);
    }

    return res;
}

/* The object side of async_gen_asend_send_value(), as _Py_VALUE_THUNK_SEND
   would define it; written out because the SEND handler (bytecodes.c)
   names it, and the macro defines a static function. */
Py_VALUE_ENTRY PySendResult
_PyAsyncGenASend_Send(PyObject *self, PyObject *arg, PyObject **presult)
{
    return (PySendResult)_PyValue_THUNK_EXIT_STATUS(
        async_gen_asend_send_value(self, _Py_VALUE_ARG(arg)), presult,
        BOX_SITE_ITERATION);
}

static PyObject *
async_gen_asend_send(PyObject *self, PyObject *arg)
{
    return async_gen_awaitable_result(
        async_gen_asend_send_value(self, _Py_VALUE_ARG(arg)));
}


static _PyStatusValue
async_gen_asend_iternext_value(PyObject *ags)
{
    return async_gen_asend_send_value(ags, PyValue_Borrow(PyValue_NULL));
}

_Py_VALUE_THUNK_ITERNEXT(async_gen_asend_iternext,
                         async_gen_asend_iternext_value)


static PyObject *
async_gen_asend_throw(PyObject *self, PyObject *const *args, Py_ssize_t nargs)
{
    PyAsyncGenASend *o = _PyAsyncGenASend_CAST(self);

    int8_t state = FT_ATOMIC_LOAD_INT8_RELAXED(o->ags_state);
    do {
        if (state == AWAITABLE_STATE_CLOSED) {
            PyErr_SetString(
                PyExc_RuntimeError,
                "cannot reuse already awaited __anext__()/asend()");
            return NULL;
        }
        if (state == AWAITABLE_STATE_ITER) {
            goto do_throw;
        }
        assert(state == AWAITABLE_STATE_INIT);
    } while (!_Py_ASYNC_GEN_TRY_SET_STATE(o->ags_state, state,
                                          AWAITABLE_STATE_ITER));

    // The transition above only guards this object, the generator may
    // still be running through another asend()/athrow() object so
    // try to claim it before running.
    if (!async_gen_try_claim_running(o->ags_gen)) {
        FT_ATOMIC_STORE_INT8_RELAXED(o->ags_state, AWAITABLE_STATE_CLOSED);
        PyErr_SetString(
            PyExc_RuntimeError,
            "anext(): asynchronous generator is already running");
        return NULL;
    }

    PyObject *result;
do_throw:
    result = gen_throw((PyObject*)o->ags_gen, args, nargs);
    result = async_gen_unwrap_value(o->ags_gen, result);

    if (result == NULL) {
        FT_ATOMIC_STORE_INT8_RELAXED(o->ags_state, AWAITABLE_STATE_CLOSED);
        FT_ATOMIC_STORE_INT8_RELEASE(o->ags_gen->ag_running_async, 0);
    }

    return result;
}


static PyObject *
async_gen_asend_close(PyObject *self, PyObject *args)
{
    PyAsyncGenASend *o = _PyAsyncGenASend_CAST(self);
    if (FT_ATOMIC_LOAD_INT8_RELAXED(o->ags_state) == AWAITABLE_STATE_CLOSED) {
        Py_RETURN_NONE;
    }

    PyObject *result = async_gen_asend_throw(self, &PyExc_GeneratorExit, 1);
    if (result == NULL) {
        if (PyErr_ExceptionMatches(PyExc_StopIteration) ||
            PyErr_ExceptionMatches(PyExc_StopAsyncIteration) ||
            PyErr_ExceptionMatches(PyExc_GeneratorExit))
        {
            PyErr_Clear();
            Py_RETURN_NONE;
        }
        return result;
    }

    Py_DECREF(result);
    PyErr_SetString(PyExc_RuntimeError, "coroutine ignored GeneratorExit");
    return NULL;
}

static void
async_gen_asend_finalize(PyObject *self)
{
    PyAsyncGenASend *ags = _PyAsyncGenASend_CAST(self);
    // async_gen_asend_dealloc() calls this only in the INIT state.
    if (ags->ags_state == AWAITABLE_STATE_INIT) {
        _PyErr_WarnUnawaitedAgenMethod(ags->ags_gen, &_Py_ID(asend));
    }
}

static PyMethodDef async_gen_asend_methods[] = {
    {"send", async_gen_asend_send, METH_O, send_doc},
    {"throw", _PyCFunction_CAST(async_gen_asend_throw), METH_FASTCALL, throw_doc},
    {"close", async_gen_asend_close, METH_NOARGS, close_doc},
    {NULL, NULL}        /* Sentinel */
};


static PyAsyncMethods async_gen_asend_as_async = {
    .am_await = PyObject_SelfIter,
    .am_send = _PyAsyncGenASend_Send,
};


PyTypeObject _PyAsyncGenASend_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "async_generator_asend",                    /* tp_name */
    sizeof(PyAsyncGenASend),                    /* tp_basicsize */
    0,                                          /* tp_itemsize */
    /* methods */
    async_gen_asend_dealloc,                    /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    &async_gen_asend_as_async,                  /* tp_as_async */
    0,                                          /* tp_repr */
    0,                                          /* tp_as_number */
    0,                                          /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    0,                                          /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,    /* tp_flags */
    0,                                          /* tp_doc */
    async_gen_asend_traverse,                   /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    PyObject_SelfIter,                          /* tp_iter */
    async_gen_asend_iternext,                   /* tp_iternext */
    async_gen_asend_methods,                    /* tp_methods */
    0,                                          /* tp_members */
    0,                                          /* tp_getset */
    0,                                          /* tp_base */
    0,                                          /* tp_dict */
    0,                                          /* tp_descr_get */
    0,                                          /* tp_descr_set */
    0,                                          /* tp_dictoffset */
    0,                                          /* tp_init */
    0,                                          /* tp_alloc */
    0,                                          /* tp_new */
    .tp_finalize = async_gen_asend_finalize,
    .tp_value = {
        .iternext = _Py_VALUE_SLOT_INIT(iternext,
                                        async_gen_asend_iternext_value),
        .send = _Py_VALUE_SLOT_INIT(send, async_gen_asend_send_value),
    },
};


static PyObject *
async_gen_asend_new(PyAsyncGenObject *gen, PyObject *sendval)
{
    PyAsyncGenASend *ags = _Py_FREELIST_POP(PyAsyncGenASend, async_gen_asends);
    if (ags == NULL) {
        ags = PyObject_GC_New(PyAsyncGenASend, &_PyAsyncGenASend_Type);
        if (ags == NULL) {
            return NULL;
        }
    }

    ags->ags_gen = (PyAsyncGenObject*)Py_NewRef(gen);
    ags->ags_sendval = Py_XNewRef(sendval);
    ags->ags_state = AWAITABLE_STATE_INIT;

    _PyObject_GC_TRACK((PyObject*)ags);
    return (PyObject*)ags;
}


/* ---------- Async Generator Value Wrapper ------------ */


static void
async_gen_wrapped_val_dealloc(PyObject *self)
{
    _PyAsyncGenWrappedValue *agw = _PyAsyncGenWrappedValue_CAST(self);
    _PyObject_GC_UNTRACK(self);
    Py_CLEAR(agw->agw_val);
    _Py_FREELIST_FREE(async_gens, self, PyObject_GC_Del);
}


static int
async_gen_wrapped_val_traverse(PyObject *self, visitproc visit, void *arg)
{
    _PyAsyncGenWrappedValue *agw = _PyAsyncGenWrappedValue_CAST(self);
    Py_VISIT(agw->agw_val);
    return 0;
}


PyTypeObject _PyAsyncGenWrappedValue_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "async_generator_wrapped_value",            /* tp_name */
    sizeof(_PyAsyncGenWrappedValue),            /* tp_basicsize */
    0,                                          /* tp_itemsize */
    /* methods */
    async_gen_wrapped_val_dealloc,              /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    0,                                          /* tp_as_async */
    0,                                          /* tp_repr */
    0,                                          /* tp_as_number */
    0,                                          /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    0,                                          /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,    /* tp_flags */
    0,                                          /* tp_doc */
    async_gen_wrapped_val_traverse,             /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    0,                                          /* tp_iter */
    0,                                          /* tp_iternext */
    0,                                          /* tp_methods */
    0,                                          /* tp_members */
    0,                                          /* tp_getset */
    0,                                          /* tp_base */
    0,                                          /* tp_dict */
    0,                                          /* tp_descr_get */
    0,                                          /* tp_descr_set */
    0,                                          /* tp_dictoffset */
    0,                                          /* tp_init */
    0,                                          /* tp_alloc */
    0,                                          /* tp_new */
};


PyObject *
_PyAsyncGenValueWrapperNew(PyThreadState *tstate, PyObject *val)
{
    assert(val);

    _PyAsyncGenWrappedValue *o = _Py_FREELIST_POP(_PyAsyncGenWrappedValue, async_gens);
    if (o == NULL) {
        o = PyObject_GC_New(_PyAsyncGenWrappedValue,
                            &_PyAsyncGenWrappedValue_Type);
        if (o == NULL) {
            return NULL;
        }
    }
    assert(_PyAsyncGenWrappedValue_CheckExact(o));
    o->agw_val = Py_NewRef(val);
    _PyObject_GC_TRACK((PyObject*)o);
    return (PyObject*)o;
}


/* ---------- Async Generator AThrow awaitable ------------ */

#define _PyAsyncGenAThrow_CAST(op) \
    (assert(Py_IS_TYPE((op), &_PyAsyncGenAThrow_Type)), \
     _Py_CAST(PyAsyncGenAThrow*, (op)))

static void
async_gen_athrow_dealloc(PyObject *self)
{
    PyAsyncGenAThrow *agt = _PyAsyncGenAThrow_CAST(self);
    if (PyObject_CallFinalizerFromDealloc(self)) {
        return;
    }

    _PyObject_GC_UNTRACK(self);
    Py_CLEAR(agt->agt_gen);
    Py_XDECREF(agt->agt_typ);
    Py_XDECREF(agt->agt_tb);
    Py_XDECREF(agt->agt_val);
    PyObject_GC_Del(self);
}


static int
async_gen_athrow_traverse(PyObject *self, visitproc visit, void *arg)
{
    PyAsyncGenAThrow *agt = _PyAsyncGenAThrow_CAST(self);
    Py_VISIT(agt->agt_gen);
    Py_VISIT(agt->agt_typ);
    Py_VISIT(agt->agt_tb);
    Py_VISIT(agt->agt_val);
    return 0;
}


static _PyStatusValue
async_gen_athrow_send_value(PyObject *self, PyValueBorrow arg)
{
    PyAsyncGenAThrow *o = _PyAsyncGenAThrow_CAST(self);
    PyGenObject *gen = _PyGen_CAST(o->agt_gen);
    PyObject *retval;
    _PyStatusValue r;

    int8_t state = FT_ATOMIC_LOAD_INT8_RELAXED(o->agt_state);
    if (state == AWAITABLE_STATE_CLOSED) {
        PyErr_SetString(
            PyExc_RuntimeError,
            "cannot reuse already awaited aclose()/athrow()");
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }

    if (FRAME_STATE_FINISHED(_PyGen_GetEffectiveState(gen))) {
        // Close the awaitable, unless another thread transitioned it
        // to a different state in the meantime.
        (void)_Py_ASYNC_GEN_TRY_SET_STATE(o->agt_state, state,
                                          AWAITABLE_STATE_CLOSED);
        PyErr_SetNone(PyExc_StopIteration);
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }

    do {
        if (state == AWAITABLE_STATE_CLOSED) {
            PyErr_SetString(
                PyExc_RuntimeError,
                "cannot reuse already awaited aclose()/athrow()");
            return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
        }
        if (state == AWAITABLE_STATE_ITER) {
            goto do_send;
        }
        assert(state == AWAITABLE_STATE_INIT);
        if (!PyValue_IsNone(arg)) {
            PyErr_SetString(PyExc_RuntimeError, NON_INIT_CORO_MSG);
            return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
        }
    } while (!_Py_ASYNC_GEN_TRY_SET_STATE(o->agt_state, state,
                                          AWAITABLE_STATE_ITER));

    // The transition above only guards this object, the generator may
    // still be running through another asend()/athrow() object so
    // try to claim it before running.
    if (!async_gen_try_claim_running(o->agt_gen)) {
        FT_ATOMIC_STORE_INT8_RELAXED(o->agt_state, AWAITABLE_STATE_CLOSED);
        if (o->agt_typ == NULL) {
            PyErr_SetString(
                PyExc_RuntimeError,
                "aclose(): asynchronous generator is already running");
        }
        else {
            PyErr_SetString(
                PyExc_RuntimeError,
                "athrow(): asynchronous generator is already running");
        }
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }

    if (FT_ATOMIC_LOAD_INT8_RELAXED(o->agt_gen->ag_closed)) {
        FT_ATOMIC_STORE_INT8_RELAXED(o->agt_state, AWAITABLE_STATE_CLOSED);
        FT_ATOMIC_STORE_INT8_RELEASE(o->agt_gen->ag_running_async, 0);
        PyErr_SetNone(PyExc_StopAsyncIteration);
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }

    if (o->agt_typ == NULL) {
        /* aclose() mode */
        FT_ATOMIC_STORE_INT8_RELAXED(o->agt_gen->ag_closed, 1);

        retval = _gen_throw((PyGenObject *)gen,
                            0,  /* Do not close generator when
                                   PyExc_GeneratorExit is passed */
                            PyExc_GeneratorExit, NULL, NULL);

        if (retval && _PyAsyncGenWrappedValue_CheckExact(retval)) {
            Py_DECREF(retval);
            goto yield_close;
        }
        r = gen_status_from_object(retval);
    } else {
        retval = _gen_throw((PyGenObject *)gen,
                            0,  /* Do not close generator when
                                   PyExc_GeneratorExit is passed */
                            o->agt_typ, o->agt_val, o->agt_tb);
        r = async_gen_unwrap_send(o->agt_gen, gen_status_from_object(retval));
    }
    if (r.status != PYGEN_NEXT) {
        // An error, or an async yield (PYGEN_RETURN)
        goto check_error;
    }
    return r;

do_send:
    r = gen_send_value(gen, arg);
    if (o->agt_typ) {
        r = async_gen_unwrap_send(o->agt_gen, r);
        if (r.status != PYGEN_NEXT) {
            FT_ATOMIC_STORE_INT8_RELAXED(o->agt_state, AWAITABLE_STATE_CLOSED);
            FT_ATOMIC_STORE_INT8_RELEASE(o->agt_gen->ag_running_async, 0);
        }
        return r;
    } else {
        /* aclose() mode */
        if (r.status == PYGEN_NEXT) {
            if (async_gen_is_wrapped_value(r.value)) {
                PyValue_CLOSE(r.value);
                goto yield_close;
            }
            else {
                return r;
            }
        }
        else {
            if (r.status == PYGEN_RETURN) {
                // send() raises StopAsyncIteration for the return
                PyValue_XCLOSE(r.value);
                PyErr_SetNone(PyExc_StopAsyncIteration);
                r = (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
            }
            goto check_error;
        }
    }

yield_close:
    FT_ATOMIC_STORE_INT8_RELAXED(o->agt_state, AWAITABLE_STATE_CLOSED);
    FT_ATOMIC_STORE_INT8_RELEASE(o->agt_gen->ag_running_async, 0);
    PyErr_SetString(
        PyExc_RuntimeError, ASYNC_GEN_IGNORED_EXIT_MSG);
    return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};

check_error:
    FT_ATOMIC_STORE_INT8_RELAXED(o->agt_state, AWAITABLE_STATE_CLOSED);
    FT_ATOMIC_STORE_INT8_RELEASE(o->agt_gen->ag_running_async, 0);
    if (r.status == PYGEN_ERROR &&
        (PyErr_ExceptionMatches(PyExc_StopAsyncIteration) ||
         PyErr_ExceptionMatches(PyExc_GeneratorExit)))
    {
        if (o->agt_typ == NULL) {
            /* when aclose() is called we don't want to propagate
               StopAsyncIteration or GeneratorExit; just raise
               StopIteration, signalling that this 'aclose()' await
               is done.
            */
            PyErr_Clear();
            PyErr_SetNone(PyExc_StopIteration);
        }
    }
    return r;
}

static PyObject *
async_gen_athrow_send(PyObject *self, PyObject *arg)
{
    return async_gen_awaitable_result(
        async_gen_athrow_send_value(self, _Py_VALUE_ARG(arg)));
}


static PyObject *
async_gen_athrow_throw(PyObject *self, PyObject *const *args, Py_ssize_t nargs)
{
    PyAsyncGenAThrow *o = _PyAsyncGenAThrow_CAST(self);

    int8_t state = FT_ATOMIC_LOAD_INT8_RELAXED(o->agt_state);
    do {
        if (state == AWAITABLE_STATE_CLOSED) {
            PyErr_SetString(
                PyExc_RuntimeError,
                "cannot reuse already awaited aclose()/athrow()");
            return NULL;
        }
        if (state == AWAITABLE_STATE_ITER) {
            goto do_throw;
        }
        assert(state == AWAITABLE_STATE_INIT);
    } while (!_Py_ASYNC_GEN_TRY_SET_STATE(o->agt_state, state,
                                          AWAITABLE_STATE_ITER));

    // The transition above only guards this object, the generator may
    // still be running through another asend()/athrow() object so
    // try to claim it before running.
    if (!async_gen_try_claim_running(o->agt_gen)) {
        FT_ATOMIC_STORE_INT8_RELAXED(o->agt_state, AWAITABLE_STATE_CLOSED);
        if (o->agt_typ == NULL) {
            PyErr_SetString(
                PyExc_RuntimeError,
                "aclose(): asynchronous generator is already running");
        }
        else {
            PyErr_SetString(
                PyExc_RuntimeError,
                "athrow(): asynchronous generator is already running");
        }
        return NULL;
    }

    PyObject *retval;
do_throw:
    retval = gen_throw((PyObject*)o->agt_gen, args, nargs);
    if (o->agt_typ) {
        retval = async_gen_unwrap_value(o->agt_gen, retval);
        if (retval == NULL) {
            FT_ATOMIC_STORE_INT8_RELAXED(o->agt_state, AWAITABLE_STATE_CLOSED);
            FT_ATOMIC_STORE_INT8_RELEASE(o->agt_gen->ag_running_async, 0);
        }
        return retval;
    }
    else {
        /* aclose() mode */
        if (retval && _PyAsyncGenWrappedValue_CheckExact(retval)) {
            FT_ATOMIC_STORE_INT8_RELAXED(o->agt_state, AWAITABLE_STATE_CLOSED);
            FT_ATOMIC_STORE_INT8_RELEASE(o->agt_gen->ag_running_async, 0);
            Py_DECREF(retval);
            PyErr_SetString(PyExc_RuntimeError, ASYNC_GEN_IGNORED_EXIT_MSG);
            return NULL;
        }
        if (retval == NULL) {
            FT_ATOMIC_STORE_INT8_RELAXED(o->agt_state, AWAITABLE_STATE_CLOSED);
            FT_ATOMIC_STORE_INT8_RELEASE(o->agt_gen->ag_running_async, 0);
        }
        if (PyErr_ExceptionMatches(PyExc_StopAsyncIteration) ||
            PyErr_ExceptionMatches(PyExc_GeneratorExit))
        {
            /* when aclose() is called we don't want to propagate
               StopAsyncIteration or GeneratorExit; just raise
               StopIteration, signalling that this 'aclose()' await
               is done.
            */
            PyErr_Clear();
            PyErr_SetNone(PyExc_StopIteration);
        }
        return retval;
    }
}


static _PyStatusValue
async_gen_athrow_iternext_value(PyObject *agt)
{
    return async_gen_athrow_send_value(agt, PyValue_Borrow(PyValue_None));
}

_Py_VALUE_THUNK_ITERNEXT(async_gen_athrow_iternext,
                         async_gen_athrow_iternext_value)


static PyObject *
async_gen_athrow_close(PyObject *self, PyObject *args)
{
    PyAsyncGenAThrow *agt = _PyAsyncGenAThrow_CAST(self);
    if (FT_ATOMIC_LOAD_INT8_RELAXED(agt->agt_state) == AWAITABLE_STATE_CLOSED) {
        Py_RETURN_NONE;
    }
    PyObject *result = async_gen_athrow_throw((PyObject*)agt,
                                              &PyExc_GeneratorExit, 1);
    if (result == NULL) {
        if (PyErr_ExceptionMatches(PyExc_StopIteration) ||
            PyErr_ExceptionMatches(PyExc_StopAsyncIteration) ||
            PyErr_ExceptionMatches(PyExc_GeneratorExit))
        {
            PyErr_Clear();
            Py_RETURN_NONE;
        }
        return result;
    } else {
        Py_DECREF(result);
        PyErr_SetString(PyExc_RuntimeError, "coroutine ignored GeneratorExit");
        return NULL;
    }
}


static void
async_gen_athrow_finalize(PyObject *op)
{
    PyAsyncGenAThrow *o = (PyAsyncGenAThrow*)op;
    if (o->agt_state == AWAITABLE_STATE_INIT) {
        PyObject *method = o->agt_typ ? &_Py_ID(athrow) : &_Py_ID(aclose);
        _PyErr_WarnUnawaitedAgenMethod(o->agt_gen, method);
    }
}

static PyMethodDef async_gen_athrow_methods[] = {
    {"send", async_gen_athrow_send, METH_O, send_doc},
    {"throw", _PyCFunction_CAST(async_gen_athrow_throw),
    METH_FASTCALL, throw_doc},
    {"close", async_gen_athrow_close, METH_NOARGS, close_doc},
    {NULL, NULL}        /* Sentinel */
};


static PyAsyncMethods async_gen_athrow_as_async = {
    PyObject_SelfIter,                          /* am_await */
    0,                                          /* am_aiter */
    0,                                          /* am_anext */
    0,                                          /* am_send  */
};


PyTypeObject _PyAsyncGenAThrow_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "async_generator_athrow",                   /* tp_name */
    sizeof(PyAsyncGenAThrow),                   /* tp_basicsize */
    0,                                          /* tp_itemsize */
    /* methods */
    async_gen_athrow_dealloc,                   /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    &async_gen_athrow_as_async,                 /* tp_as_async */
    0,                                          /* tp_repr */
    0,                                          /* tp_as_number */
    0,                                          /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    0,                                          /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    0,                                          /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,    /* tp_flags */
    0,                                          /* tp_doc */
    async_gen_athrow_traverse,                  /* tp_traverse */
    0,                                          /* tp_clear */
    0,                                          /* tp_richcompare */
    0,                                          /* tp_weaklistoffset */
    PyObject_SelfIter,                          /* tp_iter */
    async_gen_athrow_iternext,                  /* tp_iternext */
    async_gen_athrow_methods,                   /* tp_methods */
    0,                                          /* tp_members */
    0,                                          /* tp_getset */
    0,                                          /* tp_base */
    0,                                          /* tp_dict */
    0,                                          /* tp_descr_get */
    0,                                          /* tp_descr_set */
    0,                                          /* tp_dictoffset */
    0,                                          /* tp_init */
    0,                                          /* tp_alloc */
    0,                                          /* tp_new */
    .tp_finalize = async_gen_athrow_finalize,
    .tp_value = {
        .iternext = _Py_VALUE_SLOT_INIT(iternext,
                                        async_gen_athrow_iternext_value),
    },
};


static PyObject *
async_gen_athrow_new(PyAsyncGenObject *gen, PyObject *args)
{
    PyObject *typ = NULL;
    PyObject *tb = NULL;
    PyObject *val = NULL;
    if (args && !PyArg_UnpackTuple(args, "athrow", 1, 3, &typ, &val, &tb)) {
        return NULL;
    }

    PyAsyncGenAThrow *o;
    o = PyObject_GC_New(PyAsyncGenAThrow, &_PyAsyncGenAThrow_Type);
    if (o == NULL) {
        return NULL;
    }
    o->agt_gen = (PyAsyncGenObject*)Py_NewRef(gen);
    o->agt_typ = Py_XNewRef(typ);
    o->agt_tb = Py_XNewRef(tb);
    o->agt_val = Py_XNewRef(val);

    o->agt_state = AWAITABLE_STATE_INIT;
    _PyObject_GC_TRACK((PyObject*)o);
    return (PyObject*)o;
}
