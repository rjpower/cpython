/*
 * Live-value C runtime helpers for compact polymorphic sequence unpacking
 * invoked from Method-JIT generated code via _PyJIT_OP_call_CValue*.
 *
 * Handles exact tuples, exact lists, and arbitrary iterables in one shared
 * L1i-resident routine and drains pending finalizers between coalesced unpack
 * words so destructor side effects stay observable at word boundaries.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_finalizer_queue.h"
#include "pycore_frame.h"
#include "pycore_instruments.h"
#include "pycore_interp_structs.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_list.h"
#include "pycore_object.h"
#include "pycore_rop_metadata.h"
#include "pycore_tuple.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"
#include "pycore_value_ops.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower/lower.h"

/* Compact polymorphic unpack helper invoked via _PyJIT_OP_call_CValue0 when
 * a method exceeds its inline unpack expansion budget (or for wide/cold
 * unpacks with all-local destinations).  Handles exact tuples, exact lists,
 * and arbitrary iterables in one shared L1i-resident routine so repetitive
 * unpack functions avoid L1i blowup and tuple<->list recompile thrashing. */
static Py_NO_INLINE int
mj_unpack_one_slow(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyIRWord *head, PyValueBorrow src_v,
                   PyValue *slots, int n, int nhead, int fixed,
                   int mark_disturbed, int publish_ip_on_slow)
{
    if (publish_ip_on_slow) {
        frame->instr_ptr = head;
    }
    if (!PyValue_IsObject(src_v)) {
        _PyErr_Format(tstate, PyExc_TypeError,
                      "cannot unpack non-iterable %.200s object",
                      PyValue_TYPE(src_v)->tp_name);
        return -1;
    }
    PyValue tmp_items[_PY_ROP_PARK];
    PyValue seq = PyValue_DUP(src_v);
    int ok = _PyEval_UnpackIterableValue(
        tstate, PyValue_AsKnownObjectBorrow(PyValue_Borrow(seq)),
        n, -1, tmp_items);
    PyValue_CLOSE(seq);
    if (!ok) {
        return -1;
    }
    int disturbed = 0;
    if ((head[0] & IR_F_LOCAL_B) == 0) {
        int src_slot = (int)IR_B(head[0]);
        PyValue taken = _PyFrame_TakeHome(frame, &slots[src_slot]);
        if (mark_disturbed && !disturbed) {
#ifdef Py_GIL_DISABLED
            _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
            frame->flags |= _PyFRAME_F_DISTURBED;
#endif
            disturbed = 1;
        }
        _PyValue_XCloseDraining(taken);
    }
    /* A local source rebound via f_locals during iteration can drop to
     * refcount 0 in PyValue_CLOSE(seq) above; drain before publishing dst 0. */
    if (Py_UNLIKELY(_PyFinalizerQueue_Pending(tstate))) {
        if (mark_disturbed && !disturbed) {
#ifdef Py_GIL_DISABLED
            _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
            frame->flags |= _PyFRAME_F_DISTURBED;
#endif
            disturbed = 1;
        }
        _PyFinalizerQueue_Drain(tstate);
    }
    assert(!_PyFinalizerQueue_Pending(tstate));
    if (n == 0) {
        return 0;
    }
    for (int k = 0; k < n; k++) {
        int dst = _PyIR_SpanElementAt(head, nhead, fixed, k);
        PyValue o = slots[dst];
        slots[dst] = tmp_items[k];
        if (Py_UNLIKELY(_PyValue_DropNoDealloc(o))) {
            _PyValue_RestoreLast(o);
            if (mark_disturbed && !disturbed) {
#ifdef Py_GIL_DISABLED
                _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
                frame->flags |= _PyFRAME_F_DISTURBED;
#endif
                disturbed = 1;
            }
            _PyValue_XCloseDraining(o);
        }
    }
    return 0;
}

static Py_NO_INLINE void
mj_unpack_one_word_rest(_PyInterpreterFrame *frame, _PyIRWord *head,
                        const PyValue *items, PyValue *slots, int n,
                        int nhead, int fixed, int k, PyValue last,
                        int mark_disturbed, int publish_ip_on_slow)
{
    _PyValue_RestoreLast(last);
    PyValue rem[_PY_ROP_PARK];
    for (int j = k + 1; j < n; j++) {
        rem[j - (k + 1)] = PyValue_DUP(items[j]);
    }
    if (publish_ip_on_slow) {
        frame->instr_ptr = head;
    }
    if (mark_disturbed) {
#ifdef Py_GIL_DISABLED
        _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
        frame->flags |= _PyFRAME_F_DISTURBED;
#endif
    }
    _PyValue_XCloseDraining(last);
    for (int j = k + 1; j < n; j++) {
        int dst = _PyIR_SpanElementAt(head, nhead, fixed, j);
        PyValue o = slots[dst];
        slots[dst] = rem[j - (k + 1)];
        _PyValue_XCloseDraining(o);
    }
}

static inline Py_ALWAYS_INLINE int
mj_unpack_one_word(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyIRWord *head, PyValueBorrow src_v,
                   PyValue *slots, int nhead, int fixed,
                   int mark_disturbed, int publish_ip_on_slow,
                   int known_local, int *out_ran_python)
{
    int n = (int)IR_A(*head);
    assert(n >= 0 && n <= _PY_ROP_PARK);
    const PyValue *items = NULL;

    if (PyValue_IsObject(src_v)) {
        PyObject *obj = PyValue_AsKnownObjectBorrow(src_v);
        PyTypeObject *tp = Py_TYPE(obj);
        if (tp == &PyTuple_Type) {
            if (PyTuple_GET_SIZE(obj) == (Py_ssize_t)n) {
                items = _PyTuple_ITEMS(obj);
            }
        }
#ifndef Py_GIL_DISABLED
        else if (tp == &PyList_Type) {
            if (PyList_GET_SIZE(obj) == (Py_ssize_t)n) {
                items = _PyList_ITEMS(obj);
            }
        }
#endif
    }
    if (items == NULL) {
        if (out_ran_python != NULL) {
            *out_ran_python = 1;
        }
        return mj_unpack_one_slow(tstate, frame, head, src_v, slots, n,
                                  nhead, fixed, mark_disturbed,
                                  publish_ip_on_slow);
    }
    if (!known_local && (head[0] & IR_F_LOCAL_B) == 0) {
        if (out_ran_python != NULL) {
            *out_ran_python = 1;
        }
        PyValue tmp_items[_PY_ROP_PARK];
        for (int k = 0; k < n; k++) {
            tmp_items[k] = PyValue_DUP(items[k]);
        }
        int src_slot = (int)IR_B(head[0]);
        PyValue taken = _PyFrame_TakeHome(frame, &slots[src_slot]);
        _PyValue_XCloseDraining(taken);
        for (int k = 0; k < n; k++) {
            int dst = _PyIR_SpanElementAt(head, nhead, fixed, k);
            PyValue o = slots[dst];
            slots[dst] = tmp_items[k];
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o))) {
                _PyValue_RestoreLast(o);
                if (publish_ip_on_slow) {
                    frame->instr_ptr = head;
                }
                if (mark_disturbed) {
#ifdef Py_GIL_DISABLED
                    _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
                    frame->flags |= _PyFRAME_F_DISTURBED;
#endif
                }
                _PyValue_XCloseDraining(o);
            }
        }
        return 0;
    }
    if (n == 0) {
        return 0;
    }

    if (fixed == 0 && (nhead == 1 || nhead == 0)) {
        int k = 0;
        if (nhead == 1) {
            int d = (int)(head[0] >> 52);
            PyValue o = slots[d];
            slots[d] = PyValue_DUP(items[0]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o))) {
                if (out_ran_python != NULL) {
                    *out_ran_python = 1;
                }
                mj_unpack_one_word_rest(frame, head, items, slots, n,
                                        nhead, fixed, 0, o,
                                        mark_disturbed, publish_ip_on_slow);
                return 0;
            }
            k = 1;
        }
        const _PyIRWord *ow = head + 1;
        while (k + 4 <= n) {
            uint64_t w = (*ow++) >> 16;
            int d0 = (int)(w & IR_FIELD_MAX);
            int d1 = (int)((w >> 12) & IR_FIELD_MAX);
            int d2 = (int)((w >> 24) & IR_FIELD_MAX);
            int d3 = (int)((w >> 36) & IR_FIELD_MAX);
            PyValue o0 = slots[d0];
            slots[d0] = PyValue_DUP(items[k]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o0))) {
                if (out_ran_python != NULL) {
                    *out_ran_python = 1;
                }
                mj_unpack_one_word_rest(frame, head, items, slots, n,
                                        nhead, fixed, k, o0,
                                        mark_disturbed, publish_ip_on_slow);
                return 0;
            }
            PyValue o1 = slots[d1];
            slots[d1] = PyValue_DUP(items[k + 1]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o1))) {
                if (out_ran_python != NULL) {
                    *out_ran_python = 1;
                }
                mj_unpack_one_word_rest(frame, head, items, slots, n,
                                        nhead, fixed, k + 1, o1,
                                        mark_disturbed, publish_ip_on_slow);
                return 0;
            }
            PyValue o2 = slots[d2];
            slots[d2] = PyValue_DUP(items[k + 2]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o2))) {
                if (out_ran_python != NULL) {
                    *out_ran_python = 1;
                }
                mj_unpack_one_word_rest(frame, head, items, slots, n,
                                        nhead, fixed, k + 2, o2,
                                        mark_disturbed, publish_ip_on_slow);
                return 0;
            }
            PyValue o3 = slots[d3];
            slots[d3] = PyValue_DUP(items[k + 3]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o3))) {
                if (out_ran_python != NULL) {
                    *out_ran_python = 1;
                }
                mj_unpack_one_word_rest(frame, head, items, slots, n,
                                        nhead, fixed, k + 3, o3,
                                        mark_disturbed, publish_ip_on_slow);
                return 0;
            }
            k += 4;
        }
        if (k < n) {
            uint64_t w = (*ow) >> 16;
            for (; k < n; k++, w >>= 12) {
                int d = (int)(w & IR_FIELD_MAX);
                PyValue o = slots[d];
                slots[d] = PyValue_DUP(items[k]);
                if (Py_UNLIKELY(_PyValue_DropNoDealloc(o))) {
                    if (out_ran_python != NULL) {
                        *out_ran_python = 1;
                    }
                    mj_unpack_one_word_rest(frame, head, items, slots, n,
                                            nhead, fixed, k, o,
                                            mark_disturbed, publish_ip_on_slow);
                    return 0;
                }
            }
        }
    }
    else {
        for (int k = 0; k < n; k++) {
            int dst = _PyIR_SpanElementAt(head, nhead, fixed, k);
            PyValue o = slots[dst];
            slots[dst] = PyValue_DUP(items[k]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o))) {
                if (out_ran_python != NULL) {
                    *out_ran_python = 1;
                }
                mj_unpack_one_word_rest(frame, head, items, slots, n,
                                        nhead, fixed, k, o,
                                        mark_disturbed, publish_ip_on_slow);
                return 0;
            }
        }
    }
    return 0;
}

/* Shared runtime observer-fence check for multi-word C helpers (e.g.
 * coalesced unpack runs): if instrumentation is stale, re-instrument the code
 * object first so _PyObserver_FenceRequired and _PyEval_JitInterpret see
 * up-to-date observed state. Returns 1 to divert, 0 to continue, -1 on error. */
Py_NO_INLINE int
_PyMethodRuntime_NeedsDiversion(PyThreadState *tstate,
                                _PyInterpreterFrame *frame)
{
    _PyCodeExec *exec = _PyFrame_Exec(frame);
    PyCodeObject *code = exec->code;
#ifdef Py_GIL_DISABLED
    int check_inst = 1;
#else
    int check_inst = (tstate->tracing == 0);
#endif
    if (check_inst) {
        uintptr_t global_ver =
            _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker)
            & ~_PY_EVAL_EVENTS_MASK;
        uintptr_t code_ver =
            FT_ATOMIC_LOAD_UINTPTR_ACQUIRE(code->_co_instrumentation_version)
            & ~_PyCode_OBSERVED_MARK;
        if (Py_UNLIKELY(global_ver != code_ver)) {
            if (_Py_Instrument(code, tstate->interp)) {
                return -1;
            }
        }
    }
    if (_PyObserver_FenceRequired(tstate, frame) ||
        exec->jit_entries == NULL)
    {
        return 1;
    }
    return 0;
}

static inline Py_ALWAYS_INLINE PyValue
mj_unpack_compact_impl(PyValueBorrow src_v, int mark_disturbed)
{
    PyThreadState *tstate = _PyThreadState_GET();
    _PyInterpreterFrame *frame = tstate->current_frame;
    _PyIRWord *head = frame->instr_ptr;
    PyValue *slots = _PyFrame_Slots(frame);
    const _PyIRFormat *fmt = _PyIR_FormatOf(ROP_HANDLER_Unpack_Generic);
    int nhead = _PyIR_SpanHeadElements(fmt);
    int fixed = fmt->fixed_words;
    if (mj_unpack_one_word(tstate, frame, head, src_v, slots,
                           nhead, fixed, mark_disturbed, 0, 0, NULL) < 0)
    {
        return PyValue_NULL;
    }
    if (mark_disturbed) {
#ifdef Py_GIL_DISABLED
        _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
        frame->flags |= _PyFRAME_F_DISTURBED;
#endif
    }
    return PyValue_None;
}

/* Execute a coalesced run of `count` consecutive local-destination Unpack
 * words. Returns PyValue_None when all words complete in JIT mode, PyValue_True
 * when observation/diversion became active (leaving frame->instr_ptr at the
 * completed word and frame->return_pc at the next word for MJ_TERM_EXIT_REDIRECT),
 * or PyValue_NULL on exception (with frame->instr_ptr at the failing word). */
static inline Py_ALWAYS_INLINE PyValue
mj_unpack_compact_run_impl(const PyValue *args, int mark_disturbed)
{
    PyThreadState *tstate = _PyThreadState_GET();
    _PyInterpreterFrame *frame = tstate->current_frame;
    _PyIRWord *head = frame->instr_ptr;
    Py_ssize_t count = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[0]));
    assert(count > 0);
    PyValue *slots = _PyFrame_Slots(frame);
    const _PyIRFormat *fmt = _PyIR_FormatOf(ROP_HANDLER_Unpack_Generic);
    int nhead = _PyIR_SpanHeadElements(fmt);
    int fixed = fmt->fixed_words;
    for (Py_ssize_t r = 0; r < count; r++) {
        int n = (int)IR_A(*head);
        int src_slot = (int)IR_B(*head);
        int ran_python = 0;
        if (mj_unpack_one_word(tstate, frame, head,
                               PyValue_Borrow(slots[src_slot]), slots,
                               nhead, fixed, mark_disturbed, 1, 1,
                               &ran_python) < 0)
        {
            return PyValue_NULL;
        }
        /* Drain pending finalizers between logical unpack words so
         * displaced values' __del__ executes strictly before the next unpack
         * reads its source (matching per-word interpreter drain semantics). */
        if (Py_UNLIKELY(_PyFinalizerQueue_Pending(tstate))) {
            ran_python = 1;
            frame->instr_ptr = head;
#ifdef Py_GIL_DISABLED
            _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
            frame->flags |= _PyFRAME_F_DISTURBED;
#endif
            _PyFinalizerQueue_Drain(tstate);
        }
        /* Word-boundary drain invariant: no finalizer may remain queued
         * between coalesced unpack words before the next word reads its source. */
        assert(!_PyFinalizerQueue_Pending(tstate));
        int extra = n > nhead ? ((n - nhead + 3) >> 2) : 0;
        _PyIRWord *next_head = head + (size_t)(1 + fixed + extra);
#ifdef Py_GIL_DISABLED
        int check_divert = 1;
#else
        int check_divert = ran_python;
#endif
        if (Py_UNLIKELY(check_divert)) {
            int div = _PyMethodRuntime_NeedsDiversion(tstate, frame);
            if (div < 0) {
                frame->instr_ptr = head;
                return PyValue_NULL;
            }
            if (div > 0) {
                if (frame->return_pc == &_PyEval_SwitchWord) {
                    _PyEval_SwitchDrop(tstate, frame);
                }
                frame->instr_ptr = head;
                frame->return_pc = next_head;
                if (mark_disturbed) {
#ifdef Py_GIL_DISABLED
                    _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
                    frame->flags |= _PyFRAME_F_DISTURBED;
#endif
                }
                assert(frame->instr_ptr == head);
                assert(frame->return_pc == next_head);
                assert(!_PyFinalizerQueue_Pending(tstate));
                return PyValue_True;
            }
#ifndef Py_GIL_DISABLED
            /* Word-boundary observer invariant: continuing in JIT mode requires
             * no active observer fence and live jit_entries on the frame exec. */
            assert(!_PyObserver_FenceRequired(tstate, frame));
            assert(_PyFrame_Exec(frame)->jit_entries != NULL);
#endif
        }
        assert(!_PyFinalizerQueue_Pending(tstate));
        head = next_head;
    }
    if (mark_disturbed) {
#ifdef Py_GIL_DISABLED
        _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
        frame->flags |= _PyFRAME_F_DISTURBED;
#endif
    }
    assert(!_PyFinalizerQueue_Pending(tstate));
    return PyValue_None;
}

PyValue
_PyMethodRuntime_UnpackCompactDisturb(PyValueBorrow src_v, const PyValue *args,
                          Py_ssize_t nargs, PyObject *kwnames)
{
    (void)args;
    (void)nargs;
    (void)kwnames;
    return mj_unpack_compact_impl(src_v, 1);
}

PyValue
_PyMethodRuntime_UnpackCompactNodisturb(PyValueBorrow src_v, const PyValue *args,
                            Py_ssize_t nargs, PyObject *kwnames)
{
    (void)args;
    (void)nargs;
    (void)kwnames;
    return mj_unpack_compact_impl(src_v, 0);
}

PyValue
_PyMethodRuntime_UnpackCompactRunDisturb(PyValueBorrow src_v, const PyValue *args,
                              Py_ssize_t nargs, PyObject *kwnames)
{
    (void)src_v;
    (void)nargs;
    (void)kwnames;
    return mj_unpack_compact_run_impl(args, 1);
}

PyValue
_PyMethodRuntime_UnpackCompactRunNodisturb(PyValueBorrow src_v, const PyValue *args,
                                Py_ssize_t nargs, PyObject *kwnames)
{
    (void)src_v;
    (void)nargs;
    (void)kwnames;
    return mj_unpack_compact_run_impl(args, 0);
}

int
_PyMethodRuntime_IsSelfDivertingCallFn(const void *fn)
{
    return fn == (const void *)&_PyMethodRuntime_UnpackCompactRunDisturb ||
           fn == (const void *)&_PyMethodRuntime_UnpackCompactRunNodisturb;
}

#endif  /* _PY_JIT_SUPPORTED */
