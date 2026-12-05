/* The out-of-line leaf bodies, by family area in .rop file order (declared in
 * ceval_leaves.h) */

#include "ceval_shared.h"


/* ---- Python/register_ops/lib/call.rop ---- */

/* The pending events of a poll, with the loop switch first: the poll's word
 * runs again at the switch word, real, and the other events wait for it */
Py_NO_INLINE _Py_COLD_FUNCTION int
_PyRop_HandlePoll(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *real)
{
    if (_Py_eval_breaker_bit_is_set(tstate, _PY_EVAL_LOOP_SWITCH_BIT)) {
        _Py_unset_eval_breaker_bit(tstate, _PY_EVAL_LOOP_SWITCH_BIT);
        if (!_PyEval_SwitchSkips(frame)) {
            return _PyEval_SwitchAt(tstate, frame, real);
        }
    }
    return _Py_HandlePending(tstate);
}

static int _PyRop_EdgeEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            _PyInstr *site, bool taken, int event);

/* The row of BranchTruth.Observed and BranchNone.Observed: the event of the
 * edge the word took, as _PyEval_ir_event_edge() fires it. */
Py_NO_INLINE int
_PyRop_BranchEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, bool taken)
{
    return _PyRop_EdgeEvent(tstate, frame, site, taken,
                            taken ? PY_MONITORING_EVENT_BRANCH_RIGHT
                                  : PY_MONITORING_EVENT_BRANCH_LEFT);
}

/* ---- Python/register_ops/attrs.rop ---- */

/* PyUnicode_Append takes the address of the string it replaces.  Consumes
 * `left` and returns the result, or NULL with an exception set; `left` is
 * released on error, as PyUnicode_Append does. */
static Py_NO_INLINE PyObject *
value_unicode_append(PyObject *left, PyObject *right)
{
    PyUnicode_Append(&left, right);
    return left;
}

/* _PyDict_MergeUniq reports the duplicate key through an out-parameter.
 * Returns the status and, on a negative status, the new reference to the
 * duplicate key or NULL. */
static Py_NO_INLINE _PyStatusObject
value_dict_merge_uniq(PyObject *dict, PyObject *update)
{
    PyObject *dupkey = NULL;
    _PyStatusObject result;
    result.status = _PyDict_MergeUniq(dict, update, &dupkey);
    result.object = dupkey;
    return result;
}

/* _PyEval_ExceptionGroupMatch returns its two results through
 * out-parameters.  Returns {match, rest} as new references; match is NULL
 * when the match raised (an exception is set). */
static Py_NO_INLINE _PyObjectPair
value_exception_group_match(_PyInterpreterFrame *frame, PyObject *exc_value,
                            PyObject *match_type)
{
    PyObject *match = NULL;
    PyObject *rest = NULL;
    _PyObjectPair result = {NULL, NULL};
    if (_PyEval_ExceptionGroupMatch(frame, exc_value, match_type,
                                    &match, &rest) < 0) {
        return result;
    }
    assert((match == NULL) == (rest == NULL));
    result.match = match;
    result.rest = rest;
    return result;
}

static Py_NO_INLINE _PyValuePair
_PyEval_GetIter(PyValue iterable, int yield_from)
{
    _PyValuePair result = {PyValue_NULL, PyValue_NULL};
    PyTypeObject *tp = PyValue_TYPE(iterable);
    if (_PyType_IteratesByIndex(tp)) {
        /* Leave iterable on stack and push tagged index 0 */
        result.first = iterable;
        result.second = PyValue_TagIndex(0);
        return result;
    }
    if (tp->tp_iter == PyObject_SelfIter) {
        result.first = iterable;
        return result;
    }
    if (yield_from && tp == &PyCoro_Type) {
        if (yield_from == GET_ITER_YIELD_FROM_CORO_CHECK) {
            /* `iterable` is a coroutine and it is used in a 'yield from'
            * expression of a regular generator. */
            PyErr_SetString(PyExc_TypeError,
                            "cannot 'yield from' a coroutine object "
                            "in a non-coroutine generator");
            PyValue_CLOSE(iterable);
            return result;
        }
        result.first = iterable;
        return result;
    }
    /* Pop iterable, and push iterator then NULL. An int or float is not
       iterable; PyObject_GetIter() raises the error. */
    PyObject *iter_o = _PyValue_GetIter(iterable);
    PyValue_CLOSE(iterable);
    if (iter_o == NULL) {
        return result;
    }
    result.first = PyValue_FromObjectSteal(iter_o);
    return result;
}

Py_NO_INLINE int
_PyRop_SetAttr(PyValueBorrow owner, PyObject *name, PyValueBorrow value)
{
    return (_PyValue_SetAttr)(owner, name, value);
}

/* The deletion protocol: a store of no value */
Py_NO_INLINE int
_PyRop_DelAttr(PyValueBorrow owner, PyObject *name)
{
    return (_PyValue_SetAttr)(owner, name, PyValue_Borrow(PyValue_NULL));
}

Py_NO_INLINE PyValue
_PyRop_SuperLookup(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                   PyValueBorrow global_super, PyValueBorrow cls,
                   PyValueBorrow self, PyObject *name)
{
    return rop_super_lookup(tstate, frame, site, global_super, cls, self, false, name,
                            false);
}

Py_NO_INLINE PyValue
_PyRop_SuperLookupObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           PyValueBorrow global_super, PyValueBorrow cls,
                   PyValueBorrow self, PyObject *name)
{
    return rop_super_lookup(tstate, frame, site, global_super, cls, self, false, name,
                            true);
}

Py_NO_INLINE PyValue
_PyRop_SuperLookupExplicit(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           PyValueBorrow global_super, PyValueBorrow cls,
                   PyValueBorrow self, PyObject *name)
{
    return rop_super_lookup(tstate, frame, site, global_super, cls, self, true, name,
                            false);
}

Py_NO_INLINE PyValue
_PyRop_SuperLookupExplicitObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                                   PyValueBorrow global_super, PyValueBorrow cls,
                   PyValueBorrow self, PyObject *name)
{
    return rop_super_lookup(tstate, frame, site, global_super, cls, self, true, name,
                            true);
}

/* The method forms of the lookups above: the attribute is bound, so the call
 * has no receiver of its own */
#define ROP_SUPER_METHOD_WRAPPER(name, from)                                  \
        Py_NO_INLINE PyValue                                               \
    name(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,   \
         PyValueBorrow global_super, PyValueBorrow cls,                       \
         PyValueBorrow self_in, PyObject *attr_name, PyValue *self)           \
    {                                                                         \
        *self = PyValue_NULL;                                                 \
        return from(tstate, frame, site, global_super, cls, self_in,          \
                    attr_name);                                               \
    }
ROP_SUPER_METHOD_WRAPPER(_PyRop_SuperMethod, _PyRop_SuperLookup)
ROP_SUPER_METHOD_WRAPPER(_PyRop_SuperMethodObserved, _PyRop_SuperLookupObserved)
ROP_SUPER_METHOD_WRAPPER(_PyRop_SuperMethodExplicit, _PyRop_SuperLookupExplicit)
ROP_SUPER_METHOD_WRAPPER(_PyRop_SuperMethodExplicitObserved,
                         _PyRop_SuperLookupExplicitObserved)
#undef ROP_SUPER_METHOD_WRAPPER
/* super(...).name without the super object, as LOAD_SUPER_ATTR_ATTR did.  The
 * parts are borrowed: the row retires them. */
Py_NO_INLINE PyValue
_PyRop_SuperLookupBuiltin(PyValueBorrow global_super, PyValueBorrow cls,
                          PyValueBorrow self, PyObject *name)
{
    (void)global_super;
    _PyStatusValue found = _PySuper_LookupValue(
        (PyTypeObject *)PyValue_AsKnownObjectBorrow(cls), self, name, 0);
    if (found.status < 0) {
        return PyValue_NULL;
    }
    return found.value;
}

/* LOAD_SUPER_ATTR_METHOD: an unbound method comes with the receiver as the
 * call's self, a new reference to the borrowed receiver; a bound result has
 * no receiver.  Only a receiver whose type has the generic getattro can have
 * a method returned unbound.  The parts are borrowed: the row retires them. */
Py_NO_INLINE PyValue
_PyRop_SuperLookupBuiltinMethod(PyValueBorrow global_super, PyValueBorrow cls,
                                PyValueBorrow self, PyObject *name,
                                PyValue *self_out)
{
    (void)global_super;
    *self_out = PyValue_NULL;
    _PyStatusValue found = _PySuper_LookupValue(
        (PyTypeObject *)PyValue_AsKnownObjectBorrow(cls), self, name,
        PyValue_TYPE(self)->tp_getattro == PyObject_GenericGetAttr);
    if (found.status < 0) {
        return PyValue_NULL;
    }
    if (found.status > 0) {
        *self_out = PyValue_DUP(self);
    }
    return found.value;
}

/* The method of a special name on the receiver's type.  The lookup works on
 * a counted copy of the receiver, which it keeps (*self) when the method is
 * unbound and closes when the method is bound.  A missing method raises the
 * protocol's TypeError, naming the asynchronous protocol when the type has
 * it. */
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_LookupSpecial(PyValueBorrow obj, uint32_t which, PyValue *self)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyValue receiver = PyValue_DUP(obj);
    PyValue method = PyValue_NULL;
    int rc = _PyObject_LookupSpecialMethod(NULL, _Py_SpecialMethods[which].name,
                                           &method, &receiver);
    *self = PyValue_NULL;
    if (rc <= 0) {
        if (rc == 0) {
            PyTypeObject *owner_type = PyValue_TYPE(receiver);
            const char *errfmt = _PyEval_SpecialMethodCanSuggest(owner_type, which)
                ? _Py_SpecialMethods[which].error_suggestion
                : _Py_SpecialMethods[which].error;
            assert(!_PyErr_Occurred(tstate));
            assert(errfmt != NULL);
            _PyErr_Format(tstate, PyExc_TypeError, errfmt, owner_type);
        }
        PyValue_XCLOSE(receiver);
        return PyValue_NULL;
    }
    *self = receiver;
    return method;
}

/* ---- Python/register_ops/calls.rop ---- */

/* __init__'s result that is not None: the TypeError that EXIT_INIT_CHECK
 * raises, the value closed */
Py_NO_INLINE PyAPI_FUNC(void)
_PyRop_InitResultError(PyValue value)
{
    PyErr_Format(PyExc_TypeError,
                 "__init__() should return None, not '%.200s'",
                 PyValue_TYPE(value)->tp_name);
    PyValue_CLOSE(value);
}

Py_NO_INLINE PyValue
_PyRop_ReturnEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, PyValue value)
{
    if (_Py_call_instrumentation_arg(tstate, PY_MONITORING_EVENT_PY_RETURN,
                                     frame, site, value)) {
        PyValue_CLOSE(value);
        return PyValue_NULL;
    }
    return value;
}

/* ---- Python/register_ops/cells.rop ---- */

/* The rows of the cell families (Python/register_ops/cells.rop) */
void
_PyRop_UnboundCell(_PyInterpreterFrame *frame, uint16_t slot)
{
    _PyEval_FormatExcUnbound(_PyThreadState_GET(), _PyFrame_GetCode(frame), slot);
}

_PyStatusValue
_PyRop_LoadFromDictCell(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        PyValueBorrow mapping, uint16_t slot)
{
    assert(PyValue_IsObject(mapping));
    PyObject *name = _PyTuple_GET_OBJECT(
        _PyFrame_GetCode(frame)->co_localsplusnames, slot);
    return _PyEval_value_load_from_dict(tstate, PyValue_AsKnownObjectBorrow(mapping), name);
}

/* ---- Python/register_ops/cleanup.rop ---- */

/* The BRANCH_RIGHT event of END_ASYNC_FOR, reported at the SEND of its loop
 * that the word names (the former INSTRUMENTED_JUMP of _MONITOR_END_ASYNC_FOR).
 * A callback that moves the frame leaves the word to run in frame->return_pc,
 * where the redirect exit goes on. */
Py_NO_INLINE int
_PyRop_EndAsyncForEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        _PyInstr *site)
{
    if (tstate->tracing) {
        return 0;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(*site));
    _PyInstr *send = site + 1 + _PyIR_FormatDistance(fmt, *site);
    _PyInstr *dest = site + 1 + fmt->fixed_words;
    frame->return_pc = dest;
    _PyIRObserverResult result = _Py_call_instrumentation_jump(
        site, tstate, PY_MONITORING_EVENT_BRANCH_RIGHT, frame, send, dest);
    if (result.status < 0) {
        return -1;
    }
    if (result.status > 0) {
        frame->return_pc = result.next;
    }
    return result.status;
}

/* ---- Python/register_ops/displays.rop ---- */

/* The owners of the items of a span, in order: a temporary's owner moves out
 * of its home, and a local's binding gets an owner of its own.  Every home
 * of a temporary is vacant on return. */
void
_PyEval_rop_take_items(const _PyRopSpan *span, PyValue *vals)
{
    _PyInterpreterFrame *frame = span->frame;
    int nlocals = _PyCode_IRFixed(_PyFrame_GetCode(frame));
    for (int i = 0; i < span->count; i++) {
        int slot = _PyRopSpan_Slot(span, i);
        PyValue *home = &frame->slots[slot];
        vals[i] = slot < nlocals ? PyValue_DUP(PyValue_Borrow(*home))
                                 : _PyFrame_TakeHome(frame, home);
    }
}

static void
rop_close_items(PyValue *vals, int n)
{
    for (int i = 0; i < n; i++) {
        PyValue_XCLOSE(vals[i]);
    }
}

/* The borrowed values of the items of a span, in order */
void
_PyEval_rop_borrow_items(const _PyRopSpan *span, PyValueBorrow *vals)
{
    _PyInterpreterFrame *frame = span->frame;
    for (int i = 0; i < span->count; i++) {
        vals[i] = PyValue_Borrow(frame->slots[_PyRopSpan_Slot(span, i)]);
    }
}

/* The leaves that take a value span get the owners of the items and their
 * count; the wrapper that gathers them is generated (generated_rop_spans.h) */
PyValue
_PyRop_BuildList(PyValue *vals, Py_ssize_t n)
{
    PyObject *list = _PyList_FromValueStealOnSuccess(vals, n);
    if (list == NULL) {
        rop_close_items(vals, n);
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal(list);
}

Py_NO_INLINE PyValue
_PyRop_BuildSet(PyValue *vals, Py_ssize_t n)
{
    PyObject *set = PySet_New(NULL);
    int err = set == NULL;
    for (int i = 0; i < n; i++) {
        if (err == 0) {
            // Steals the value, on failure too
            err = _PySet_AddValueTakeRef((PySetObject *)set, vals[i]);
        }
        else {
            PyValue_CLOSE(vals[i]);
        }
    }
    if (err) {
        Py_XDECREF(set);
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal(set);
}

Py_NO_INLINE PyValue
_PyRop_BuildMap(PyValue *vals, Py_ssize_t n)
{
    assert(n % 2 == 0);
    PyObject *map = _PyDict_FromValueItems(vals, 2, vals + 1, 2, n / 2);
    rop_close_items(vals, n);
    if (map == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal(map);
}

/* The three updates read the container and the source from their homes. A
 * count of their own holds each across the call, which runs Python and may
 * reassign a local that names either. */
int
_PyRop_ListExtend(PyValueBorrow list_b, PyValueBorrow it)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyValue list_st = PyValue_DUP(list_b);
    PyValue iterable_st = PyValue_DUP(it);
    int res = 0;
    // A number is not iterable
    if (!PyValue_IsObject(PyValue_Borrow(iterable_st))) {
        _PyErr_Format(tstate, PyExc_TypeError,
                      "Value after * must be an iterable, not %.200s",
                      PyValue_TYPE(PyValue_Borrow(iterable_st))->tp_name);
        res = -1;
        goto done;
    }
    PyObject *list = PyValue_AsKnownObjectBorrow(PyValue_Borrow(list_st));
    PyObject *iterable = PyValue_AsKnownObjectBorrow(PyValue_Borrow(iterable_st));
    PyObject *none_val = _PyList_Extend((PyListObject *)list, iterable);
    if (none_val == NULL) {
        int matches = _PyErr_ExceptionMatches(tstate, PyExc_TypeError);
        if (matches &&
            (Py_TYPE(iterable)->tp_iter == NULL &&
             !_PyValue_SequenceCheck(PyValue_FromObjectBorrow(iterable))))
        {
            _PyErr_Clear(tstate);
            _PyErr_Format(tstate, PyExc_TypeError,
                          "Value after * must be an iterable, not %.200s",
                          Py_TYPE(iterable)->tp_name);
        }
        res = -1;
        goto done;
    }
    assert(Py_IsNone(none_val));
done:
    PyValue_CLOSE(iterable_st);
    PyValue_CLOSE(list_st);
    return res;
}

int
_PyRop_SetUnion(PyValueBorrow set_b, PyValueBorrow it)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyValue set = PyValue_DUP(set_b);
    PyValue iterable = PyValue_DUP(it);
    int res = 0;
    // A number is not iterable
    if (!PyValue_IsObject(PyValue_Borrow(iterable))) {
        _PyErr_Format(tstate, PyExc_TypeError,
                      "'%.200s' object is not iterable",
                      PyValue_TYPE(PyValue_Borrow(iterable))->tp_name);
        res = -1;
    }
    else if (_PySet_Update(PyValue_AsKnownObjectBorrow(PyValue_Borrow(set)),
                           PyValue_AsKnownObjectBorrow(PyValue_Borrow(iterable))) < 0)
    {
        res = -1;
    }
    PyValue_CLOSE(iterable);
    PyValue_CLOSE(set);
    return res;
}

int
_PyRop_DictOverlay(PyValueBorrow dict_b, PyValueBorrow update_b)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyValue dict = PyValue_DUP(dict_b);
    PyValue update = PyValue_DUP(update_b);
    int res = 0;
    // A number is not a mapping
    if (!PyValue_IsObject(PyValue_Borrow(update))) {
        _PyErr_Format(tstate, PyExc_TypeError,
                      "'%N' object is not a mapping",
                      PyValue_TYPE(PyValue_Borrow(update)));
        res = -1;
        goto done;
    }
    PyObject *dict_o = PyValue_AsKnownObjectBorrow(PyValue_Borrow(dict));
    PyObject *update_o = PyValue_AsKnownObjectBorrow(PyValue_Borrow(update));
    if (PyDict_Update(dict_o, update_o) < 0) {
        int matches = _PyErr_ExceptionMatches(tstate, PyExc_AttributeError);
        if (matches) {
            PyObject *exc = _PyErr_GetRaisedException(tstate);
            int has_keys = PyObject_HasAttrWithError(update_o, &_Py_ID(keys));
            if (has_keys == 0) {
                _PyErr_Format(tstate, PyExc_TypeError,
                              "'%T' object is not a mapping",
                              update_o);
                Py_XDECREF(exc);
            }
            else {
                _PyErr_ChainExceptions1(exc);
            }
        }
        res = -1;
    }
done:
    PyValue_CLOSE(update);
    PyValue_CLOSE(dict);
    return res;
}

int
_PyRop_MergeKeywords(PyValueBorrow fn, PyValueBorrow dict_b, PyValueBorrow update_b)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyValue dict = PyValue_DUP(dict_b);
    PyValue update = PyValue_DUP(update_b);
    PyValue callable = PyValue_DUP(fn);
    int res = 0;
    // A number is not a mapping
    if (!PyValue_IsObject(PyValue_Borrow(update))) {
        _PyErr_Format(tstate, PyExc_TypeError,
                      "Value after ** must be a mapping, not %N",
                      PyValue_TYPE(PyValue_Borrow(update)));
        res = -1;
        goto done;
    }
    PyObject *dict_o = PyValue_AsKnownObjectBorrow(PyValue_Borrow(dict));
    PyObject *update_o = PyValue_AsKnownObjectBorrow(PyValue_Borrow(update));
    _PyStatusObject merged = value_dict_merge_uniq(dict_o, update_o);
    if (merged.status < 0) {
        _PyEval_FormatKwargsError(tstate, PyValue_Borrow(callable), update_o,
                                  merged.object);
        Py_XDECREF(merged.object);
        res = -1;
    }
done:
    PyValue_CLOSE(callable);
    PyValue_CLOSE(update);
    PyValue_CLOSE(dict);
    return res;
}

/* ---- Python/register_ops/exceptions.rop ---- */

/* RAISE_VARARGS: the exception and the cause, if any, are spent.  Returns 0
 * for a bare raise that found a handled exception, now pending, and -1 for
 * every other outcome, with an exception pending. */
int
_PyRop_RaiseArgs(PyThreadState *tstate, PyValue *vals, Py_ssize_t n)
{
    assert(n < 3);
    PyObject *exc = NULL;
    PyObject *cause = NULL;
    bool bad_exc = false;
    bool cause_is_number = false;
    if (n > 0) {
        // A number is not an exception
        exc = PyValue_ObjectOrNull(vals[0]);
        bad_exc = exc == NULL;
    }
    // A number is not a cause: do_raise reports it after the exception is made
    if (n == 2) {
        cause = PyValue_ObjectOrNull(vals[1]);
        cause_is_number = cause == NULL;
    }
    // do_raise consumes owners of its own, made before the operands close
    PyObject *exc_owner = Py_XNewRef(exc);
    PyObject *cause_owner = Py_XNewRef(cause);
    rop_close_items(vals, n);
    if (bad_exc) {
        _PyErr_SetString(tstate, PyExc_TypeError,
                         "exceptions must derive from BaseException");
        Py_XDECREF(cause_owner);
        return -1;
    }
    return do_raise(tstate, exc_owner, cause_owner, cause_is_number) ? 0 : -1;
}

/* The match is returned, the rest through *rest.  Both operands are spent. */
PyValue
_PyRop_GroupMatch(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValue held_exc, PyValue held_type, PyValue *rest)
{
    // The exception being handled is an object
    PyObject *exc_value = PyValue_AsKnownObjectBorrow(held_exc);
    PyObject *match_type = PyValue_AsKnownObjectBorrow(held_type);
    _PyObjectPair matched = value_exception_group_match(frame, exc_value, match_type);
    PyValue_CLOSE(held_type);
    PyValue_CLOSE(held_exc);
    // A null match is an error, including a failed match
    if (matched.match == NULL) {
        return PyValue_NULL;
    }
    if (!Py_IsNone(matched.match)) {
        PyErr_SetHandledException(matched.match);
    }
    *rest = PyValue_FromObjectSteal(matched.rest);
    return PyValue_FromObjectSteal(matched.match);
}

/* ---- Python/register_ops/functions.rop ---- */

/* The function over the code, and the attributes of `present`: bit k is
 * the compiler's flag 1 << k, and the span holds the attributes in the order
 * of their bits.  The code and every attribute are spent on both outcomes. */
Py_NO_INLINE PyValue
_PyRop_FunctionMake(_PyInterpreterFrame *frame, PyValue code,
                    PyValue *vals, Py_ssize_t n, uint8_t present)
{
    PyObject *codeobj = PyValue_AsKnownObjectBorrow(code);
    PyFunctionObject *func_obj = (PyFunctionObject *)
        PyFunction_New(codeobj, frame->f_globals);
    if (func_obj == NULL) {
        // Close the owners with the exception set aside
        PyObject *exc = PyErr_GetRaisedException();
        PyValue_XCLOSE(code);
        rop_close_items(vals, n);
        PyErr_SetRaisedException(exc);
        return PyValue_NULL;
    }
    _PyFunction_SetVersion(
        func_obj, ((PyCodeObject *)func_obj->func_code)->co_version);
    PyValue_XCLOSE(code);
    int i = 0;
    for (uint32_t bits = present; bits != 0; bits &= bits - 1) {
        _PyFunction_StoreAttribute(func_obj, bits & -bits,
                                   PyValue_AsKnownObjectSteal(vals[i++]));
    }
    assert(i == n);
    return PyValue_FromObjectSteal((PyObject *)func_obj);
}

PyValue
_PyRop_IntrinsicUnary(PyThreadState *tstate, uint32_t id, PyValue x)
{
    PyValue value = x;
    // The intrinsics take objects: the helper boxes a number
    PyValue res = _PyEval_CallIntrinsic1(tstate, rop_intrinsic_number[id],
                                         value);
    PyValue_XCLOSE(value);
    return res;
}

PyValue
_PyRop_IntrinsicImportStar(PyThreadState *tstate, PyValue x)
{
    PyValue value = x;
    PyValue res = _PyEval_CallIntrinsic1(tstate, INTRINSIC_IMPORT_STAR, value);
    PyValue_XCLOSE(value);
    return res;
}

PyValue
_PyRop_IntrinsicStopIteration(PyThreadState *tstate, PyValue x)
{
    PyValue value = x;
    PyValue res = _PyEval_CallIntrinsic1(tstate, INTRINSIC_STOPITERATION_ERROR,
                                         value);
    PyValue_XCLOSE(value);
    return res;
}

/* ---- Python/register_ops/items.rop ---- */

/* The slice of two or three parts.  Each temporary part leaves its home and
 * is closed on both paths, a local stays; the error is set aside while a
 * finalizer may run. */
PyValue
_PyRop_SliceFromParts(PyValue *parts, Py_ssize_t n)
{
    assert(n == 2 || n == 3);
    // The bounds are stored as the values they are: no box of an inline one
    PyValueBorrow step = PyValue_Borrow(PyValue_NULL);
    if (n == 3) {
        step = PyValue_Borrow(parts[2]);
    }
    PyObject *slice = _PySlice_FromValues(
        PyValue_Borrow(parts[0]), PyValue_Borrow(parts[1]), step);
    PyObject *exc = slice == NULL ? PyErr_GetRaisedException() : NULL;
    for (int i = 0; i < n; i++) {
        PyValue_XCLOSE(parts[i]);
    }
    if (slice == NULL) {
        PyErr_SetRaisedException(exc);
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal(slice);
}

/* ---- Python/register_ops/iteration.rop ---- */

/* IterOpen's open: 0 plain (an iterator, no cursor), 1 indexed (a second
 * owner of the source with a tagged cursor), -1 raised.  The source is
 * borrowed. */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_OpenIter(_PyInterpreterFrame *frame, PyValueBorrow source, uint32_t mode)
{
    (void)frame;
    static const int oparg_of_mode[] = {
        [ROP_ITERMODE_ORDINARY_ITER] = 0,
        [ROP_ITERMODE_DELEGATE_COROUTINE_OK] = GET_ITER_YIELD_FROM_NO_CHECK,
        [ROP_ITERMODE_DELEGATE_NO_COROUTINE] = GET_ITER_YIELD_FROM_CORO_CHECK,
    };
    assert(mode <= ROP_ITERMODE_DELEGATE_NO_COROUTINE);
    bool indexed = _PyType_IteratesByIndex(PyValue_TYPE(source));
    _PyValuePair got = _PyEval_GetIter(PyValue_DUP(source), oparg_of_mode[mode]);
    if (PyValue_IsNull(got.first)) {
        return (_PyStatusValue){-1, PyValue_NULL};
    }
    return (_PyStatusValue){indexed ? 1 : 0, got.first};
}

/* One step: 1 an item (its cursor in *next), 0 the end, -1 raised */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_ForIterStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   PyValueBorrow iter, PyValueBorrow cursor, PyValue *next)
{
    // The cursor is a tagged index or nothing: it owns no memory
    PyValue position = PyValue_IsNull(cursor)
        ? PyValue_NULL : PyValue_TagIndex(PyValue_UntagIndex(cursor));
    _PyForIterStep step = _PyForIter_VirtualIteratorNextInline(
        tstate, frame, iter, position);
    if (step.status < 0) {
        return (_PyStatusValue){-1, PyValue_NULL};
    }
    if (step.status == 0) {
        return (_PyStatusValue){0, PyValue_IsNull(step.value) ? PyValue_None
                                                              : step.value};
    }
    *next = step.cursor;
    return (_PyStatusValue){1, step.value};
}

/* The tagged branch of the generic step: 1 an item (the next cursor in
 * *next), 0 the end, -1 raised */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_IndexedStep(PyValueBorrow iter, PyValueBorrow cursor, PyValue *next)
{
    PyObject *iter_o = PyValue_AsKnownObjectBorrow(iter);
    intptr_t i = PyValue_UntagIndex(cursor);
    assert(i >= 0);
    _PyValueIndexPair step = Py_TYPE(iter_o)->_tp_iteritem(iter_o, i);
    if (PyValue_IsNull(step.value)) {
        return (_PyStatusValue){step.index < 0 ? -1 : 0, PyValue_None};
    }
    *next = PyValue_TagIndex(step.index);
    return (_PyStatusValue){1, step.value};
}

/* The value-slot branch of the generic step: status 0 the item, 1 the
 * completion value, -1 raised; a StopIteration is the end */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SlotStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow iter)
{
    PyObject *iter_o = PyValue_AsKnownObjectBorrow(iter);
    PyTypeObject *iter_type = Py_TYPE(iter_o);
    _Py_iternextvaluefunc next_value = _PyType_VALUE_SLOT(iter_type, iternext);
    _PyStatusValue step;
    if (next_value != NULL) {
        _PyType_CHECK_VALUE_ROW(iter_type, _Py_VALUE_SLOT_INDEX_iternext);
        step = next_value(iter_o);
    }
    else {
        step = _PyValue_IterStep(iter_o);
    }
    if (step.status == PYGEN_NEXT) {
        return (_PyStatusValue){0, step.value};
    }
    if (step.status == PYGEN_RETURN) {
        return (_PyStatusValue){1, PyValue_IsNull(step.value) ? PyValue_None
                                                              : step.value};
    }
    if (_PyForIter_StopIsExhaustion(tstate, frame)) {
        return (_PyStatusValue){1, PyValue_None};
    }
    return (_PyStatusValue){-1, PyValue_NULL};
}

/* ForIter.Observed's STOP_ITERATION: the event of the completion value,
 * reported before the loop's pair is retired.  The exit is where the word
 * goes on exhaustion.  The value is closed on every path. */
Py_NO_INLINE int
_PyRop_StopIterationEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          _PyInstr *site, PyValueBorrow receiver,
                          PyValue value)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(*site));
    _PyInstr *dest = site + 1 + _PyIR_FormatDistance(fmt, *site);
    frame->return_pc = dest;
    int status = _PyIR_ObserveStopIteration(tstate, frame, site, dest,
                                            receiver, PyValue_Borrow(value));
    PyValue_CLOSE(value);
    if (status > 0) {
        frame->return_pc = frame->instr_ptr;
    }
    return status;
}

/* Send.Generic: the claim of the old generic _SEND.  A receiver that is not
 * claimable, or that another thread has claimed or is reading (its state is
 * SUSPENDED_YIELD_FROM_LOCKED), is stepped by _PyValue_Send, which waits. */
Py_NO_INLINE PyAPI_FUNC(bool)
_PyRop_ClaimGenerator(PyThreadState *tstate, PyValueBorrow receiver,
                      PyValueBorrow sent)
{
    if (IS_PEP523_HOOKED(tstate) || !PyValue_IsObject(receiver)) {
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
    return gen_try_set_executing(gen);
}

/* Link the generator that _PyRop_ClaimGenerator claimed */
Py_NO_INLINE PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_EnterClaimed(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow receiver, PyValue sent)
{
    PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(receiver);
    return _PyRop_LinkGenerator(tstate, frame, gen, sent);
}

/* ---- Python/register_ops/namespaces.rop ---- */

_PyStatusValue
_PyRop_LoadFromDict(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow mapping, uint16_t index)
{
    assert(PyValue_IsObject(mapping));
    return _PyEval_value_load_from_dict(tstate, PyValue_AsKnownObjectBorrow(mapping),
                                _PyRop_NameAt(frame, index));
}

int
_PyRop_SetupAnnotations(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    PyObject *locals = frame->f_locals;
    if (locals == NULL) {
        _PyErr_Format(tstate, PyExc_SystemError,
                      "no locals found when setting up annotations");
        return -1;
    }
    /* check if __annotations__ in locals()... */
    _PyStatusValue found = _PyValue_GetOptionalItem(
        PyValue_FromObjectBorrow(locals),
        PyValue_FromObjectBorrow(&_Py_ID(__annotations__)));
    if (found.status < 0) {
        return -1;
    }
    if (found.status > 0) {
        PyValue_CLOSE(found.value);
        return 0;
    }
    PyObject *ann_dict = PyDict_New();
    if (ann_dict == NULL) {
        return -1;
    }
    int err = _PyValue_SetItem(PyValue_FromObjectBorrow(locals),
                               PyValue_FromObjectBorrow(&_Py_ID(__annotations__)),
                               PyValue_FromObjectBorrow(ann_dict));
    Py_DECREF(ann_dict);
    return err ? -1 : 0;
}

PyValue
_PyRop_ImportName(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyObject *name, PyValue level, PyValue fromlist,
                  uint32_t kind)
{
    // The compiler loads fromlist from a constant: None or a tuple of str
    PyObject *fromlist_o = PyValue_AsKnownObjectBorrow(fromlist);
    // The level is an inline int: read it without a box
    int ilevel = value_import_level(level);
    PyObject *res_o = NULL;
    if (ilevel != -1 || !_PyErr_Occurred(tstate)) {
        if (kind != ROP_IMPORTKIND_IMPORT_EAGER) {
            res_o = _PyEval_LazyImportName(tstate, _PyFrame_GetBuiltins(frame),
                                           frame->f_globals, frame->f_locals,
                                           name, fromlist_o, ilevel,
                                           kind == ROP_IMPORTKIND_IMPORT_LAZY);
        }
        else {
            res_o = _PyEval_ImportName(tstate, _PyFrame_GetBuiltins(frame),
                                       frame->f_globals, frame->f_locals,
                                       name, fromlist_o, ilevel);
        }
    }
    PyValue_XCLOSE(level);
    PyValue_XCLOSE(fromlist);
    return res_o == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res_o);
}

/* ---- Python/register_ops/numeric.rop ---- */

/* AppendText.Text (numeric.rop): the in-place append of `s += t`.  The
 * string's owner leaves the local before the append, so PyUnicode_Append sees
 * the local's reference as the only one and may extend the buffer in place;
 * that keeps a loop of appends linear.  Failure leaves the local vacant and
 * the string released, as the old handler did. */
PyValue
_PyRop_AppendText(PyValue left, PyValueBorrow right)
{
    assert(PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(left)));
    PyObject *grown = value_unicode_append(PyValue_AsKnownObjectSteal(left),
                                           PyValue_AsKnownObjectBorrow(right));
    if (grown == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromNonNumberSteal(grown);
}

/* ---- Python/register_ops/resume.rop ---- */

/* Instrument the code if its version is out of date, as _MAYBE_INSTRUMENT,
 * and switch the frame to the other evaluator if it goes on there
 * (_PyEval_SwitchesLoop()): the RESUME word runs again there.  The caller
 * then goes on in the evaluator that it ran in, through the switch word. */
static int
instrument_if_stale(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    _PyInstr *site, int observing)
{
#ifdef Py_GIL_DISABLED
    // For thread-safety, the instrumentation version is checked even when
    // tracing: another thread may rewrite the bytecode while this one runs.
    int check_instrumentation = 1;
#else
    int check_instrumentation = (tstate->tracing == 0);
#endif
    PyCodeObject *code = _PyFrame_GetCode(frame);
    if (check_instrumentation) {
        uintptr_t global_version = _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker)
                                   & ~_PY_EVAL_EVENTS_MASK;
        uintptr_t code_version = FT_ATOMIC_LOAD_UINTPTR_ACQUIRE(
            code->_co_instrumentation_version) & ~_PyCode_OBSERVED_MARK;
        if (code_version != global_version && _Py_Instrument(code, tstate->interp)) {
            return -1;
        }
    }
    if (!_PyEval_SwitchesLoop(frame, observing)) {
        return 0;
    }
    _PyInterpreterFrame *caller = frame->previous;
    if (caller->owner != FRAME_OWNED_BY_INTERPRETER &&
        caller->return_pc != &_PyEval_SwitchWord &&
        !_PyEval_SwitchSkips(caller) &&
        !_PyEval_SwitchesLoop(caller, observing) &&
        _PyEval_SwitchAt(tstate, caller, caller->return_pc) < 0)
    {
        return -1;
    }
    return _PyEval_SwitchAt(tstate, frame, site);
}

/* A positive result means the frame goes on in the other evaluator:
 * return_pc is the switch word */
Py_NO_INLINE int
_PyRop_InstrumentIfStale(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         _PyInstr *site)
{
    return instrument_if_stale(tstate, frame, site, 0);
}

Py_NO_INLINE int
_PyRop_ObserveIfStale(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      _PyInstr *site)
{
    return instrument_if_stale(tstate, frame, site, 1);
}

/* PY_START at a frame's start, PY_RESUME at any other resume point, where
 * a tool listens (the observing evaluator runs every Resume word's observer
 * for its switch).  A callback that moves the frame leaves the word to run
 * in return_pc. */
Py_NO_INLINE int
_PyRop_ResumeEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, uint32_t kind)
{
    if (!(_PyFrame_Observed(frame, site) & _PyIR_OBSERVE_EVENTS)) {
        return 0;
    }
    int err = _Py_call_instrumentation(
        tstate, kind == RESUME_AT_FUNC_START ? PY_MONITORING_EVENT_PY_START
                                             : PY_MONITORING_EVENT_PY_RESUME,
        frame, site);
    if (err) {
        return -1;
    }
    if (frame->instr_ptr != site) {
        frame->return_pc = frame->instr_ptr;
        return 1;
    }
    return 0;
}

/* ---- Python/register_ops/suspend.rop ---- */

/* The row of Yield.Observed and YieldFrom.Observed: the PY_YIELD event, which
 * fires before the generator suspends.  The value stays in its home, which
 * the callback may not reach: a count of it is held across the call.  A
 * callback that moves the frame leaves the word to run in frame->return_pc,
 * where the redirect exit goes on. */
Py_NO_INLINE int
_PyRop_YieldEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *site, PyValueBorrow value)
{
    PyValue val = PyValue_DUP(value);
    int err = _Py_call_instrumentation_arg(
        tstate, PY_MONITORING_EVENT_PY_YIELD, frame, site,
        PyValue_Borrow(val));
    PyValue_CLOSE(val);
    if (err) {
        return -1;
    }
    if (frame->instr_ptr != site) {
        frame->return_pc = frame->instr_ptr;
        return 1;
    }
    return 0;
}

/* Send.Virtual: the next item of an index-protocol receiver, the step of
 * the old _SEND_VIRTUAL.  1 yielded (the next cursor in *next), 0 returned
 * (None), -1 raised. */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SendVirtual(PyValueBorrow receiver, PyValueBorrow cursor, PyValue *next)
{
    PyObject *iter = PyValue_AsKnownObjectBorrow(receiver);
    Py_ssize_t position = PyValue_UntagIndex(cursor);
    _PyValueIndexPair item = Py_TYPE(iter)->_tp_iteritem(iter, position);
    if (PyValue_IsNull(item.value)) {
        if (item.index < 0) {
            return (_PyStatusValue){-1, PyValue_NULL};
        }
        return (_PyStatusValue){0, PyValue_None};
    }
    *next = PyValue_TagIndex(item.index);
    return (_PyStatusValue){1, item.value};
}

/* One step of a receiver that is not entered: the cursor's next item for a
 * None sent to an index-protocol receiver, else what the receiver's send
 * returns.  1 yielded (the next cursor in *next), 0 returned, -1 raised. */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SendStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow receiver, PyValueBorrow cursor,
                PyValueBorrow sent, PyValue *next)
{
    if (!PyValue_IsNull(cursor) && PyValue_IsNone(sent)) {
        return _PyRop_ForIterStep(tstate, frame, receiver, cursor, next);
    }
    _PyStatusValue result = (_PyValue_Send)(PyValue_AsKnownObjectBorrow(receiver), sent);
    switch (result.status) {
    case PYGEN_ERROR:
        return (_PyStatusValue){-1, PyValue_NULL};
    case PYGEN_RETURN:
        return (_PyStatusValue){0, result.value};
    default:
        // The cursor is a tagged index or nothing: it stays as it is
        *next = PyValue_IsNull(cursor) ? PyValue_NULL
                                       : PyValue_TagIndex(PyValue_UntagIndex(cursor));
        return (_PyStatusValue){1, result.value};
    }
}

/* The STOP_ITERATION event of Send.Observed's completions, before the window
 * is retired.  The value is given back (0), or closed (1 moved the frame, -1
 * raised). */
Py_NO_INLINE _PyStatusValue
_PyRop_SendStopEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *site, PyValueBorrow receiver, PyValue value)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(*site));
    _PyInstr *dest = site + 1 + _PyIR_FormatDistance(fmt, *site);
    frame->instr_ptr = site;
    frame->return_pc = dest;
    int status = _PyIR_ObserveStopIteration(tstate, frame, site, dest,
                                            receiver, PyValue_Borrow(value));
    if (status == 0) {
        return (_PyStatusValue){0, value};
    }
    PyObject *error = status < 0 ? PyErr_GetRaisedException() : NULL;
    PyValue_XCLOSE(value);
    if (status < 0) {
        PyErr_SetRaisedException(error);
        return (_PyStatusValue){-1, PyValue_NULL};
    }
    frame->return_pc = frame->instr_ptr;
    return (_PyStatusValue){1, PyValue_NULL};
}

/* BRANCH_LEFT and the line events of the exit, once the window is retired:
 * the second phase of the old complete_step_impl */
Py_NO_INLINE int
_PyRop_SendExitEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *site)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(*site));
    _PyInstr *dest = site + 1 + _PyIR_FormatDistance(fmt, *site);
    frame->instr_ptr = site;
    frame->return_pc = dest;
    _PyIRStepResult observed = _PyIR_ObserveStep(
        tstate, frame, site, dest, PyValue_Borrow(PyValue_None), _PY_IR_SEND, 1);
    if (observed.status < 0) {
        return -1;
    }
    frame->instr_ptr = observed.next;
    if (observed.status == _PY_IR_STEP_REDIRECT) {
        frame->return_pc = frame->instr_ptr;
        return 1;
    }
    return 0;
}

/* ---- Python/register_ops/text.rop ---- */

/* The rows of BuildText (Python/register_ops/text.rop).  The join spends
 * every piece on every outcome; the interpolation and template rows borrow
 * theirs and the arm retires them. */
Py_NO_INLINE PyValue
_PyRop_JoinText(PyValue *vals, Py_ssize_t n)
{
    PyObject *objects[n + 1];
    // The pieces are str objects (constants and the results of Format),
    // never inline words
    for (int i = 0; i < n; i++) {
        assert(PyValue_IsObject(vals[i]));
        objects[i] = PyValue_AsKnownObjectBorrow(vals[i]);
    }
    PyObject *res = _PyUnicode_JoinArray(&_Py_STR(empty), objects, n);
    rop_close_items(vals, n);
    return res == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res);
}

/* The value may be a number: the interpolation holds its box */
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_BuildInterpolation(PyValueBorrow value, PyValueBorrow text, uint8_t flags)
{
    PyObject *res = _PyInterpolation_BuildValue(
        value, PyValue_AsKnownObjectBorrow(text), flags >> 2, &_Py_STR(empty));
    return res == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res);
}

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_BuildInterpolationFormat(PyValueBorrow value, PyValueBorrow text,
                                PyValueBorrow format, uint8_t flags)
{
    PyObject *res = _PyInterpolation_BuildValue(
        value, PyValue_AsKnownObjectBorrow(text), flags >> 2,
        PyValue_AsKnownObjectBorrow(format));
    return res == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res);
}

PyAPI_FUNC(PyValue)
_PyRop_BuildTemplate(PyValueBorrow strings, PyValueBorrow interpolations)
{
    PyObject *res = _PyTemplate_Build(PyValue_AsKnownObjectBorrow(strings),
                                      PyValue_AsKnownObjectBorrow(interpolations));
    return res == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res);
}

/* ---- Python/register_ops/truth.rop ---- */

/* The row of Jump.Observed: the JUMP event of the word's one edge */
Py_NO_INLINE int
_PyRop_JumpEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *site)
{
    return _PyRop_EdgeEvent(tstate, frame, site, true, PY_MONITORING_EVENT_JUMP);
}

/* ---- Python/register_ops/values.rop ---- */

void
_PyRop_RotateHomes(_PyInterpreterFrame *frame, const _PyRopSpan *homes)
{
    int last = _PyRopSpan_Slot(homes, homes->count - 1);
    PyValue held = _PyFrame_TakeHome(frame, &frame->slots[last]);
    for (int i = homes->count - 1; i > 0; i--) {
        int to = _PyRopSpan_Slot(homes, i);
        int from = _PyRopSpan_Slot(homes, i - 1);
        _PyFrame_WriteHome(frame, &frame->slots[to],
                           _PyFrame_TakeHome(frame, &frame->slots[from]));
    }
    _PyFrame_WriteHome(frame, &frame->slots[_PyRopSpan_Slot(homes, 0)], held);
}

/* ---- no row (shared helpers) ---- */

/* super(class, self), or super() when the class was implied; the class and
 * the receiver are counted for the call as its argument vector needs. */
Py_NO_INLINE PyValue
_PyRop_SuperCall(PyValueBorrow sup, PyValueBorrow cls, PyValueBorrow self,
                 bool explicit)
{
    PyValue stack[] = {PyValue_DUP(cls), PyValue_DUP(self)};
    PyValue super = _PyValue_Vectorcall(sup, stack, explicit ? 2 : 0, NULL);
    PyValue_CLOSE(stack[1]);
    PyValue_CLOSE(stack[0]);
    return super;
}

/* The event of the edge of the branch or jump word at site that the word
 * has committed to.  A callback that moves the frame leaves the word to run
 * in frame->return_pc, where the redirect exit goes on. */
static int
_PyRop_EdgeEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *site, bool taken, int event)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(*site));
    _PyInstr *dest = taken ? site + 1 + _PyIR_FormatDistance(fmt, *site)
                           : site + 1 + fmt->fixed_words;
    frame->return_pc = dest;
    _PyIRObserverResult result = _PyIR_ObserveCommittedBranch(
        tstate, frame, site, site, dest, event,
        taken ? _PyIR_EDGE_TAKEN : _PyIR_EDGE_FALLTHROUGH);
    PyObject *exception = result.status < 0 ? PyErr_GetRaisedException() : NULL;
    frame->instr_ptr = result.next;
    if (result.status < 0) {
        PyErr_SetRaisedException(exception);
        return -1;
    }
    if (result.status > 0) {
        frame->return_pc = result.next;
    }
    return result.status;
}

/* A span has at most IR_FIELD_MAX + 1 homes, whose owners a close holds in an
 * array on the stack; a frame of that size is probed page by page on entry
 * (-fstack-clash-protection), a hundred instructions for a close of one
 * home.  The usual span is short, so it has the short array and the rare
 * long one its own function. */
#define CLOSE_SPAN_SHORT 8

#define CLOSE_SPAN_BODY(N) \
    PyValue taken[N]; \
    for (int i = 0; i < s->count; i++) { \
        int slot = _PyRopSpan_Slot(s, i); \
        taken[i] = _PyFrame_TakeHome(s->frame, &s->frame->slots[slot]); \
    } \
    for (int i = 0; i < s->count; i++) { \
        _PyValue_XCloseDraining(taken[i]); \
    }

static Py_NO_INLINE void
close_span_long(const _PyRopSpan *s)
{
    // Every home is cleared before any close runs a finalizer
    CLOSE_SPAN_BODY(IR_FIELD_MAX + 1)
}

void
_PyRop_CloseSpan(const _PyRopSpan *s)
{
    if (s->count > CLOSE_SPAN_SHORT) {
        close_span_long(s);
        return;
    }
    // Every home is cleared before any close runs a finalizer
    CLOSE_SPAN_BODY(CLOSE_SPAN_SHORT)
}

_PyRopSrcs
_PyRop_SrcsOfSpan(const _PyRopSpan *span)
{
    _PyInterpreterFrame *frame = span->frame;
    int nlocals = _PyCode_IRFixed(_PyFrame_GetCode(frame));
    assert(span->count <= _PY_ROP_MAX_SRCS);
    _PyRopSrcs s = {.frame = frame, .n = (uint8_t)span->count};
    for (int i = 0; i < span->count; i++) {
        int slot = _PyRopSpan_Slot(span, i);
        s.home[i] = &frame->slots[slot];
        s.local[i] = slot < nlocals;
    }
    return s;
}

Py_NO_INLINE PyAPI_FUNC(void)
_PyRop_RetireSources(const _PyRopSpan *span)
{
    _PyRopSrcs s = _PyRop_SrcsOfSpan(span);
    for (int i = 0; i < s.n; i++) {
        if (!s.local[i]) {
            PyValue_XCLOSE(_PyFrame_TakeHome(s.frame, s.home[i]));
        }
    }
}

/* The rest of the publish `d[] = v` (_PyRop_PublishItems()) from element
 * i, whose home displaced last, a value that _PyValue_DropNoDealloc() left
 * with no count, which gets it back before any code runs: up to a
 * park of homes at a time, every home is written before any value it
 * displaced is closed, so no code runs until the park is published (a
 * longer span's items are a held tuple's). */
Py_NO_INLINE void
_PyRop_PublishItemsRest(_PyInterpreterFrame *frame, const _PyIRWord *head,
                        int first, int count, int nhead, int fixed,
                        const PyValue *items, PyValue hold, int i,
                        PyValue last)
{
    _PyRopSpan d = {frame, head, first, count, nhead, fixed};
    _PyValue_RestoreLast(last);
    PyValue park[_PY_ROP_PARK];
    int parked = 0;
    park[parked++] = last;
    for (i++; i < d.count; i++) {
        if (parked == _PY_ROP_PARK) {
            for (int p = 0; p < parked; p++) {
                PyValue_XCLOSE(park[p]);
            }
            parked = 0;
        }
        PyValue *home = &d.frame->slots[_PyRopSpan_Slot(&d, i)];
        park[parked++] = _PyFrame_TakeHome(d.frame, home);
        _PyFrame_WriteHome(d.frame, home,
                           PyValue_DUP(PyValue_Borrow(items[i])));
    }
    for (int p = 0; p < parked; p++) {
        PyValue_XCLOSE(park[p]);
    }
    PyValue_XCLOSE(hold);
    /* The publish is done: the finalizers of what it displaced run */
    _PyFinalizerQueue_DrainPending(_PyThreadState_GET());
}

/* The gathers of the value spans (Tools/cases_generator/rop_generator.py) */
#define ROP_SPAN_DEFINITIONS
#include "generated_rop_spans.h"
