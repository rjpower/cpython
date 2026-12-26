/* Evaluator-only leaf helpers and prototypes (shared ROP leaf declarations and
 * inline helpers live in Include/internal/pycore_rop_leaves.h).
 * Included only by ceval_shared.h. */

#ifndef Py_CEVAL_LEAVES_H
#define Py_CEVAL_LEAVES_H

#ifndef Py_CEVAL_SHARED_H
#  error "include ceval_shared.h, not this header"
#endif

/* ---- Python/register_ops/attrs.rop ---- */

Py_NO_INLINE PyValue
_PyRop_SuperCall(PyValueBorrow sup, PyValueBorrow cls, PyValueBorrow self,
                 bool explicit);

void _PyEval_rop_take_items(const _PyRopSpan *span, PyValue *vals);
void _PyEval_rop_borrow_items(const _PyRopSpan *span, PyValueBorrow *vals);

/* The argument that the CALL event reports besides `super`: the class, or
 * MISSING when the class was implied */
static inline PyValueBorrow
_PyRop_SuperEventArg(PyValueBorrow cls, bool explicit)
{
    return explicit ? cls
                    : PyValue_FromObjectBorrow(&_PyInstrumentation_MISSING);
}

/* The attribute of super(...) from super, the class and the receiver, all
 * borrowed: the row retires them.  With observed
 * set, the CALL event runs before the call and C_RETURN or C_RAISE after it,
 * as INSTRUMENTED_LOAD_SUPER_ATTR did; a callback that raises in C_RETURN
 * closes the super object. */
static inline PyValue
rop_super_lookup(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *site, PyValueBorrow sup, PyValueBorrow cls,
                 PyValueBorrow self, bool explicit, PyObject *name,
                 bool observed)
{
    PyValue attr = PyValue_NULL;
    PyValueBorrow arg = _PyRop_SuperEventArg(cls, explicit);
    if (observed &&
        (_Py_call_instrumentation_2args)(tstate, PY_MONITORING_EVENT_CALL,
                                         frame, site, sup, arg) < 0) {
        goto done;
    }
    PyValue super = _PyRop_SuperCall(sup, cls, self, explicit);
    if (PyValue_IsNull(super)) {
        if (observed) {
            (_Py_call_instrumentation_exc2)(
                tstate, PY_MONITORING_EVENT_C_RAISE, frame, site, sup, arg);
        }
        goto done;
    }
    if (observed &&
        (_Py_call_instrumentation_2args)(tstate, PY_MONITORING_EVENT_C_RETURN,
                                         frame, site, sup, arg) < 0) {
        PyValue_CLEAR(super);
        goto done;
    }
    attr = (_PyValue_GetAttr)(PyValue_Borrow(super), name);
    PyValue_CLOSE(super);
done:
    return attr;
}

/* Check if a 'cls' provides the given special method. */
static inline int
type_has_special_method(PyTypeObject *cls, PyObject *name)
{
    assert(!PyErr_Occurred());
    PyObject *r = _PyType_LookupRef(cls, name);
    int res = r != NULL && Py_TYPE(r)->tp_descr_get != NULL;
    Py_XDECREF(r);
    return res;
}

/* ---- Python/register_ops/calls.rop ---- */

/* The Interrupt operand of a call word: whether the call polls when it
 * returns (INTERRUPTIBLE is 0) */
static inline bool
_PyRop_Polls(uint32_t interrupt)
{
    return interrupt == 0;
}

/* ---- Python/register_ops/displays.rop ---- */

PyValue _PyRop_BuildList(PyValue *vals, Py_ssize_t n);
PyValue _PyRop_BuildSet(PyValue *vals, Py_ssize_t n);
PyValue _PyRop_BuildMap(PyValue *vals, Py_ssize_t n);
PyObject *_PyRop_StageIterable(PyValueBorrow source, int before, int after,
                               Py_ssize_t count);
PyObject *_PyRop_CopyList(PyValueBorrow source, Py_ssize_t n);

/* ---- Python/register_ops/items.rop ---- */

/* The helpers of the generator transfer labels (Python/ceval_generator.h),
 * which are in the evaluator below. */

static inline PyValue
generator_payload(_PyIRWord payload)
{
    return _PyValue_FromTransferWord(payload);
}

static inline uint64_t
generator_control_generation(_PyInterpreterFrame *frame)
{
    /* Interpreter entry frames do not initialize frame_obj. */
    if (frame->owner == FRAME_OWNED_BY_INTERPRETER) {
        return 0;
    }
    return frame->frame_obj == NULL ? 0 : frame->frame_obj->f_lineno_generation;
}

#define _PyEval_CallIntrinsic1(T, O, V) (_PyEval_CallIntrinsic1)(T, O, PyValue_Borrow(V))

/* The index of a list folds from the end, as the old FROM_END guard did */
static inline Py_ssize_t
_PyRop_ListIndex(PyObject *list, PyValueBorrow k)
{
    return _PyRop_FoldFromEnd(PyValue_InlineInt64(k), PyList_GET_SIZE(list));
}

static inline PyValueBorrow
_PyRop_TupleItem(PyValueBorrow v, PyValueBorrow k)
{
    return PyTuple_GET_VALUE(PyValue_AsKnownObjectBorrow(v), PyValue_InlineInt64(k));
}

/* ---- Python/register_ops/iteration.rop ---- */

#ifdef Py_GIL_DISABLED
/* obj.StepsHere: a list another thread owns, and that is not shared, is
 * not stepped here (_ITER_CHECK_LIST) */
static inline Py_ALWAYS_INLINE bool
_PyRop_ListStepsHere(PyListObject *list)
{
    PyObject *list_o = (PyObject *)list;
    return _Py_IsOwnedByCurrentThread(list_o) || _PyObject_GC_IS_SHARED(list_o);
}

/* obj.ListItemTryDup: a count of the item at index, below the size just
 * read, of a list that another thread may change, or false if its items
 * are gone or the item was replaced meanwhile. */
static inline Py_ALWAYS_INLINE bool
_PyRop_ListItemTryDup(PyListObject *list, size_t index, PyValue *out)
{
    PyValue *items = _Py_atomic_load_ptr(&list->ob_item);
    if (items == NULL) {
        return false;
    }
    PyValueBorrow item = _PyValueSlot_LoadAtomic(&items[index]);
    return !PyValue_IsNull(item) &&
           _Py_TryIncrefCompareValue(&items[index], item, out);
}
#endif

/* ---- Python/register_ops/suspend.rop ---- */

/* Suspend generator frame, to go on at resume, in state (FRAME_SUSPENDED or
 * FRAME_SUSPENDED_YIELD_FROM): it gives the thread back its exception state
 * and its recursion unit and leaves the thread's chain.  Returns its
 * consumer, the thread's frame now.  Nothing here runs Python. */
static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyRop_SuspendFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    _PyInstr *resume, int state)
{
    assert(frame->owner == FRAME_OWNED_BY_GENERATOR);
    PyGenObject *gen = _PyGen_GetGeneratorFromFrame(frame);
    gen->gi_async_step = NULL;
    frame->instr_ptr = resume;
    tstate->exc_info = gen->gi_exc_state.previous_item;
    gen->gi_exc_state.previous_item = NULL;
    _PyInterpreterFrame *consumer = frame->previous;
    _PyThreadState_UpdateLastProfiledFrame(tstate, frame, consumer);
    tstate->current_frame = consumer;
    frame->previous = NULL;
    FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, state);
    return consumer;
}

static inline Py_ALWAYS_INLINE int
_PyFrame_HasLltrace(const _PyInterpreterFrame *frame)
{
#ifdef Py_DEBUG
    return _PyFrame_HasLLTrace(frame);
#else
    (void)frame;
    return 0;
#endif
}

/* A delegation chain's suspension (pyjit G4, golden87's gen_yield): a
 * generator has suspended to frame, its consumer.  Returns the last consumer. */
static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyRop_SuspendChain(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    if (!_PyRop_ChainThreadPlain()) {
        return frame;
    }
    for (;;) {
        if (frame->owner != FRAME_OWNED_BY_GENERATOR ||
            _PyGen_GetGeneratorFromFrame(frame)->gi_async_step != NULL ||
            _PyCode_IsObserved(_PyFrame_GetCode(frame)) ||
            _PyFrame_HasLltrace(frame)) {
            return frame;
        }
        _PyInstr *yield = frame->return_pc;
        _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*yield);
        if (!_PyRop_ChainResumes(IR_HANDLER(word))) {
            return frame;
        }
        assert(!(word & IR_F_LOCAL_A) && IR_A(word) == frame->return_slot &&
               IR_B(word) == frame->return_slot);
        assert(PyValue_IsNull(frame->slots[frame->return_slot]));
        frame = _PyRop_SuspendFrame(tstate, frame, yield + 1, FRAME_SUSPENDED_YIELD_FROM);
    }
}

/* ---- Python/register_ops/text.rop ---- */

PyValue _PyRop_JoinText(PyValue *vals, Py_ssize_t n);

/* ---- Python/register_ops/values.rop ---- */

void _PyRop_RotateHomes(_PyInterpreterFrame *frame, const _PyRopSpan *homes);

/* ---- no row (shared helpers) ---- */

static inline void
rop_close_items(PyValue *vals, Py_ssize_t n)
{
    for (Py_ssize_t i = 0; i < n; i++) {
        PyValue_XCLOSE(vals[i]);
    }
}

void _PyRop_MoveInOrder(const _PyRopSpan *d, const _PyRopSpan *s);
void _PyRop_CloseSpan(const _PyRopSpan *s);
void _PyRop_CopyHomes(const _PyRopSpan *d, const _PyRopSpan *s);

#endif /* !Py_CEVAL_LEAVES_H */
