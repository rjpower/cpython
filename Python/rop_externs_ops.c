/* Out-of-line ROP leaf externs for container, display, slice, iteration,
 * numeric, and text operations (displays.rop, items.rop, iteration.rop,
 * numeric.rop, text.rop). */

#include "ceval_shared.h"

/* ---- Internal helpers ---- */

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

/* ---- Python/register_ops/displays.rop ---- */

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
