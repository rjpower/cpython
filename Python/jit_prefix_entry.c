#include "Python.h"
#include "pycore_ceval.h"
#include "pycore_interpframe.h"
#include "pycore_instruments.h"
#include "pycore_jit_prefix.h"
#include "pycore_pystate.h"
#include "pycore_stackref.h"
#include "pydtrace.h"

int
_PyJitPrefix_HasMonitoring(PyCodeObject *code)
{
    _PyCoMonitoringData *data = code->_co_monitoring;
    if (data == NULL) {
        return 0;
    }
    /* An empty header also records synchronization with a global epoch.
       Retained observer payload, even with cleared event bits, stays out. */
    if (data->tools != NULL || data->lines != NULL || data->line_tools != NULL ||
        data->per_instruction_opcodes != NULL || data->per_instruction_tools != NULL)
    {
        return 1;
    }
    for (int i = 0; i < _PY_MONITORING_UNGROUPED_EVENTS; i++) {
        if (data->local_monitors.tools[i] || data->active_monitors.tools[i]) {
            return 1;
        }
    }
    return 0;
}

#if defined(__linux__) && defined(__x86_64__) && \
    defined(Py_STACKREF_INLINE_VALUES) && !defined(Py_GIL_DISABLED) && \
    !defined(Py_STATS)

static int
block_frame(PyThreadState *tstate, _PyInterpreterFrame *frame,
              PyCodeObject *code, _PyCodeExec *exec, _PyIRWord *next_instr)
{
    if (exec == NULL || exec == &_PyIR_InitCleanupExec ||
        code->_co_exec != exec || frame->ir_words != exec->words ||
        exec->prefix_plan == NULL ||
        next_instr != exec->words + exec->prefix_plan->first_word ||
        frame->instr_ptr != next_instr ||
        tstate->current_frame != frame || frame->base == NULL ||
        IR_HANDLER(*next_instr) != BINARY_OP_NATIVE)
    {
        return 0;
    }
    return 1;
}

static int
observers_allow_entry(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      PyCodeObject *code)
{
    if (code->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                          CO_ITERABLE_COROUTINE))
    {
        return 0;
    }
    if (tstate->interp->eval_frame != NULL || tstate->c_tracefunc != NULL ||
        tstate->c_profilefunc != NULL || tstate->tracing ||
        tstate->current_exception != NULL || _PyJitPrefix_HasMonitoring(code))
    {
        return 0;
    }
    for (int i = 0; i < _PY_MONITORING_UNGROUPED_EVENTS; i++) {
        if (tstate->interp->monitors.tools[i]) {
            return 0;
        }
    }
    if (_Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker) &
        _PY_EVAL_EVENTS_MASK)
    {
        return 0;
    }
#ifdef Py_DEBUG
    if (frame->lltrace) {
        return 0;
    }
#endif
    if (PyDTrace_FUNCTION_ENTRY_ENABLED() || PyDTrace_FUNCTION_RETURN_ENABLED() ||
        PyDTrace_LINE_ENABLED())
    {
        return 0;
    }
    return 1;
}

static int
read_inputs(_PyInterpreterFrame *frame, const _PyJitPrefixPlan *plan,
            int32_t inputs[_PY_JIT_PREFIX_MAX_INPUTS])
{
    assert(plan->version == _PY_JIT_PREFIX_PLAN_VERSION);
    assert(plan->ninputs > 0 && plan->ninputs <= _PY_JIT_PREFIX_MAX_INPUTS);
    assert(plan->nwritable <= _PY_JIT_PREFIX_MAX_WORDS);
    for (int i = 0; i < plan->ninputs; i++) {
        _PyStackRef value = frame->base[plan->input_homes[i]];
        /* Pointer-space NULL must not reach the exact-compact-int helper. */
        if (PyStackRef_IsNull(value) || !PyStackRef_IsCompactInt(value)) {
            return 0;
        }
        inputs[i] = PyStackRef_CompactIntValue(value);
    }
    for (int i = 0; i < plan->nwritable; i++) {
        if (!PyStackRef_IsNull(frame->base[plan->writable_homes[i]])) {
            return 0;
        }
    }
    return 1;
}

static _PyIRWord *
decline(_PyCodeExec *exec)
{
#ifdef Py_DEBUG
    if (exec != NULL && exec != &_PyIR_InitCleanupExec) {
        _PyJitPrefix_NoteDecline(exec);
    }
#endif
    return NULL;
}

#endif

_PyIRWord *
_PyJitPrefix_TryEntry(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      _PyIRWord *next_instr)
{
#if defined(__linux__) && defined(__x86_64__) && \
    defined(Py_STACKREF_INLINE_VALUES) && !defined(Py_GIL_DISABLED) && \
    !defined(Py_STATS)
    PyCodeObject *code = _PyFrame_GetCode(frame);
    _PyCodeExec *exec = code->_co_exec;
    if (!block_frame(tstate, frame, code, exec, next_instr)) {
        return decline(exec);
    }
    _PyJitPrefixPlan candidate;
    const _PyJitPrefixPlan *view;
    if (!_PyJitPrefix_Probe(code, exec, &candidate, &view)) {
        return decline(exec);
    }
    int32_t inputs[_PY_JIT_PREFIX_MAX_INPUTS] = {0};
    if (!observers_allow_entry(tstate, frame, code) ||
        !read_inputs(frame, view, inputs))
    {
        return decline(exec);
    }
    const _PyJitPrefixPlan *active;
    if (!_PyJitPrefix_NoteEligible(code, exec, view, &active)) {
        return decline(exec);
    }
    /* Keep cold activation and execution separated by the same admission
       boundary, including a fresh read of all scalar inputs. */
    if (!block_frame(tstate, frame, code, exec, next_instr) ||
        !observers_allow_entry(tstate, frame, code) ||
        !read_inputs(frame, active, inputs))
    {
        return decline(exec);
    }
    int32_t scratch[_PY_JIT_PREFIX_SCRATCH_VALUES];
    _PyJitPrefixResult result;
    if (!_PyJitPrefix_Run(active, inputs, scratch, &result)) {
        return decline(exec);
    }
    /* All destinations were NULL, and every constructor below is infallible
       for this inline-value build. No observable state changes before here. */
    for (int i = 0; i < active->noutputs; i++) {
        const _PyJitPrefixOutput *output = &active->outputs[i];
        _PyStackRef value;
        if (output->kind == _PY_JIT_PREFIX_INT32) {
            value = PyStackRef_FromInt32(result.integers[i]);
        }
        else {
            assert(output->kind == _PY_JIT_PREFIX_FLOAT64);
            double literal;
            memcpy(&literal, &output->literal_bits, sizeof(literal));
            value = PyStackRef_FromDoubleNotNaN(literal);
        }
        frame->base[output->home] = value;
    }
    _PyJitPrefix_NoteSuccess(exec);
    return exec->words + active->continuation_word;
#else
    (void)tstate;
    (void)frame;
    (void)next_instr;
    return NULL;
#endif
}
