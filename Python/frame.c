#define _PY_INTERPRETER

#include "Python.h"
#include "pycore_ceval.h"         // _PyEvalActivation
#include "pycore_frame.h"         // _PyFrame_New_NoTrack()
#include "pycore_gc.h"            // _PyGC_VisitFrameStack()
#include "pycore_interpframe.h"   // _PyFrame_GetCode()
#include "pycore_genobject.h"     // _PyGen_GetGeneratorFromFrame()
#include "pycore_pyerrors.h"      // _PyErr_ClearExcState()
#include "pycore_pystate.h"       // HEAD_LOCK(), thread enumeration
#include "pycore_value.h"      // _Py_VISIT_VALUE()

void
_PyFrame_CopyConstSlotsMore(PyValue *dst, const PyValueBorrow *src, int n)
{
    size_t count = (size_t)(n + (n & 1)) - IR_CONST_IMAGE_MAX;
    memcpy(dst + IR_CONST_IMAGE_MAX, src + IR_CONST_IMAGE_MAX,
           count * sizeof(PyValue));
}

void
_PyFrame_ZeroConstSlotsMore(PyValue *dst, int n)
{
    size_t count = (size_t)(n + (n & 1)) - IR_CONST_IMAGE_MAX;
    memset(dst + IR_CONST_IMAGE_MAX, 0, count * sizeof(PyValue));
}

void
_PyFrame_ClearUpper(PyValue *begin, PyValue *end)
{
    _PyFrame_ClearRange(begin, end);
}

void
_PyFrame_ClearUpperNoDrain(PyValue *begin, PyValue *end)
{
    _PyFrame_ClearRangeNoDrain(begin, end);
}


void
_PyFrame_PromoteBorrowedAbove(PyThreadState *tstate, _PyInterpreterFrame *target,
                              bool walk_other_threads)
{
    if (target == NULL) {
        return;
    }
    if (target->owner == FRAME_OWNED_BY_FRAME_OBJECT) {
        assert(!_PyFrame_HasBorrowedFunc(target));
        return;
    }
    _PyFrame_PromoteBorrowedFunc(target);
    if (tstate == NULL) {
        return;
    }
    for (_PyInterpreterFrame *f = tstate->current_frame; f != NULL; f = f->previous) {
        if (f->owner == FRAME_OWNED_BY_THREAD) {
            _PyFrame_PromoteBorrowedFunc(f);
        }
        if (f == target) {
            return;
        }
    }
    if (walk_other_threads &&
        (target->owner == FRAME_OWNED_BY_THREAD ||
         target->owner == FRAME_OWNED_BY_GENERATOR)) {
        PyInterpreterState *interp = tstate->interp;
        HEAD_LOCK(interp->runtime);
        _Py_FOR_EACH_TSTATE_UNLOCKED(interp, ts) {
            if (ts == tstate) {
                continue;
            }
            for (_PyInterpreterFrame *f = ts->current_frame; f != NULL; f = f->previous) {
                if (f == target) {
                    for (_PyInterpreterFrame *g = ts->current_frame; g != NULL; g = g->previous) {
                        if (g->owner == FRAME_OWNED_BY_THREAD) {
                            _PyFrame_PromoteBorrowedFunc(g);
                        }
                        if (g == target) {
                            break;
                        }
                    }
                    HEAD_UNLOCK(interp->runtime);
                    return;
                }
            }
        }
        HEAD_UNLOCK(interp->runtime);
    }
}


int
_PyFrame_Traverse(_PyInterpreterFrame *frame, visitproc visit, void *arg)
{
    Py_VISIT(frame->frame_obj);
    if (!_PyFrame_HasBorrowedFunc(frame)) {
        Py_VISIT(frame->f_funcobj);
    }
    // A thread frame borrows its code unless it owns it
    if (frame->owner != FRAME_OWNED_BY_THREAD || _PyFrame_OwnsCode(frame)) {
        Py_VISIT(frame->f_executable);
    }
    return _PyGC_VisitFrameStack(frame, visit, arg);
}

static inline PyFrameObject *
frame_get_obj(const _PyInterpreterFrame *frame)
{
    if (frame->owner == FRAME_OWNED_BY_FRAME_OBJECT) {
        return (PyFrameObject *)((char *)frame - offsetof(PyFrameObject, _f_frame_data));
    }
    return frame->frame_obj;
}

PyObject *
_PyFrame_GetLocalsObj(const _PyInterpreterFrame *frame)
{
    PyFrameObject *f = frame_get_obj(frame);
    return f != NULL ? f->f_locals : NULL;
}

int
_PyFrame_SetLocalsSlow(_PyInterpreterFrame *frame, PyObject *locals)
{
    assert(locals != NULL);
    PyFrameObject *f = frame_get_obj(frame);
    if (f == NULL) {
        f = _PyFrame_MakeAndSetFrameObject(frame);
        if (f == NULL) {
            Py_DECREF(locals);
            return -1;
        }
    }
    assert(f->f_locals == NULL);
    f->f_locals = locals;
    if (!_PyObject_GC_IS_TRACKED((PyObject *)f)) {
        _PyObject_GC_TRACK((PyObject *)f);
    }
    _PyFrame_SetCold(frame);
    return 0;
}

PyFrameObject *
_PyFrame_MakeAndSetFrameObject(_PyInterpreterFrame *frame)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate != NULL && tstate->current_frame == frame &&
        frame->owner != FRAME_OWNED_BY_FRAME_OBJECT)
    {
        _PyFrame_PromoteBorrowedFunc(frame);
    }
    else {
        _PyFrame_PromoteBorrowedAbove(tstate, frame, false);
    }
    PyObject *exc = tstate->current_exception;
    tstate->current_exception = NULL;
    if (_PyFrame_HasPendingKwargs(frame) && _PyFrame_MaterializeKwargs(frame) < 0) {
        Py_XDECREF(exc);
        return NULL;
    }

    PyCodeObject *co = _PyFrame_GetCode(frame);
    if (co != NULL) {
        _PyCode_PinExecImage((_PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(co->_co_exec));
    }
    PyFrameObject *f = _PyFrame_New_NoTrack(co);
    if (f == NULL) {
        Py_XDECREF(exc);
        return NULL;
    }
    tstate->current_exception = exc;

    // GH-97002: There was a time when a frame object could be created when we
    // are allocating the new frame object f above, so frame->frame_obj would
    // be assigned already. That path does not exist anymore. We won't call any
    // Python code in this function and garbage collection will not run.
    // Notice that _PyFrame_New_NoTrack() can potentially raise a MemoryError,
    // but it won't allocate a traceback until the frame unwinds, so we are safe
    // here.
    assert(frame->owner != FRAME_OWNED_BY_FRAME_OBJECT);
    f->f_frame = frame;
#ifdef Py_GIL_DISABLED
    PyFrameObject *expected = NULL;
    if (!_Py_atomic_compare_exchange_ptr(&frame->frame_obj, &expected, f)) {
        Py_DECREF(f);
        return expected;
    }
#else
    assert(frame->frame_obj == NULL);
    frame->frame_obj = f;
#endif
    // The frame's return takes the general retire
    _PyFrame_SetCold(frame);
    return f;
}

int
_PyFrame_MaterializeKwargs(_PyInterpreterFrame *frame)
{
    if (!_PyFrame_HasPendingKwargs(frame)) {
        return 0;
    }
    uint16_t slot = _PyFrame_PendingKwargsSlot(frame);
    assert(slot < _PyFrame_Exec(frame)->nfixed);
    assert(PyValue_IsNull(frame->slots[slot]));
    /* As for frame-object allocation above, GC is scheduled, not run here.
     * Install the owner before a subsequent poll can invoke an observer. */
    PyObject *dict = PyDict_New();
    if (dict == NULL) {
        return -1;
    }
    frame->slots[slot] = PyValue_FromObjectSteal(dict);
    _PyFrame_ClearPendingKwargs(frame);
    return 0;
}

/* Move a frame that a frame object outlives into that object. Every slot
 * holds a value or NULL. */
static void
take_ownership(PyFrameObject *f, _PyInterpreterFrame *frame)
{
    Py_BEGIN_CRITICAL_SECTION(f);
    assert(frame->owner < FRAME_OWNED_BY_INTERPRETER);
    assert(frame->owner != FRAME_OWNED_BY_FRAME_OBJECT);
    _PyInterpreterFrame *new_frame = (_PyInterpreterFrame *)f->_f_frame_data;
    _PyFrame_PromoteBorrowedFunc(frame);
    _PyFrame_Copy(frame, new_frame);
    // The frame object counts the code; the source frame keeps what it had
    // (a thread frame borrows it unless owns_code)
    Py_INCREF(new_frame->f_executable);
    f->f_frame = new_frame;
    new_frame->owner = FRAME_OWNED_BY_FRAME_OBJECT;
    if (_PyFrame_IsIncomplete(new_frame)) {
        // This may be a newly-created generator or coroutine frame. Since it's
        // dead anyways, just pretend that the first RESUME ran:
        new_frame->instr_ptr = new_frame->ir_words
            + _PyFrame_Exec(new_frame)->first_traceable + 1;
    }
    assert(!_PyFrame_IsIncomplete(new_frame));
    assert(f->f_back == NULL);
    _PyInterpreterFrame *prev = _PyFrame_GetFirstComplete(frame->previous);
    if (prev) {
        assert(prev->owner < FRAME_OWNED_BY_INTERPRETER);
        PyObject *exc = PyErr_GetRaisedException();
        /* Link PyFrameObjects.f_back and remove link through _PyInterpreterFrame.previous */
        PyFrameObject *back = _PyFrame_GetFrameObject(prev);
        if (back == NULL) {
            /* Memory error here. */
            assert(PyErr_ExceptionMatches(PyExc_MemoryError));
            /* Nothing we can do about it */
            PyErr_Clear();
        }
        else {
            f->f_back = (PyFrameObject *)Py_NewRef(back);
        }
        PyErr_SetRaisedException(exc);
    }
    if (!_PyObject_GC_IS_TRACKED((PyObject *)f)) {
        _PyObject_GC_TRACK((PyObject *)f);
    }
    Py_END_CRITICAL_SECTION();
}

#ifdef Py_DEBUG
// An index is valid only on the evaluation stack, never in a local.
static bool
is_well_formed(PyValue ref, bool in_stack)
{
    if (!PyValue_IsTaggedIndex(ref)) {
        _PyValue_RecheckHome(ref);
    }
    if (PyValue_IsInlineInt(ref)) {
        return true;  // Every word in the int region is an int.
    }
    if (PyValue_IsInlineFloat(ref)) {
        return !isnan(PyValue_InlineFloat(ref));
    }
    if (PyValue_IsTaggedIndex(ref)) {
        return in_stack;
    }
    if (PyValue_IsNull(ref)) {
        return true;
    }
    return !PyValue_IsMalformed(ref)
           && Py_TYPE(PyValue_AsKnownObjectBorrow(ref)) != NULL;
}

static void
check_frame_extent(_PyInterpreterFrame *frame, int extent)
{
    assert(extent >= 0 && extent <= _PyFrame_NumSlots(frame));
    PyValue *stack_base = _PyFrame_Stackbase(frame);
    PyValue *end = frame->slots + extent;
    for (PyValue *sp = frame->slots; sp < end; sp++) {
        if (!is_well_formed(*sp, sp >= stack_base)) {
            _Py_FatalErrorFormat(__func__,
                "malformed value 0x%" PRIx64 " in slot %d",
                (uint64_t)_PyValue_Word(*sp), (int)(sp - frame->slots));
        }
    }
}

void
_PyValue_CheckFrame(_PyInterpreterFrame *frame)
{
    check_frame_extent(frame, _PyFrame_NumSlots(frame));
}

void
_PyValue_CheckFrameExtent(_PyInterpreterFrame *frame, int extent)
{
    check_frame_extent(frame, extent);
}
#endif

void
_PyFrame_ClearLocals(_PyInterpreterFrame *frame)
{
    /* Called from frame_dealloc_owned() and frame_tp_clear() (GC and
     * frame.clear()): keep non-draining so tp_dealloc / GC never run Python
     * and frame.clear() preserves callback local writes per jit.md 2.5. */
    _PyFrame_ClearSlotsNoDrain(frame, _PyFrame_NumSlots(frame));
}

static void
frame_clear_except_code_impl(_PyInterpreterFrame *frame, int extent, bool drain)
{
    assert(extent >= 0 && extent <= _PyFrame_NumSlots(frame));
    // GH-99729: Clearing this frame can expose the stack (via finalizers). It's
    // crucial that this frame has been unlinked, and is no longer visible:
    assert(_PyThreadState_GET()->current_frame != frame);
    assert(frame->owner != FRAME_OWNED_BY_GENERATOR ||
           FT_ATOMIC_LOAD_INT8_RELAXED(
               _PyGen_GetGeneratorFromFrame(frame)->gi_frame_state) == FRAME_CLEARED);
#ifndef Py_GIL_DISABLED
    if (Py_UNLIKELY(_PyFrame_HasLazyTB(frame))) {
        _PyFrame_MaterializeLazyTB(frame);
    }
#endif
    /* Capture the slot layout before any draining close (including dropping a
     * uniquely referenced PyFrameObject whose weakref callbacks can replace
     * fn.__code__ and free a departed frame's borrowed f_executable / exec). */
    const _PyCodeExec *exec = _PyFrame_Exec(frame);
    assert(extent >= (int)exec->nfixed);
    uint16_t const_first = exec->const_first;
    uint16_t nconst = exec->nconst;
    PyFrameObject *f = FT_ATOMIC_LOAD_PTR_RELAXED(frame->frame_obj);
    // The owners parked by writes to the frame's locals while it waited: no
    // operation of the frame can read them now.  They close last.
    _PyFrameParked *parked = NULL;
    if (f != NULL) {
        f->f_line_next = -1;
        FT_ATOMIC_STORE_PTR_RELAXED(frame->frame_obj, NULL);
        parked = _PyFrame_TakeParked(f);
        if (!_PyObject_IsUniquelyReferenced((PyObject *)f)) {
            // The frame object keeps the locals, but nothing reads the
            // discard slot: release its value, or a traceback would keep a
            // discarded result (and what it refers to) alive.  The frame
            // moves into its object first, and the values close last, as no
            // finalizer may run before the frame writes are done.
            PyValue *slot = frame->slots + _PyFrame_DiscardSlot(frame);
            PyValue discarded = *slot;
            *slot = PyValue_NULL;
            take_ownership(f, frame);
            Py_DECREF(f);
            if (drain) {
                _PyValue_XCloseDraining(discarded);
            }
            else {
                PyValue_XCLOSE(discarded);
            }
            _PyFrame_CloseParked(parked);
            if (drain && parked != NULL) {
                _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
            }
            return;
        }
#ifdef Py_DEBUG
        if (drain) {
            _PyValue_CheckFrameExtent(frame, extent);
        }
#endif
        if (drain) {
            _PyObject_DecRefDraining((PyObject *)f);
        }
        else {
            Py_DECREF(f);
        }
    }
    else {
#ifdef Py_DEBUG
        if (drain) {
            _PyValue_CheckFrameExtent(frame, extent);
        }
#endif
    }
    if (drain) {
        _PyFrame_ClearSlotsWithLayout(frame, extent, const_first, nconst);
    }
    else {
        _PyFrame_ClearSlotsNoDrain(frame, extent);
    }
    if (_PyFrame_HasBorrowedFunc(frame)) {
        frame->flags &= (uint8_t)~_PyFRAME_F_BORROWED_FUNC;
        frame->f_funcobj = NULL;
    }
    else {
        PyObject *func = (PyObject *)frame->f_funcobj;
        frame->f_funcobj = NULL;
        if (drain) {
            _PyObject_XDecRefDraining(func);
        }
        else {
            Py_XDECREF(func);
        }
    }
    _PyFrame_CloseParked(parked);
    if (drain && parked != NULL) {
        _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
    }
}

void
_PyFrame_ClearExceptCode(_PyInterpreterFrame *frame, int extent)
{
    frame_clear_except_code_impl(frame, extent, true);
}

static void
frame_clear_generator_impl(PyGenObject *gen, int extent, bool allow_drain)
{
    _PyInterpreterFrame *frame = &gen->gi_iframe;
    assert(!_PyFrame_HasBorrowedFunc(frame));
    assert(FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state) == FRAME_CLEARED);
    // GH-99729: a finalizer can expose the stack, so the frame is unlinked
    assert(_PyThreadState_GET()->current_frame != frame);
    PyThreadState *tstate = _PyThreadState_GET();
    bool drain = allow_drain &&
                 (Py_REFCNT((PyObject *)gen) != 0) &&
                 tstate != NULL &&
                 _Py_atomic_load_int_relaxed(&tstate->interp->gc.collecting) == 0;
    Py_BEGIN_CRITICAL_SECTION(gen);
    if (Py_UNLIKELY(frame->frame_obj != NULL)) {
        frame_clear_except_code_impl(frame, extent, drain);
    }
    else if (drain) {
        _PyFrame_ClearSlots(frame, extent);
        PyObject *func = (PyObject *)frame->f_funcobj;
        frame->f_funcobj = NULL;
        _PyObject_XDecRefDraining(func);
    }
    else {
        _PyFrame_ClearSlotsNoDrain(frame, extent);
        Py_CLEAR(frame->f_funcobj);
    }
    Py_END_CRITICAL_SECTION();
    _PyErr_ClearExcState(&gen->gi_exc_state);
}

void
_PyFrame_ClearGenerator(PyGenObject *gen, int extent)
{
    frame_clear_generator_impl(gen, extent, true);
}

void
_PyFrame_ClearGeneratorNoDrain(PyGenObject *gen, int extent)
{
    frame_clear_generator_impl(gen, extent, false);
}

/* Unstable API functions */

PyObject *
PyUnstable_InterpreterFrame_GetCode(struct _PyInterpreterFrame *frame)
{
    return Py_NewRef(frame->f_executable != NULL
                     ? (PyObject *)frame->f_executable : Py_None);
}

// NOTE: We allow racy accesses to the instruction pointer from other threads
// for sys._current_frames() and similar APIs.
int _Py_NO_SANITIZE_THREAD
PyUnstable_InterpreterFrame_GetLasti(struct _PyInterpreterFrame *frame)
{
    return _PyCode_WordOffset(_PyFrame_GetCode(frame),
                              _PyFrame_InstrOffset(frame, frame->instr_ptr));
}

int _Py_NO_SANITIZE_THREAD
PyUnstable_InterpreterFrame_GetLine(_PyInterpreterFrame *frame)
{
    return PyCode_Addr2Line(_PyFrame_GetCode(frame),
                            PyUnstable_InterpreterFrame_GetLasti(frame));
}

typedef struct _PySuspendedCodeNode {
    PyCodeObject *code;
    struct _PySuspendedCodeNode *next;
} _PySuspendedCodeNode;

static uint32_t
count_visible_activations_locked(PyInterpreterState *interp)
{
    uint32_t visible = 0;
    _Py_FOR_EACH_TSTATE_UNLOCKED(interp, ts) {
        _PyThreadStateImpl *impl = (_PyThreadStateImpl *)ts;
        for (_PyEvalActivation *a = impl->eval_activation;
             a != NULL; a = a->previous)
        {
            visible++;
        }
    }
    return visible;
}

static uint32_t
load_eval_activations(const PyInterpreterState *interp)
{
#ifdef Py_GIL_DISABLED
    return _Py_atomic_load_uint32(&interp->ceval.eval_activations);
#else
    return interp->ceval.eval_activations;
#endif
}

bool
_PyEval_HasSuspendedActivations(PyInterpreterState *interp)
{
    HEAD_LOCK(interp->runtime);
    uint32_t visible = count_visible_activations_locked(interp);
    uint32_t active = load_eval_activations(interp);
    HEAD_UNLOCK(interp->runtime);
#ifndef Py_GIL_DISABLED
    assert(visible <= active);
#endif
    return visible < active;
}

static void
own_code_in_chain(_PyInterpreterFrame *f, PyFunctionObject *func)
{
    for (; f != NULL; f = f->previous) {
        if (f->owner == FRAME_OWNED_BY_THREAD && f->f_funcobj == func &&
            !_PyFrame_OwnsCode(f))
        {
            Py_INCREF(f->f_executable);
            _PyFrame_SetOwnsCode(f);
        }
    }
}

static void
own_mismatched_code_in_chain(_PyInterpreterFrame *f)
{
    for (; f != NULL; f = f->previous) {
        if (f->owner == FRAME_OWNED_BY_THREAD && !_PyFrame_OwnsCode(f) &&
            f->f_executable != NULL)
        {
            PyObject *func_code = f->f_funcobj != NULL
                ? FT_ATOMIC_LOAD_PTR_ACQUIRE(f->f_funcobj->func_code)
                : NULL;
            if (func_code != (PyObject *)f->f_executable) {
                Py_INCREF(f->f_executable);
                _PyFrame_SetOwnsCode(f);
            }
        }
    }
}

void
_PyFrame_OwnCodeOfFunction(PyInterpreterState *interp, PyFunctionObject *func,
                           PyCodeObject *old_code)
{
    uint32_t visible = 0;
    HEAD_LOCK(interp->runtime);
    _Py_FOR_EACH_TSTATE_UNLOCKED(interp, ts) {
        _PyThreadStateImpl *impl = (_PyThreadStateImpl *)ts;
        own_code_in_chain(ts->current_frame, func);
        for (_PyEvalActivation *a = impl->eval_activation;
             a != NULL; a = a->previous)
        {
            visible++;
            own_code_in_chain(a->entry.frame.previous, func);
        }
    }
    uint32_t active = load_eval_activations(interp);
    HEAD_UNLOCK(interp->runtime);
#ifndef Py_GIL_DISABLED
    assert(visible <= active);
#endif
    if (visible < active && old_code != NULL) {
        /* A suspended C-stack activation hides its frame chain from the walk
         * above.  Retain old_code until every activation is visible again and
         * _PyFrame_DrainSuspendedCodes() can promote any resumed borrowing
         * frames before dropping the deferred reference. */
        _PySuspendedCodeNode *node = PyMem_RawMalloc(sizeof(*node));
        if (node != NULL) {
            node->code = (PyCodeObject *)Py_NewRef((PyObject *)old_code);
            node->next = interp->ceval.suspended_codes;
            interp->ceval.suspended_codes = node;
        }
        else {
            Py_INCREF(old_code);
        }
    }
}

void
_PyFrame_DrainSuspendedCodes(PyInterpreterState *interp)
{
    if (interp == NULL || interp->ceval.suspended_codes == NULL) {
        return;
    }
    HEAD_LOCK(interp->runtime);
    uint32_t visible = count_visible_activations_locked(interp);
    uint32_t active = load_eval_activations(interp);
    if (visible < active) {
        HEAD_UNLOCK(interp->runtime);
        return;
    }
    _Py_FOR_EACH_TSTATE_UNLOCKED(interp, ts) {
        _PyThreadStateImpl *impl = (_PyThreadStateImpl *)ts;
        own_mismatched_code_in_chain(ts->current_frame);
        for (_PyEvalActivation *a = impl->eval_activation;
             a != NULL; a = a->previous)
        {
            own_mismatched_code_in_chain(a->entry.frame.previous);
        }
    }
    _PySuspendedCodeNode *nodes = interp->ceval.suspended_codes;
    interp->ceval.suspended_codes = NULL;
    HEAD_UNLOCK(interp->runtime);

    PyObject *exc = PyErr_GetRaisedException();
    while (nodes != NULL) {
        _PySuspendedCodeNode *next = nodes->next;
        Py_DECREF(nodes->code);
        PyMem_RawFree(nodes);
        nodes = next;
    }
    PyErr_SetRaisedException(exc);
}

void
_PyFrame_FiniSuspendedCodes(PyInterpreterState *interp)
{
    if (interp == NULL) {
        return;
    }
    _PySuspendedCodeNode *nodes = interp->ceval.suspended_codes;
    interp->ceval.suspended_codes = NULL;
    while (nodes != NULL) {
        _PySuspendedCodeNode *next = nodes->next;
        Py_DECREF(nodes->code);
        PyMem_RawFree(nodes);
        nodes = next;
    }
}
