/* The leaf bodies, inline and declared, by family area in .rop file order.
 * Included only by ceval_shared.h. */

#ifndef Py_CEVAL_LEAVES_H
#define Py_CEVAL_LEAVES_H

#ifndef Py_CEVAL_SHARED_H
#  error "include ceval_shared.h, not this header"
#endif

/* ---- Python/register_ops/lib/arith.rop ---- */

static inline Py_ssize_t
_PyRop_FoldFromEnd(Py_ssize_t index, Py_ssize_t size)
{
    return index < 0 ? index + size : index;
}

/* ---- Python/register_ops/lib/call.rop ---- */

/* The pending events of a poll, with the loop switch first: the poll's word
 * runs again at the switch word, real, and the other events wait for it */
static Py_NO_INLINE _Py_COLD_FUNCTION int
_PyRop_HandlePoll(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *real)
{
    if (_Py_eval_breaker_bit_is_set(tstate, _PY_EVAL_LOOP_SWITCH_BIT)) {
        _Py_unset_eval_breaker_bit(tstate, _PY_EVAL_LOOP_SWITCH_BIT);
#if _Py_TRACE_RECORDING
        /* Test only: a recording request (_PyTrace_RequestRecording(),
         * pycore_trace.h), until the trace manager's counter starts
         * recordings.  A backward jump starts recording at its target; any
         * other poll leaves the request and the bit for the next one. */
        if (((_PyThreadStateImpl *)tstate)->trace_request) {
            _PyInstr *header;
            if (_PyTrace_ServeRequest(tstate, frame, real, &header)) {
                return _PyEval_SwitchAt(tstate, frame, header);
            }
            return _Py_HandlePending(tstate);
        }
#endif
        if (!_PyEval_SwitchSkips(frame)) {
            return _PyEval_SwitchAt(tstate, frame, real);
        }
    }
    return _Py_HandlePending(tstate);
}

void _PyRop_RestoreException(PyThreadState *tstate,
                                    _PyInterpreterFrame *frame, _PyInstr *at,
                                    PyValue *home);

Py_NO_INLINE int
_PyRop_BranchEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, bool taken);

/* The poll of a word that is interruptible (the backedge Jump arms, Resume):
 * signals, the GC and other pending events, and a loop switch, after which
 * the word runs again */
static inline int
_PyRop_Poll(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site)
{
    _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY();
    QSBR_QUIESCENT_STATE(tstate);
    if (_Py_EvalBreakerHasEvents(tstate)) {
        return _PyRop_HandlePoll(tstate, frame, site);
    }
    return 0;
}

PyAPI_FUNC(int) _PyRop_ListAppend(PyValue *list, PyValue item);

void
_PyRop_RestoreException(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        _PyInstr *at, PyValue *home);

/* ---- Python/register_ops/lib/val.rop ---- */

static inline PyValue
_PyRop_None(void)
{
    return PyValue_None;
}

static inline bool
_PyRop_IntOutsideInline(int64_t v)
{
    return !_PyValue_IntFitsInline(v);
}

static inline Py_ssize_t
_PyRop_IntIndex(PyValueBorrow k)
{
    return PyValue_InlineInt64(k);
}

/* ---- Python/register_ops/attrs.rop ---- */

/* The rows of AttrWrite, SuperAttr, SuperMethod and SpecialLookup
 * (Python/register_ops/attrs.rop).  Every source is borrowed. */

Py_NO_INLINE int
_PyRop_SetAttr(PyValueBorrow owner, PyObject *name, PyValueBorrow value);

Py_NO_INLINE int
_PyRop_DelAttr(PyValueBorrow owner, PyObject *name);

Py_NO_INLINE PyValue
_PyRop_SuperCall(PyValueBorrow sup, PyValueBorrow cls, PyValueBorrow self,
                 bool explicit);

void _PyEval_rop_take_items(const _PyRopSpan *span, PyValue *vals);

/* The argument that the CALL event reports besides `super`: the class, or
 * MISSING when the class was implied */
static inline PyValueBorrow
_PyRop_SuperEventArg(PyValueBorrow cls, bool explicit)
{
    return explicit ? cls
                    : PyValue_FromObjectBorrow(&_PyInstrumentation_MISSING);
}

/* The attribute of super(...): the span holds super, the class and the
 * receiver, which the row owns and closes on both outcomes.  With observed
 * set, the CALL event runs before the call and C_RETURN or C_RAISE after it,
 * as INSTRUMENTED_LOAD_SUPER_ATTR did; a callback that raises in C_RETURN
 * closes the super object. */
static inline PyValue
rop_super_lookup(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *site, const _PyRopSpan *parts, bool explicit,
                 PyObject *name, bool observed)
{
    PyValue vals[3];
    _PyEval_rop_take_items(parts, vals);
    PyValueBorrow sup = PyValue_Borrow(vals[0]);
    PyValueBorrow cls = PyValue_Borrow(vals[1]);
    PyValueBorrow self = PyValue_Borrow(vals[2]);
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
    {
        PyObject *exc = PyValue_IsNull(attr) ? PyErr_GetRaisedException()
                                             : NULL;
        for (int i = 0; i < 3; i++) {
            PyValue_XCLOSE(vals[i]);
        }
        if (exc != NULL) {
            PyErr_SetRaisedException(exc);
        }
    }
    return attr;
}

Py_NO_INLINE PyValue
_PyRop_SuperLookup(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                   const _PyRopSpan *parts, PyObject *name);

Py_NO_INLINE PyValue
_PyRop_SuperLookupObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           const _PyRopSpan *parts, PyObject *name);

Py_NO_INLINE PyValue
_PyRop_SuperLookupExplicit(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           const _PyRopSpan *parts, PyObject *name);

Py_NO_INLINE PyValue
_PyRop_SuperLookupExplicitObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                                   const _PyRopSpan *parts, PyObject *name);

/* The part i of a super span, borrowed from its home */
static inline PyValueBorrow
rop_super_part(const _PyRopSpan *parts, int i)
{
    int slot = _PyRopSpan_Slot(parts, i);
    return PyValue_Borrow(parts->frame->base[slot]);
}

/* `super` is the builtin and the class is a type: the lookup needs no super
 * object */
static inline bool
_PyRop_SuperBuiltinReady(const _PyRopSpan *parts)
{
    PyValueBorrow sup = rop_super_part(parts, 0);
    PyValueBorrow cls = rop_super_part(parts, 1);
    return _PyRop_IsObject(sup) && _PyRop_IsObject(cls)
        && PyValue_AsKnownObjectBorrow(sup) == (PyObject *)&PySuper_Type
        && PyType_Check(PyValue_AsKnownObjectBorrow(cls));
}

/* The case of the adaptation row: 0 when the site can use the builtin
 * lookup, 1 when it cannot */
static inline int
_PyRop_ClassifySuper(const _PyRopSpan *parts, _PyInstr *site,
                     const _PyFbUnary *fb)
{
    (void)site;
    (void)fb;
    return _PyRop_SuperBuiltinReady(parts) ? 0 : 1;
}

Py_NO_INLINE PyValue
_PyRop_SuperLookupBuiltin(const _PyRopSpan *parts, PyObject *name);

Py_NO_INLINE PyValue
_PyRop_SuperLookupBuiltinMethod(const _PyRopSpan *parts, PyObject *name,
                                PyValue *self);

Py_NO_INLINE PyValue
_PyRop_LookupSpecial(PyValueBorrow obj, int which, PyValue *self);

/* The old STORE_ATTR_WITH_HINT: lock the managed dictionary, check the
   hinted entry again, store.  true with the previous owner, never NULL. */
static inline bool
_PyRop_StoreHintedLocked(PyValueBorrow owner, PyObject *name,
                          _PyAttrRecipe r, PyValueBorrow x, PyValue *old)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(owner);
    PyDictObject *dict = _PyObject_GetManagedDict(o);
    if (dict == NULL || !LOCK_OBJECT(dict)) {
        return false;
    }
    if (!_PyAttr_InstanceVersion(o, r) || !_PyAttr_HintStoreReady(o, name, r)) {
        UNLOCK_OBJECT(dict);
        return false;
    }
    *old = _PyAttr_StoreHinted(owner, r, x);
    UNLOCK_OBJECT(dict);
    return true;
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

PyValue _PyRop_SuperMethod(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
    const _PyRopSpan *parts, PyObject *attr_name, PyValue *self);

PyValue _PyRop_SuperMethodObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
    const _PyRopSpan *parts, PyObject *attr_name, PyValue *self);

PyValue _PyRop_SuperMethodExplicit(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
    const _PyRopSpan *parts, PyObject *attr_name, PyValue *self);

PyValue _PyRop_SuperMethodExplicitObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
    const _PyRopSpan *parts, PyObject *attr_name, PyValue *self);

/* ---- Python/register_ops/calls.rop ---- */

/* The Interrupt operand of a call word: whether the call polls when it
 * returns (INTERRUPTIBLE is 0) */
static inline bool
_PyRop_Polls(uint32_t interrupt)
{
    return interrupt == 0;
}

/* The poll after a call: as _PyRop_Poll(), where a loop switch goes on at
 * the next word, next */
static inline int
_PyRop_EndPoll(PyThreadState *tstate, _PyInterpreterFrame *frame,
               _PyInstr *next)
{
    _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY();
    QSBR_QUIESCENT_STATE(tstate);
    if (Py_UNLIKELY(_Py_EvalBreakerHasEvents(tstate))) {
        return _PyRop_HandlePoll(tstate, frame, next);
    }
    return 0;
}

Py_NO_INLINE void
_PyRop_InitResultError(PyValueBorrow value);

/* The rows of Return.Observed */

Py_NO_INLINE PyValue
_PyRop_ReturnEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, PyValue value);

static inline bool
_PyRop_GeneratorFrame(_PyInterpreterFrame *frame)
{
    return frame->owner == FRAME_OWNED_BY_GENERATOR;
}

static inline _PyInterpreterFrame *
_PyRop_PreviousFrame(_PyInterpreterFrame *frame)
{
    return frame->previous;
}

static inline _PyInterpreterFrame *
_PyRop_Depart(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    assert(frame->owner != FRAME_OWNED_BY_INTERPRETER);
    assert(tstate->current_frame == frame);
    DTRACE_FUNCTION_RETURN();
    _Py_LeaveRecursiveCallPy(tstate);
    // GH-99729: the frame is unlinked before it is cleared
    tstate->current_frame = frame->previous;
    return frame;
}

static inline void
_PyRop_LeaveActivation(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    assert(frame->owner == FRAME_OWNED_BY_INTERPRETER);
    assert(_PyFrame_IsIncomplete(frame));
    assert(!_PyErr_Occurred(tstate));
    tstate->current_frame = frame->previous;
}

static inline bool
_PyRop_RecursionClear(PyThreadState *tstate)
{
    return !_Py_ReachedRecursionLimit(tstate);
}

static inline bool
_PyRop_CalleeIsType(PyValueBorrow fn)
{
    return _PyValue_NamesObject(fn, (PyObject *)&PyType_Type);
}

static inline bool
_PyRop_CalleeIsStr(PyValueBorrow fn)
{
    return _PyValue_NamesObject(fn, (PyObject *)&PyUnicode_Type);
}

static inline bool
_PyRop_CalleeIsTuple(PyValueBorrow fn)
{
    return _PyValue_NamesObject(fn, (PyObject *)&PyTuple_Type);
}

static inline bool
_PyRop_CalleeIsLen(PyThreadState *tstate, PyValueBorrow fn)
{
    return _PyValue_NamesObject(fn, tstate->interp->callable_cache.len);
}

static inline bool
_PyRop_CalleeIsIsinstance(PyThreadState *tstate, PyValueBorrow fn)
{
    return _PyValue_NamesObject(fn, tstate->interp->callable_cache.isinstance);
}

static inline bool
_PyRop_CalleeIsListAppend(PyThreadState *tstate, PyValueBorrow fn)
{
    return _PyValue_NamesObject(fn, tstate->interp->callable_cache.list_append);
}

static inline bool
_PyRop_BuiltinClass(PyValueBorrow fn)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    return PyType_Check(callable) &&
        ((PyTypeObject *)callable)->tp_vectorcall != NULL;
}

static inline bool
_PyRop_BuiltinOCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                        const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    return PyCFunction_CheckExact(callable) &&
        (PyCFunction_GET_FLAGS(callable) & _Py_METH_CALL_FLAGS) == METH_O &&
        rop_call_argcount(frame, head) == 1;
}

static inline bool
_PyRop_BuiltinFastCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                           const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    if (!PyCFunction_CheckExact(callable)) {
        return false;
    }
    int flags = PyCFunction_GET_FLAGS(callable) & _Py_METH_CALL_FLAGS;
    // A METH_VALUE function (alone or with METH_NOARGS or METH_O) reaches the
    // same value vectorcall as METH_FASTCALL; with METH_KEYWORDS it takes
    // Call.BuiltinFastKeywords
    if (flags != METH_FASTCALL && (flags & ~(METH_NOARGS | METH_O)) != METH_VALUE) {
        return false;
    }
    int n = (int)IR_C(head[0]) - rop_call_first(frame, head);
    return !((flags & (METH_O | METH_NOARGS)) && n != ((flags & METH_O) ? 1 : 0));
}

static inline bool
_PyRop_BuiltinFastKeywordsCallable(PyValueBorrow fn)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    if (!PyCFunction_CheckExact(callable)) {
        return false;
    }
    int flags = PyCFunction_GET_FLAGS(callable) & _Py_METH_CALL_FLAGS;
    return flags == (METH_FASTCALL | METH_KEYWORDS) ||
           flags == (METH_VALUE | METH_KEYWORDS);
}

/* The descriptor's receiver is an exact instance of its type */
static inline bool
rop_descriptor_receiver(_PyInterpreterFrame *frame, const _PyIRWord *head,
                        PyMethodDescrObject *method)
{
    return PyValue_TYPE(rop_call_arg(frame, head, 0)) == method->d_common.d_type;
}

static inline bool
_PyRop_DescriptorOCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                           const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(fn);
    return Py_IS_TYPE(method, &PyMethodDescr_Type) &&
        (method->d_method->ml_flags & _Py_METH_CALL_FLAGS) == METH_O &&
        rop_call_argcount(frame, head) == 2 &&
        rop_descriptor_receiver(frame, head, method);
}

static inline bool
_PyRop_DescriptorNoargsCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                                const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(fn);
    return Py_IS_TYPE(method, &PyMethodDescr_Type) &&
        (method->d_method->ml_flags & _Py_METH_CALL_FLAGS) == METH_NOARGS &&
        rop_call_argcount(frame, head) == 1 &&
        rop_descriptor_receiver(frame, head, method);
}

static inline bool
_PyRop_DescriptorFastCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                              const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(fn);
    if (!Py_IS_TYPE(method, &PyMethodDescr_Type)) {
        return false;
    }
    int flags = method->d_method->ml_flags & _Py_METH_CALL_FLAGS;
    if (flags != METH_FASTCALL && (flags & ~(METH_NOARGS | METH_O)) != METH_VALUE) {
        return false;
    }
    int n = (int)IR_C(head[0]) - rop_call_first(frame, head);
    // The call has a receiver, and the value form's fixed arity fits
    if (n == 0 ||
        ((flags & (METH_O | METH_NOARGS)) && n != ((flags & METH_O) ? 2 : 1))) {
        return false;
    }
    return rop_descriptor_receiver(frame, head, method);
}

static inline bool
_PyRop_DescriptorFastKeywordsCallable(_PyInterpreterFrame *frame,
                                      PyValueBorrow fn, const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(fn);
    if (!Py_IS_TYPE(method, &PyMethodDescr_Type)) {
        return false;
    }
    int flags = method->d_method->ml_flags & _Py_METH_CALL_FLAGS;
    if (flags != (METH_FASTCALL | METH_KEYWORDS) &&
        flags != (METH_VALUE | METH_KEYWORDS)) {
        return false;
    }
    return (int)IR_C(head[0]) - rop_call_first(frame, head) != 0 &&
        rop_descriptor_receiver(frame, head, method);
}

/* list.append(x): the receiver is operand 0, an exact list */
static inline bool
_PyRop_ListReceiver(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    PyValue self = _PyFrame_Slots(frame)[_PyIR_CallOperand(head, 0)];
    if (!_PyRop_IsObject(self) ||
        !PyList_CheckExact(PyValue_AsKnownObjectBorrow(self))) {
        return false;
    }
    return true;
}

static inline PyValue
_PyRop_CallType1(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    PyValue arg = rop_call_arg(frame, head, 0);
    // A type is never an exact int or float, so it has no inline form
    return PyValue_DUP(_PyValue_PointerBorrow((PyObject *)PyValue_TYPE(arg)));
}

static inline PyValue
_PyRop_CallStr1(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    PyObject *result = _PyValue_Str(rop_call_arg(frame, head, 0));
    return result == NULL ? PyValue_NULL : PyValue_FromObjectSteal(result);
}

static inline PyValue
_PyRop_CallTuple1(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    PyObject *result = _PyValue_SequenceTuple(rop_call_arg(frame, head, 0));
    return result == NULL ? PyValue_NULL : PyValue_FromObjectSteal(result);
}

static inline PyValue
_PyRop_CallLen(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    Py_ssize_t length = _PyValue_Size(rop_call_arg(frame, head, 0));
    if (length < 0) {
        return PyValue_NULL;
    }
    // The length is inline when it fits in int51
    return PyValue_FromInt64(length);
}

static inline PyValue
_PyRop_CallIsinstance(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    PyValue instance = rop_call_arg(frame, head, 0);
    PyValue cls = rop_call_arg(frame, head, 1);
    // An instance of cls itself is the common answer
    int retval = 1;
    if (!_PyValue_NamesObject(cls, (PyObject *)PyValue_TYPE(instance))) {
        retval = _PyValue_IsInstance(instance, cls);
    }
    if (retval < 0) {
        return PyValue_NULL;
    }
    return retval ? PyValue_True : PyValue_False;
}

static inline PyValue
_PyRop_CallListAppend(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    PyObject *self_o = PyValue_AsKnownObjectBorrow(
        _PyFrame_Slots(frame)[_PyIR_CallOperand(head, 0)]);
    // The list takes a count of its own; the operand stays the frame's until
    // the call publishes its result
    PyValue item = PyValue_DUP(_PyFrame_Slots(frame)[_PyIR_CallOperand(head, 1)]);
    int err;
    // The list's lock is free in the GIL build
    Py_BEGIN_CRITICAL_SECTION(self_o);
    err = _PyList_AppendTakeValue((PyListObject *)self_o, item);
    Py_END_CRITICAL_SECTION();
    return err ? PyValue_NULL : PyValue_None;
}

static inline PyValue
_PyRop_CallBuiltinValues(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValue *fn, const _PyIRWord *head)
{
    return call_builtin_values(tstate, frame, head, head[0], *fn,
                               rop_call_first(frame, head));
}

static inline PyValue
_PyRop_CallClassValues(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValue *fn, const _PyIRWord *head)
{
    return call_class_values(tstate, frame, head, head[0], *fn,
                             rop_call_first(frame, head));
}

static inline PyValue
_PyRop_CallDescriptorValues(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            PyValue *fn, const _PyIRWord *head)
{
    return call_descriptor_values(tstate, frame, head, head[0], *fn,
                                  rop_call_first(frame, head));
}

static inline PyValue
_PyRop_CallDescriptorO(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValue *fn, const _PyIRWord *head)
{
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(*fn);
    // ml_meth takes objects: the helper boxes numbers.  The receiver and the
    // argument are operands 0 and 1.
    return _PyEval_CallMethodDescriptorO(
        tstate, method->d_method->ml_meth, rop_call_arg(frame, head, 0),
        rop_call_arg(frame, head, 1));
}

static inline PyValue
_PyRop_CallDescriptorNoargs(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            PyValue *fn, const _PyIRWord *head)
{
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(*fn);
    return _PyEval_CallMethodDescriptorNoArgs(
        tstate, method->d_method->ml_meth, rop_call_arg(frame, head, 0));
}

/* ---- Python/register_ops/cells.rop ---- */

void
_PyRop_UnboundCell(_PyInterpreterFrame *frame, PyValue *home);

PyAPI_FUNC(PyValue) _PyRop_MakeCell(_PyInterpreterFrame *frame, PyValue *home);

_PyStatusValue
_PyRop_LoadFromDictCell(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        PyValueBorrow mapping, PyValue *home);

/* obj.CellGet, obj.CellSwap, obj.CellEmpty: the cell protocol of
 * pycore_cell.h, which matches upstream's free-threaded one */
static inline Py_ALWAYS_INLINE bool
_PyRop_CellGet(PyValueBorrow c, PyValue *out)
{
    *out = _PyCell_GetValue((PyCellObject *)PyValue_AsKnownObjectBorrow(c));
    return !PyValue_IsNull(*out);
}

static inline Py_ALWAYS_INLINE PyValue
_PyRop_CellSwap(PyValueBorrow c, PyValue v)
{
    return _PyCell_SwapValue((PyCellObject *)PyValue_AsKnownObjectBorrow(c), v);
}

static inline Py_ALWAYS_INLINE PyValue
_PyRop_CellEmpty(PyValueBorrow c)
{
    return _PyCell_SwapValue((PyCellObject *)PyValue_AsKnownObjectBorrow(c),
                             PyValue_NULL);
}

/* ---- Python/register_ops/cleanup.rop ---- */

/* The rows of CleanupThrow, EndAsyncFor and WithExit
 * (Python/register_ops/cleanup.rop) */
PyAPI_FUNC(bool) _PyRop_IsStopIteration(PyValueBorrow exc);

PyAPI_FUNC(PyValue) _PyRop_StopIterationValue(PyValueBorrow exc);

PyAPI_FUNC(bool) _PyRop_IsStopAsyncIteration(PyValueBorrow exc);

int _PyRop_EndAsyncForEvent(PyThreadState *tstate,
                                   _PyInterpreterFrame *frame, _PyInstr *site);

PyAPI_FUNC(PyValue) _PyRop_WithExitCall(PyValueBorrow fn, PyValueBorrow self,
                                   PyValueBorrow exc);

PyAPI_FUNC(PyValue) _PyRop_WithExitBound(PyValueBorrow fn, PyValueBorrow exc);

PyAPI_FUNC(bool) _PyRop_IsStopIteration(PyValueBorrow exc);

PyAPI_FUNC(PyValue) _PyRop_StopIterationValue(PyValueBorrow exc);

PyAPI_FUNC(bool) _PyRop_IsStopAsyncIteration(PyValueBorrow exc);

Py_NO_INLINE int
_PyRop_EndAsyncForEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        _PyInstr *site);

PyAPI_FUNC(PyValue) _PyRop_WithExitCall(PyValueBorrow fn, PyValueBorrow self, PyValueBorrow exc);

PyAPI_FUNC(PyValue) _PyRop_WithExitBound(PyValueBorrow fn, PyValueBorrow exc);

/* ---- Python/register_ops/displays.rop ---- */

/* The rows of Build, AddElement, AddEntry, UpdateContainer and
 * MergeKeywords (Python/register_ops/displays.rop). */

void
_PyEval_rop_take_items(const _PyRopSpan *span, PyValue *vals);

PyValue
_PyRop_BuildList(const _PyRopSpan *items);

PyValue
_PyRop_BuildSet(const _PyRopSpan *items);

PyValue
_PyRop_BuildMap(const _PyRopSpan *items);

PyAPI_FUNC(int) _PyRop_SetAdd(PyValue *set, PyValue item);

PyAPI_FUNC(int) _PyRop_DictPut(PyValue *dict, PyValue key, PyValue value);

PyAPI_FUNC(int) _PyRop_ListExtend(PyValue *list_home, PyValue *it_home);

PyAPI_FUNC(int) _PyRop_SetUnion(PyValue *set_home, PyValue *it_home);

PyAPI_FUNC(int) _PyRop_DictOverlay(PyValue *dict_home, PyValue *update_home);

PyAPI_FUNC(int) _PyRop_MergeKeywords(PyValue *fn_home, PyValue *dict_home, PyValue *update_home);

PyObject *
_PyRop_StageIterable(PyValue *source_home, int before, int after,
                     Py_ssize_t count);

PyObject *
_PyRop_StageList(PyValue *source_home, Py_ssize_t n);

/* ---- Python/register_ops/exceptions.rop ---- */

/* The rows of Raise, Reraise, ExceptEnter, ExceptLeave, ExceptMatch and
 * ExceptGroupMatch (Python/register_ops/exceptions.rop) */
int _PyRop_RaiseArgs(PyThreadState *tstate, const _PyRopSpan *args);

void _PyRop_ReraisePending(PyThreadState *tstate,
                                  _PyInterpreterFrame *frame, _PyInstr *at);

PyAPI_FUNC(void) _PyRop_SetOrigin(_PyInterpreterFrame *frame, PyValue *home);

void _PyRop_RetireFailedOperand(_PyInterpreterFrame *frame,
                                       PyValue *home);

PyAPI_FUNC(PyValue) _PyRop_SwapHandled(PyThreadState *tstate, PyValue *home);

PyAPI_FUNC(void) _PyRop_RestoreHandled(PyThreadState *tstate, PyValue x);

PyAPI_FUNC(int) _PyRop_CheckExceptType(PyThreadState *tstate, PyValue *home);

PyAPI_FUNC(bool) _PyRop_ExceptionMatches(PyValueBorrow exc, PyValueBorrow pattern);

PyAPI_FUNC(int) _PyRop_CheckExceptStarType(PyThreadState *tstate, PyValue *home);

PyAPI_FUNC(PyValue) _PyRop_GroupMatch(PyThreadState *tstate,
                                 _PyInterpreterFrame *frame, PyValue *exc,
                                 PyValue *pattern, PyValue *rest);

/* Raise, Reraise, ExceptEnter, ExceptLeave, ExceptMatch and ExceptGroupMatch:
 * the rows (exceptions.rop) */

int
_PyRop_RaiseArgs(PyThreadState *tstate, const _PyRopSpan *args);

void
_PyRop_ReraisePending(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      _PyInstr *at);

PyAPI_FUNC(void) _PyRop_SetOrigin(_PyInterpreterFrame *frame, PyValue *home);

void
_PyRop_RetireFailedOperand(_PyInterpreterFrame *frame, PyValue *home);

PyAPI_FUNC(PyValue) _PyRop_SwapHandled(PyThreadState *tstate, PyValue *home);

PyAPI_FUNC(void) _PyRop_RestoreHandled(PyThreadState *tstate, PyValue x);

PyAPI_FUNC(int) _PyRop_CheckExceptType(PyThreadState *tstate, PyValue *home);

PyAPI_FUNC(bool) _PyRop_ExceptionMatches(PyValueBorrow exc, PyValueBorrow pattern);

PyAPI_FUNC(int) _PyRop_CheckExceptStarType(PyThreadState *tstate, PyValue *home);

PyAPI_FUNC(PyValue) _PyRop_GroupMatch(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValue *exc, PyValue *pattern, PyValue *rest);

/* ---- Python/register_ops/functions.rop ---- */

/* The rows of Function and Intrinsic (Python/register_ops/functions.rop) */
PyValue _PyRop_FunctionMake(_PyInterpreterFrame *frame, PyValue code,
                                   const _PyRopSpan *fields, uint32_t present);

PyAPI_FUNC(PyValue) _PyRop_IntrinsicUnary(PyThreadState *tstate, uint32_t id,
                                     PyValue x);

PyAPI_FUNC(PyValue) _PyRop_IntrinsicImportStar(PyThreadState *tstate, PyValue x);

PyAPI_FUNC(PyValue) _PyRop_IntrinsicStopIteration(PyThreadState *tstate, PyValue x);

PyAPI_FUNC(PyValue) _PyRop_IntrinsicBinary(PyThreadState *tstate, uint32_t id,
                                      PyValue x, PyValue y);

PyAPI_FUNC(PyValue) _PyRop_IntrinsicAttr(PyThreadState *tstate, uint32_t id,
                                    PyValue x, PyValue y);

/* Function.Make and Intrinsic.*: the rows (functions.rop) */

PyValue
_PyRop_FunctionMake(_PyInterpreterFrame *frame, PyValue code,
                    const _PyRopSpan *fields, uint32_t present);

PyAPI_FUNC(PyValue) _PyRop_IntrinsicUnary(PyThreadState *tstate, uint32_t id, PyValue x);

PyAPI_FUNC(PyValue) _PyRop_IntrinsicImportStar(PyThreadState *tstate, PyValue x);

PyAPI_FUNC(PyValue) _PyRop_IntrinsicStopIteration(PyThreadState *tstate, PyValue x);

PyAPI_FUNC(PyValue) _PyRop_IntrinsicBinary(PyThreadState *tstate, uint32_t id, PyValue x, PyValue y);

PyAPI_FUNC(PyValue) _PyRop_IntrinsicAttr(PyThreadState *tstate, uint32_t id, PyValue x, PyValue y);

/* ---- Python/register_ops/getattr.rop ---- */

/* The rows of the frame-pushing attribute arms (Python/register_ops/getattr.rop):
 * the function is the recipe's class value, its version the recipe's aux word */
extern PyObject *_PyAttr_FrameTarget(PyObject *owner, PyObject *name,
                                     bool *getattribute);

extern bool _PyAttr_FrameTargetPossible(PyObject *owner, PyObject *name);

static inline bool
_PyAttr_FrameReady(PyThreadState *tstate, _PyAttrRecipe r)
{
    PyFunctionObject *func = (PyFunctionObject *)PyValue_AsKnownObjectBorrow(
        _PyValueGuarded_LoadObject(r.class_value));
    return func->func_version == r.aux &&
        _PyThreadState_HasStackSpace(
            tstate, ((PyCodeObject *)func->func_code)->co_framesize);
}

/* Push the frame of func for the load at site: the owner moves from its
 * home (a local is counted) into the first slot, and the name, when the
 * function takes one, into the second */
static inline _PyInterpreterFrame *
_PyAttr_PushFunction(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     const _PyIRWord *site, PyValue *home, PyObject *func,
                     PyObject *name)
{
    PyValue owner = *home;
    if (site[0] & IR_F_LOCAL_B) {
        owner = PyValue_DUP(owner);
    }
    else {
        *home = PyValue_NULL;
    }
    _PyInterpreterFrame *pushed = _PyFrame_PushUnchecked(
        tstate, PyValue_DUP(PyValue_FromObjectBorrow(func)), frame);
    pushed->base[0] = owner;
    if (name != NULL) {
        pushed->base[1] = PyValue_DUP(PyValue_FromObjectBorrow(name));
    }
    return pushed;
}

static inline _PyInterpreterFrame *
_PyAttr_PushProperty(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     const _PyIRWord *site, PyValue *owner, _PyAttrRecipe r)
{
    return _PyAttr_PushFunction(
        tstate, frame, site, owner,
        PyValue_AsKnownObjectBorrow(_PyValueGuarded_LoadObject(r.class_value)),
        NULL);
}

static inline _PyInterpreterFrame *
_PyAttr_PushGetattribute(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         const _PyIRWord *site, PyValue *owner, PyObject *name,
                         _PyAttrRecipe r)
{
    return _PyAttr_PushFunction(
        tstate, frame, site, owner,
        PyValue_AsKnownObjectBorrow(_PyValueGuarded_LoadObject(r.class_value)),
        name);
}

/* What the generic load runs in a frame of its own */
static inline bool
_PyAttr_FrameClaimable(PyThreadState *tstate, PyValueBorrow owner, PyObject *name)
{
    if (!_PyRop_IsObject(owner) || IS_PEP523_HOOKED(tstate) ||
        !_PyRop_RecursionBudget(tstate))
    {
        return false;
    }
    PyObject *owner_o = PyValue_AsKnownObjectBorrow(owner);
    bool getattribute;
    if (!_PyAttr_FrameTargetPossible(owner_o, name)) {
        // The full analysis is for the sites that can have a target
        assert(_PyAttr_FrameTarget(owner_o, name, &getattribute) == NULL);
        return false;
    }
    PyObject *func = _PyAttr_FrameTarget(owner_o, name, &getattribute);
    return func != NULL && _PyThreadState_HasStackSpace(
        tstate, ((PyCodeObject *)((PyFunctionObject *)func)->func_code)->co_framesize);
}

static inline _PyInterpreterFrame *
_PyAttr_PushFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  const _PyIRWord *site, PyValue *owner, PyObject *name)
{
    bool getattribute;
    PyObject *func = _PyAttr_FrameTarget(PyValue_AsKnownObjectBorrow(*owner), name,
                                         &getattribute);
    assert(func != NULL);
    return _PyAttr_PushFunction(tstate, frame, site, owner, func,
                                getattribute ? name : NULL);
}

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

/* The rows of the item families (Python/register_ops/items.rop) */
static inline PyValue
_PyRop_Subscript(PyValueBorrow container, PyValueBorrow key)
{
    return _PyEval_value_subscript(container, key);
}

static inline int
_PyRop_SetItem(PyValueBorrow container, PyValueBorrow key, PyValueBorrow value)
{
    return _PyValue_SetItem(container, key, value);
}

static inline int
_PyRop_DelItem(PyValueBorrow container, PyValueBorrow key)
{
    return _PyValue_DelItem(container, key);
}

static inline PyValue
_PyRop_BinarySlice(PyValueBorrow container, PyValueBorrow start, PyValueBorrow stop)
{
    return (_PyEval_BinarySlice)(container, start, stop);
}

static inline int
_PyRop_StoreSlice(PyValueBorrow container, PyValueBorrow start, PyValueBorrow stop,
                  PyValueBorrow value)
{
    return (_PyEval_StoreSlice)(value, container, start, stop);
}

static inline bool
_PyRop_CompactAsciiStr(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)) {
        return false;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(v);
    return PyUnicode_CheckExact(o) && PyUnicode_IS_COMPACT_ASCII(o);
}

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

static inline bool
_PyRop_StrInBounds(PyValueBorrow v, PyValueBorrow k)
{
    Py_ssize_t index = PyValue_InlineInt64(k);
    return 0 <= index && index < PyUnicode_GET_LENGTH(PyValue_AsKnownObjectBorrow(v));
}

static inline PyValueBorrow
_PyRop_AsciiChar(PyValueBorrow v, PyValueBorrow k)
{
    PyObject *str = PyValue_AsKnownObjectBorrow(v);
    uint8_t c = PyUnicode_1BYTE_DATA(str)[PyValue_InlineInt64(k)];
    assert(c < 128);
    return PyValue_FromObjectBorrow((PyObject *)&_Py_SINGLETON(strings).ascii[c]);
}

static inline PyValueBorrow
_PyRop_UnicodeAsciiChar(PyValueBorrow v, PyValueBorrow k)
{
    PyObject *str = PyValue_AsKnownObjectBorrow(v);
    Py_UCS4 c = PyUnicode_READ_CHAR(str, PyValue_InlineInt64(k));
    if (Py_ARRAY_LENGTH(_Py_SINGLETON(strings).ascii) <= c) {
        return PyValue_Borrow(PyValue_NULL);
    }
    return PyValue_FromObjectBorrow((PyObject *)&_Py_SINGLETON(strings).ascii[c]);
}

static inline bool
_PyRop_DictSubscriptSlot(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)) {
        return false;
    }
    PyTypeObject *tp = Py_TYPE(PyValue_AsKnownObjectBorrow(v));
    return tp->tp_as_mapping != NULL
        && tp->tp_as_mapping->mp_subscript == _PyDict_Subscript;
}

static inline bool
_PyRop_DictAssignSlot(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)) {
        return false;
    }
    PyTypeObject *tp = Py_TYPE(PyValue_AsKnownObjectBorrow(v));
    return tp->tp_as_mapping != NULL
        && tp->tp_as_mapping->mp_ass_subscript == _PyDict_StoreSubscript;
}

static inline bool
_PyRop_DictFirstProbe(PyValueBorrow v, PyValueBorrow k, PyValue *out)
{
    PyValue hit = _PyDict_TryGetFirstProbeValue(v, k);
    if (PyValue_IsNull(hit)) {
        return false;
    }
    *out = hit;
    return true;
}

static inline PyValue
_PyRop_ListSlice(PyValueBorrow v, PyValueBorrow s)
{
    PyObject *res = _PyList_SliceSubscript(PyValue_AsKnownObjectBorrow(v),
                                           PyValue_AsKnownObjectBorrow(s));
    return res == NULL ? PyValue_NULL : PyValue_FromNonNumberSteal(res);
}

static inline int
_PyRop_DictStore(PyValueBorrow v, PyValueBorrow k, PyValueBorrow x)
{
    return _PyDict_SetValue((PyDictObject *)PyValue_AsKnownObjectBorrow(v), k, x);
}

PyValue
_PyRop_SliceFromParts(const _PyRopSpan *parts);

/* The rows of GetItem.Getitem (Python/register_ops/items.rop): the cached
 * __getitem__ of a heap type, with the version it was cached under */
static inline PyFunctionObject *
_PyRop_CachedGetItem(PyValueBorrow owner)
{
    if (!PyValue_IsObject(owner)) {
        return NULL;
    }
    PyTypeObject *tp = Py_TYPE(PyValue_AsKnownObjectBorrow(owner));
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
        return NULL;
    }
    PyHeapTypeObject *ht = (PyHeapTypeObject *)tp;
    PyFunctionObject *getitem = (PyFunctionObject *)
        FT_ATOMIC_LOAD_PTR_ACQUIRE(ht->_spec_cache.getitem);
    if (getitem == NULL ||
        getitem->func_version !=
            FT_ATOMIC_LOAD_UINT32_RELAXED(ht->_spec_cache.getitem_version))
    {
        return NULL;
    }
    return getitem;
}

static inline _PyInterpreterFrame *
_PyRop_PushGetItem(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   const _PyIRWord *site, PyValue *container, PyValue *sub)
{
    PyFunctionObject *getitem = _PyRop_CachedGetItem(PyValue_Borrow(*container));
    assert(getitem != NULL);
    _PyInterpreterFrame *pushed = _PyFrame_PushUnchecked(
        tstate, PyValue_DUP(PyValue_FromObjectBorrow((PyObject *)getitem)), frame);
    _PyIRWord word = site[0];
    PyValue owner = *container;
    if (word & IR_F_LOCAL_B) {
        owner = PyValue_DUP(owner);
    }
    else {
        *container = PyValue_NULL;
    }
    PyValue key = *sub;
    if (word & IR_F_LOCAL_C) {
        key = PyValue_DUP(key);
    }
    else {
        *sub = PyValue_NULL;
    }
    pushed->base[0] = owner;
    pushed->base[1] = key;
    return pushed;
}

/* ---- Python/register_ops/iteration.rop ---- */

/* The rows of IterOpen and ForIter (iteration.rop) */

Py_NO_INLINE _PyStatusValue
_PyRop_OpenIter(_PyInterpreterFrame *frame, PyValueBorrow source, uint32_t mode);

Py_NO_INLINE _PyStatusValue
_PyRop_ForIterStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   PyValueBorrow iter, PyValueBorrow cursor, PyValue *next);

/* The tests and steps of the specialised IterOpen and ForIter arms */
static inline bool
_PyRop_IterByIndex(PyValueBorrow v)
{
    return _PyType_IteratesByIndex(PyValue_TYPE(v));
}

static inline bool
_PyRop_IterSelf(PyValueBorrow v)
{
    return PyValue_TYPE(v)->tp_iter == PyObject_SelfIter;
}

static inline bool
_PyRop_ExactRangeIter(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)
        || Py_TYPE(PyValue_AsKnownObjectBorrow(v)) != &PyRangeIter_Type) {
        return false;
    }
#ifdef Py_GIL_DISABLED
    // Only a range iterator that nothing else references: this thread alone
    // steps it
    return _PyObject_IsUniquelyReferenced(PyValue_AsKnownObjectBorrow(v));
#else
    return true;
#endif
}

static inline bool
_PyRop_ExactListIter(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)
        || !PyList_CheckExact(PyValue_AsKnownObjectBorrow(v))) {
        return false;
    }
#ifdef Py_GIL_DISABLED
    // A list another thread owns, and that is not shared, is not stepped here
    PyObject *list_o = PyValue_AsKnownObjectBorrow(v);
    return _Py_IsOwnedByCurrentThread(list_o) || _PyObject_GC_IS_SHARED(list_o);
#else
    return true;
#endif
}

static inline bool
_PyRop_CursorIsIndex(PyValueBorrow c)
{
    return PyValue_IsTaggedIndex(c);
}

static inline bool
_PyRop_CursorIsVacant(PyValueBorrow c)
{
    return PyValue_IsNull(c);
}

static inline bool
_PyRop_HasIternextValue(PyValueBorrow v)
{
    return _PyRop_IsObject(v)
        && _PyType_VALUE_SLOT(Py_TYPE(PyValue_AsKnownObjectBorrow(v)), iternext) != NULL;
}

Py_NO_INLINE _PyStatusValue
_PyRop_IndexedStep(PyValueBorrow iter, PyValueBorrow cursor, PyValue *next);

Py_NO_INLINE _PyStatusValue
_PyRop_SlotStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow iter);

Py_NO_INLINE int
_PyRop_StopIterationEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          _PyInstr *site, PyValueBorrow receiver,
                          PyValue value);

/* The rows of Send (Python/register_ops/suspend.rop) */

/* Whether a chain walk's next receiver can be entered in place: the test of
 * obj.ClaimableGenerator (Python/register_ops/suspend.rop) less the PEP 523
 * hook, which the chain's entry has tested.  A generator or coroutine of
 * the exact types, a created one given None only, and the relaxed load of
 * its frame state that gen_may_claim makes.  The answer can be stale on the
 * free-threaded build: the claim in _PyRop_EnterGenerator decides. */
static inline bool
_PyRop_ClaimableUnhooked(PyValueBorrow receiver, PyValueBorrow sent)
{
    if (!_PyRop_IsObject(receiver)) {
        return false;
    }
    PyObject *object = PyValue_AsKnownObjectBorrow(receiver);
    if (Py_TYPE(object) != &PyGen_Type && Py_TYPE(object) != &PyCoro_Type) {
        return false;
    }
    PyGenObject *gen = (PyGenObject *)object;
    if (FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state) == FRAME_CREATED &&
        !PyValue_IsNone(sent)) {
        return false;
    }
    return gen_may_claim(gen);
}

/* Link the claimed generator's frame under frame, which returns it: the
 * links of the old IR_ENTER_GENERATOR, without the resume value. */
static inline _PyInterpreterFrame *
_PyRop_LinkFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 PyGenObject *gen)
{
    _PyInterpreterFrame *resumed = &gen->gi_iframe;
    resumed->previous = frame;
    gen->gi_exc_state.previous_item = tstate->exc_info;
    tstate->exc_info = &gen->gi_exc_state;
    return resumed;
}

/* The links and the value sent in.  The recursion debit and the first word
 * are the frame start's. */
static inline _PyInterpreterFrame *
_PyRop_LinkGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyGenObject *gen, PyValue sent)
{
    _PyInterpreterFrame *resumed = _PyRop_LinkFrame(tstate, frame, gen);
    _PyFrame_SetReturnValue(resumed, sent);
    return resumed;
}

/* A delegation chain moves in one transfer (pyjit G4, golden87's
 * gen_resume and gen_yield): the thread's share of the test, made once per
 * transfer.  The free-threaded build enters and suspends one level per
 * word, as golden87's generator_thread_is_plain decided: another thread
 * can claim a receiver between its guard and its claim.  A DTrace probe
 * reports each level's entry and return, which a frame start and a
 * suspension fire. */
static inline bool
_PyRop_ChainThreadPlain(void)
{
#if defined(Py_GIL_DISABLED)
    return false;
#elif defined(WITH_DTRACE)
    return !PyDTrace_FUNCTION_ENTRY_ENABLED() && !PyDTrace_FUNCTION_RETURN_ENABLED();
#else
    return true;
#endif
}

/* The Send of the next level of a chain that level, a claimed and linked
 * generator frame not yet started, would run, or NULL where the walk stops.
 * Level resumes after the chain(resume) word of a yield-from loop, whose
 * words are a Send, that word, the resume head (a Resume) and a Jump.Direct
 * back to the Send, and the Send's value home is the word's resume home,
 * level's return slot: the assembler makes every chain(resume) word so
 * (check_delegation_loops, Python/ir_assemble.c), and words keep their
 * fields and family, so the walk only asserts it.  The walk goes on where
 * the word before is the chain(send) arm (a relaxed Send's jump is not);
 * its receiver passes the arm's guard with
 * the value sent in (less the PEP 523 hook, which the walk's entry tested);
 * level's recursion debit cannot fail, so a RecursionError is raised in the
 * level that raises it now; and level's start would skip its Resume
 * (_PyRop_StartSkips: no observed code, no stale instrumentation, no
 * pending event, no Resume.Warm of code lowered for the JIT that has no
 * live entries: compile rewrites the heads of compiled code to Resume.Poll,
 * so the walk passes compiled levels).  The start's test runs last: it
 * counts a signal check under Emscripten, as the start does.  A created
 * generator, an ordinary yield, an observed word, a Send of another arm and
 * a non-generator receiver end the walk. */
static inline Py_ALWAYS_INLINE _PyInstr *
_PyRop_ChainSend(PyThreadState *tstate, _PyInterpreterFrame *level,
                 PyValueBorrow sent)
{
    _PyInstr *resume = level->instr_ptr;
    if (!_PyRop_ChainResumes(IR_HANDLER(resume[-1])) ||
        tstate->py_recursion_remaining <= 0) {
        return NULL;
    }
#ifdef Py_DEBUG
    /* lltrace reports each frame's start */
    if (level->lltrace) {
        return NULL;
    }
#endif
    _PyInstr *send = resume - 2;
    assert(send >= level->ir_words);
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*send);
    if (!_PyRop_ChainSends(IR_HANDLER(word))) {
        return NULL;
    }
    assert(IR_HANDLER(resume[1]) == ROP_HANDLER_Jump_Direct);
    assert(IR_B(word) + 2 == level->return_slot);
    if (!_PyRop_ClaimableUnhooked(PyValue_Borrow(level->base[IR_B(word)]), sent) ||
        !_PyRop_StartSkips(tstate, level, resume)) {
        return NULL;
    }
    return send;
}

/* The chain entry of enter_generator and enter_for_generator: child is the
 * receiver's frame, claimed and linked.  While child resumes at the Send of
 * another level (_PyRop_ChainSend), do what child's start, its Resume, its
 * Jump.Direct and that Send would do: the recursion debit, instr_ptr at the
 * Send, return_slot the Send's value home (already) and return_pc the
 * chain(resume) word after it, and the claim and link of the Send's
 * receiver, which becomes child.  The value sent in stays with the caller,
 * for the deepest frame: each level's value home stays vacant, as the Send
 * that took it left it.  Returns the deepest frame. */
static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyRop_EnterChain(PyThreadState *tstate, _PyInterpreterFrame *child,
                  PyValueBorrow sent)
{
    if (!_PyRop_ChainThreadPlain()) {
        return child;
    }
    /* The arm's guard tested the hook; the walk runs no Python */
    assert(!IS_PEP523_HOOKED(tstate));
    _PyInstr *send;
    while ((send = _PyRop_ChainSend(tstate, child, sent)) != NULL) {
        tstate->py_recursion_remaining--;
        assert(PyValue_IsNull(child->base[child->return_slot]));
        child->instr_ptr = send;
        child->return_pc = send + 1;
        PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(
            child->base[IR_B(*send)]);
        int claimed = gen_claim(tstate, gen);
        assert(claimed);
        (void)claimed;
        child = _PyRop_LinkFrame(tstate, child, gen);
    }
    return child;
}

/* Send.Gen: claim the generator that obj.ClaimableGenerator accepted, as
 * SEND_GEN did, link its frame, and enter the chain below it.
 * Free-threaded, another thread can claim it first, and the send raises
 * what the generic send raises for an executing generator. */
static inline _PyInterpreterFrame *
_PyRop_EnterGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      PyValueBorrow receiver, PyValue sent)
{
    PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(receiver);
    if (!gen_claim(tstate, gen)) {
        PyObject *error = PyErr_GetRaisedException();
        PyValue_XCLOSE(sent);
        PyErr_SetRaisedException(error);
        return NULL;
    }
    _PyInterpreterFrame *child = _PyRop_EnterChain(
        tstate, _PyRop_LinkFrame(tstate, frame, gen), PyValue_Borrow(sent));
    _PyFrame_SetReturnValue(child, sent);
    return child;
}

Py_NO_INLINE bool
_PyRop_ClaimGenerator(PyThreadState *tstate, PyValueBorrow receiver,
                      PyValueBorrow sent);

Py_NO_INLINE _PyInterpreterFrame *
_PyRop_EnterClaimed(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow receiver, PyValue sent);

/* The rows of ForIter.Gen (Python/register_ops/iteration.rop): the guards of
 * the old _FOR_ITER_GEN_FRAME.  The answer of the first can be stale on the
 * free-threaded build: the claim in the second decides. */
static inline bool
_PyRop_ExactGeneratorIter(PyValueBorrow receiver)
{
    return _PyRop_IsObject(receiver) &&
        _PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET()) &&
        Py_TYPE(PyValue_AsKnownObjectBorrow(receiver)) == &PyGen_Type;
}

/* ForIter.Generic's claim: the guards of the old _FOR_ITER_GEN_FRAME, with
 * the claim of gen_try_set_executing.  A generator that is running, or that
 * another thread holds, is stepped. */
static inline bool
_PyRop_ClaimForGenerator(PyThreadState *tstate, PyValueBorrow receiver)
{
    if (IS_PEP523_HOOKED(tstate) || !_PyRop_IsObject(receiver)) {
        return false;
    }
    PyObject *object = PyValue_AsKnownObjectBorrow(receiver);
    return Py_TYPE(object) == &PyGen_Type &&
        gen_try_set_executing((PyGenObject *)object);
}

static inline _PyInterpreterFrame *
_PyRop_EnterForClaimed(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValueBorrow receiver)
{
    PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(receiver);
    return _PyRop_LinkGenerator(tstate, frame, gen, PyValue_None);
}

/* Claim the generator that obj.ClaimableForGenerator accepted and link its
 * frame under frame, with None to resume with, and enter the chain below
 * it.  NULL: another thread claimed it first, and ValueError is set. */
static inline _PyInterpreterFrame *
_PyRop_EnterForGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValueBorrow receiver)
{
    PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(receiver);
    if (!gen_claim(tstate, gen)) {
        return NULL;
    }
    _PyInterpreterFrame *child = _PyRop_EnterChain(
        tstate, _PyRop_LinkFrame(tstate, frame, gen), PyValue_Borrow(PyValue_None));
    _PyFrame_SetReturnValue(child, PyValue_None);
    return child;
}

/* ForIter.Complete's receiver, whose generator the return cleared:
 * golden87's gen_try_close_completed, else a close.  Either drains what a
 * deallocation queued (its weakref callbacks), so that they run at the
 * loop's exit (pycore_finalizer_queue.h). */
static inline void
_PyRop_CloseCompletedReceiver(PyValue receiver)
{
    if (PyValue_RefcountOnObject(PyValue_Borrow(receiver)) &&
        _PyGen_TryCloseClearedNoReentry(PyValue_AsKnownObjectBorrow(receiver))) {
        _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
        return;
    }
    _PyValue_XCloseDraining(receiver);
}

#ifdef Py_GIL_DISABLED
/* The item at index of a list that another thread may change: a count of
 * it, or false if the index is out of bounds or the item was replaced
 * meanwhile.  Upstream's _PyList_GetItemRefNoLock
 * (Objects/listobject.c); this list keeps no capacity header, so the item
 * array is read within the size just loaded. */
static inline bool
_PyRop_ListItemTry(PyObject *list, Py_ssize_t index, PyValue *out)
{
    if ((size_t)index >= (size_t)PyList_GET_SIZE(list)) {
        return false;
    }
    PyValue *items = _Py_atomic_load_ptr(&_PyList_CAST(list)->ob_item);
    if (items == NULL) {
        return false;
    }
    PyValueBorrow item = _PyValueSlot_LoadAtomic(&items[index]);
    return !PyValue_IsNull(item) &&
           _Py_TryIncrefCompareValue(&items[index], item, out);
}
#endif

/* obj.ListItemRef: the item at k, owned (BINARY_OP_SUBSCR_LIST_INT).  The
 * guard proved the bounds; in the free-threaded build another thread may
 * have changed the list since, and a lost race misses, as upstream's
 * EXIT_IF on _PyList_GetItemRef does. */
static inline Py_ALWAYS_INLINE bool
_PyRop_ListItemRef(PyValueBorrow v, PyValueBorrow k, PyValue *out)
{
    PyObject *list = PyValue_AsKnownObjectBorrow(v);
#ifdef Py_GIL_DISABLED
    return _PyRop_ListItemTry(list, _PyRop_ListIndex(list, k), out);
#else
    *out = PyValue_DUP(_PyList_ITEMS(list)[_PyRop_ListIndex(list, k)]);
    return true;
#endif
}

/* obj.ListStepItem: the item at i < size of the list being iterated, owned
 * (_ITER_NEXT_LIST); false only when the free-threaded build lost a race
 * (upstream's DEOPT_IF on a negative _PyList_GetItemRefNoLock) */
static inline Py_ALWAYS_INLINE bool
_PyRop_ListStepItem(PyValueBorrow v, Py_ssize_t i, PyValue *out)
{
    PyObject *list = PyValue_AsKnownObjectBorrow(v);
#ifdef Py_GIL_DISABLED
    return _PyRop_ListItemTry(list, i, out);
#else
    *out = PyValue_DUP(_PyList_ITEMS(list)[i]);
    return true;
#endif
}

/* ---- Python/register_ops/namespaces.rop ---- */

/* The rows of the namespace families (Python/register_ops/namespaces.rop).
 * Each is the body of the stack op's old handler.  A row that takes an
 * owner closes it on every path. */

PyAPI_FUNC(PyValue) _PyRop_LoadName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                uint32_t index);

PyAPI_FUNC(void) _PyRop_NoLocals(PyThreadState *tstate);

PyAPI_FUNC(PyValue) _PyRop_LoadBuildClass(PyThreadState *tstate, _PyInterpreterFrame *frame);

PyAPI_FUNC(_PyStatusValue) _PyRop_LoadFromDict(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow mapping, uint32_t index);

PyAPI_FUNC(PyValue) _PyRop_LoadGlobalOrBuiltin(_PyInterpreterFrame *frame, uint32_t index);

PyAPI_FUNC(int) _PyRop_StoreName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 uint32_t index, PyValue v);

PyAPI_FUNC(int) _PyRop_DeleteName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  uint32_t index);

PyAPI_FUNC(int) _PyRop_StoreGlobal(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   uint32_t index, PyValue v);

PyAPI_FUNC(int) _PyRop_DeleteGlobal(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    uint32_t index);

PyAPI_FUNC(int) _PyRop_SetupAnnotations(PyThreadState *tstate, _PyInterpreterFrame *frame);

PyValue
_PyRop_ImportName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyObject *name, PyValue level, PyValue fromlist,
                  uint32_t kind);

PyAPI_FUNC(PyValue) _PyRop_ImportFrom(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValue module, uint32_t index);

/* ---- Python/register_ops/numeric.rop ---- */

PyAPI_FUNC(PyValue) _PyRop_UnaryOp(uint32_t op, PyValue x);

PyAPI_FUNC(PyValue) _PyRop_AppendText(PyValue *home, PyValueBorrow right);

PyAPI_FUNC(PyValue) _PyRop_UnaryOp(uint32_t op, PyValue x);

/* ---- Python/register_ops/patterns.rop ---- */

PyAPI_FUNC(PyValue) _PyRop_ValueLength(PyValueBorrow v);

PyAPI_FUNC(int) _PyRop_TypeHasFlag(int kind, PyValueBorrow v);

PyValue
_PyRop_MatchClass(int count, const _PyRopSpan *parts);

PyAPI_FUNC(PyValue) _PyRop_MatchKeys(PyValueBorrow subject, PyValueBorrow keys);

/* ---- Python/register_ops/resume.rop ---- */

/* The rows of Resume (Python/register_ops/resume.rop) */

/* The code's instrumentation is current and no event is pending */
static inline bool
_PyRop_InstrumentationCurrent(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    return _Py_EvalBreaker(tstate) == FRAME_CODE_INSTRUMENTATION_VERSION();
}

/* Whether a resume point of this kind polls (the delegation loops and a
 * generator expression's start do not) */
static inline bool
_PyRop_ResumePolls(uint32_t kind)
{
    return kind < RESUME_AFTER_YIELD_FROM;
}

/* The code's instrumentation is current and no event is pending, for the
 * observing evaluator: the code carries the observed mark */
static inline bool
_PyRop_ObservingCurrent(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    return (_Py_EvalBreaker(tstate) | _PyCode_OBSERVED_MARK) ==
           FRAME_CODE_INSTRUMENTATION_VERSION();
}

/* Instrument the code if its version is out of date, and switch the frame
 * to the other evaluator if the code's mark asks for it: in the normal
 * evaluator (observing 0) if the code is observed, in the observing one if
 * it is not */
Py_NO_INLINE int
_PyRop_InstrumentIfStale(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         _PyInstr *site);

Py_NO_INLINE int
_PyRop_ObserveIfStale(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      _PyInstr *site);

Py_NO_INLINE int
_PyRop_ResumeEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, uint32_t kind);

/* ---- Python/register_ops/suspend.rop ---- */

Py_NO_INLINE int
_PyRop_YieldEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *site, PyValue *home);

PyAPI_FUNC(PyValue) _PyRop_GetAwaitable(PyValue x, uint32_t origin);

PyAPI_FUNC(PyValue) _PyRop_GetANext(PyValue *aiter_home);

/* A delegation chain's suspension (pyjit G4, golden87's gen_yield): a
 * generator has suspended to frame, its consumer.  While frame would run,
 * at its return_pc, the chain(resume) word of its yield-from loop, whose
 * value and resume homes are frame's return slot, do what that word would
 * do: suspend frame too, in the delegating state, and go on to its
 * consumer.  The value stays with the caller, for the last consumer: each
 * level's value home stays vacant, as the word that took it left it.  The
 * walk stops at a frame that is not a generator's, has a switch of evaluator
 * (its return_pc is the switch word), runs
 * observed code (the word would be its observer, which reports PY_YIELD),
 * and at any other word (a relaxed loop's
 * trailing jump, a for loop).  The free-threaded build suspends one level
 * per word, as golden87's generator_thread_is_plain decided
 * (_PyRop_ChainThreadPlain).  Returns the last consumer. */
static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyRop_SuspendChain(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    if (!_PyRop_ChainThreadPlain()) {
        return frame;
    }
    for (;;) {
        if (frame->owner != FRAME_OWNED_BY_GENERATOR ||
            _PyCode_IsObserved(_PyFrame_GetCode(frame))) {
            return frame;
        }
#ifdef Py_DEBUG
        /* lltrace reports each word */
        if (frame->lltrace) {
            return frame;
        }
#endif
        _PyInstr *yield = frame->return_pc;
        _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*yield);
        if (!_PyRop_ChainResumes(IR_HANDLER(word))) {
            return frame;
        }
        /* frame entered its consumer from the Send before the word, whose
         * value home is the word's value and resume homes (the assembler's
         * check_delegation_loops) */
        assert(!(word & IR_F_LOCAL_A) && IR_A(word) == frame->return_slot &&
               IR_B(word) == frame->return_slot);
        assert(PyValue_IsNull(frame->base[frame->return_slot]));
        frame->instr_ptr = yield + 1;
        PyGenObject *gen = _PyGen_GetGeneratorFromFrame(frame);
        tstate->exc_info = gen->gi_exc_state.previous_item;
        gen->gi_exc_state.previous_item = NULL;
        _Py_LeaveRecursiveCallPy(tstate);
        _PyInterpreterFrame *suspended = frame;
        _PyThreadState_UpdateLastProfiledFrame(tstate, suspended, suspended->previous);
        frame = tstate->current_frame = suspended->previous;
        suspended->previous = NULL;
        FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, FRAME_SUSPENDED_YIELD_FROM);
    }
}

/* Whether a Send site may be specialized on this receiver: a generator or
 * coroutine of the exact types while no PEP 523 hook is installed */
static inline bool
_PyRop_GeneratorReceiver(PyValueBorrow receiver)
{
    if (!_PyRop_IsObject(receiver) ||
        !_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET()))
    {
        return false;
    }
    PyTypeObject *type = Py_TYPE(PyValue_AsKnownObjectBorrow(receiver));
    return type == &PyGen_Type || type == &PyCoro_Type;
}

Py_NO_INLINE _PyStatusValue
_PyRop_SendVirtual(PyValueBorrow receiver, PyValueBorrow cursor, PyValue *next);

Py_NO_INLINE _PyStatusValue
_PyRop_SendStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow receiver, PyValueBorrow cursor,
                PyValueBorrow sent, PyValue *next);

Py_NO_INLINE _PyStatusValue
_PyRop_SendStopEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *site, PyValueBorrow receiver, PyValue value);

Py_NO_INLINE int
_PyRop_SendExitEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *site);

/* ---- Python/register_ops/text.rop ---- */

PyAPI_FUNC(PyValue) _PyRop_ConvertValue(int kind, PyValueBorrow v);

PyAPI_FUNC(PyValue) _PyRop_FormatPlain(PyValueBorrow v);

PyAPI_FUNC(PyValue) _PyRop_FormatValue(PyValueBorrow v, PyValueBorrow spec);

PyValue
_PyRop_JoinText(const _PyRopSpan *parts);

PyValue
_PyRop_BuildInterpolation(const _PyRopSpan *parts, int flags);

PyValue
_PyRop_BuildTemplate(const _PyRopSpan *parts);

/* ---- Python/register_ops/truth.rop ---- */

Py_NO_INLINE int
_PyRop_JumpEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *site);

/* Whether the jump word at site goes back */
static inline bool
_PyRop_GoesBack(_PyInstr *site, _PyInstr *target)
{
    return target <= site;
}

/* ---- Python/register_ops/values.rop ---- */

PyAPI_FUNC(void) _PyRop_UnboundLocal(_PyInterpreterFrame *frame, PyValue *home);

PyAPI_FUNC(PyValue) _PyRop_DeleteLocal(_PyInterpreterFrame *frame, PyValue *home);

void
_PyRop_RotateHomes(_PyInterpreterFrame *frame, const _PyRopSpan *homes);

/* ---- no row (shared helpers) ---- */

void
_PyRop_MoveInOrder(const _PyRopSpan *d, const _PyRopSpan *s);

void
_PyRop_CloseSpan(const _PyRopSpan *s);

void
_PyRop_CopyHomes(const _PyRopSpan *d, const _PyRopSpan *s);

#endif /* !Py_CEVAL_LEAVES_H */
