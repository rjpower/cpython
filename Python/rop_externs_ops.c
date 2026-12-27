/*
 * Out-of-line runtime leaves for container, display, slice, iteration, numeric,
 * and text operations backing displays.rop, items.rop, iteration.rop,
 * numeric.rop, and text.rop, as declared in pycore_rop_externs_ops.h.
 *
 * Leaves steal, borrow, or close operand ownership strictly per the caller's
 * ROP row effect signature so neither fast paths nor error paths leak or
 * double-close. Inline slice and type fast paths live in pycore_rop_externs_ops.h.
 */

#include "ceval_shared.h"
#include <errno.h>
#include <math.h>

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

/* Whether iterating `tp` uses direct `_tp_iteritem` indexing instead of
 * allocating an iterator object.  Delegated iteration (`yield from`) exposes
 * the receiver through `gi_yieldfrom` and dispatches `.send`/`.throw`/`.close`
 * on it, so restrict indexed delegation to the exact built-in sequence types
 * whose native `_tp_iteritem` cannot be shadowed by subclass methods. */
static inline bool
rop_type_iterates_by_index(PyTypeObject *tp, int yield_from)
{
    if (yield_from) {
        return tp == &PyList_Type || tp == &PyTuple_Type ||
               tp == &PyUnicode_Type || tp == &PyBytes_Type;
    }
    return _PyType_IteratesByIndex(tp);
}

static Py_NO_INLINE _PyValuePair
_PyEval_GetIter(PyValue iterable, int yield_from)
{
    _PyValuePair result = {PyValue_NULL, PyValue_NULL};
    PyTypeObject *tp = PyValue_TYPE(iterable);
    if (rop_type_iterates_by_index(tp, yield_from)) {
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
    _PyValuePair got = _PyEval_GetIter(PyValue_DUP(source), oparg_of_mode[mode]);
    if (PyValue_IsNull(got.first)) {
        return (_PyStatusValue){-1, PyValue_NULL};
    }
    return (_PyStatusValue){!PyValue_IsNull(got.second) ? 1 : 0, got.first};
}

/* Packed-cursor helpers for zero-alloc dict / dict_items / dict_values / set
 * iteration (iteration.rop).  Cursor encodes (exp_used << 24) | pos inside a
 * 47-bit PyValue_TagIndex. */

static inline _PyStatusValue
rop_dict_packed_step_generic(PyDictObject *d, Py_ssize_t pos,
                             Py_ssize_t exp_used, uint32_t kind, PyValue *next)
{
    if (d->ma_used != exp_used) {
        PyErr_SetString(PyExc_RuntimeError,
                        "dictionary changed size during iteration");
        return (_PyStatusValue){-1, PyValue_NULL};
    }
    if (_PyDict_HasSplitTable(d) || d->ma_keys->dk_nentries != exp_used) {
        return _PyRop_DictMaterializeIter(d, pos, exp_used, kind, next);
    }
    if (pos >= exp_used) {
        return (_PyStatusValue){0, PyValue_None};
    }
    PyDictKeysObject *dk = d->ma_keys;
    PyValue key = PyValue_NULL, val = PyValue_NULL;
    if (dk->dk_kind == DICT_KEYS_UNICODE) {
        PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(dk)[pos];
        if (PyValue_IsNull(ep->me_value)) {
            return _PyRop_DictMaterializeIter(d, pos, exp_used, kind, next);
        }
        PyValueBorrow kb = _PyValue_PointerBorrow(ep->me_key);
        if (kind == ROP_DICTITERKIND_ITEM &&
            (PyValue_RefcountOnObject(kb) ||
             PyValue_RefcountOnObject(ep->me_value)))
        {
            return _PyRop_DictMaterializeIter(d, pos, exp_used, kind, next);
        }
        if (kind != ROP_DICTITERKIND_VALUE) {
            key = PyValue_DUP(kb);
        }
        if (kind != ROP_DICTITERKIND_KEY) {
            val = PyValue_DUP(ep->me_value);
        }
    }
    else {
        PyDictKeyEntry *ep = &DK_ENTRIES(dk)[pos];
        if (PyValue_IsNull(ep->me_value) || PyValue_IsNull(ep->me_key)) {
            return _PyRop_DictMaterializeIter(d, pos, exp_used, kind, next);
        }
        if (kind == ROP_DICTITERKIND_ITEM &&
            (PyValue_RefcountOnObject(ep->me_key) ||
             PyValue_RefcountOnObject(ep->me_value)))
        {
            return _PyRop_DictMaterializeIter(d, pos, exp_used, kind, next);
        }
        if (kind != ROP_DICTITERKIND_VALUE) {
            key = PyValue_DUP(ep->me_key);
        }
        if (kind != ROP_DICTITERKIND_KEY) {
            val = PyValue_DUP(ep->me_value);
        }
    }
    PyValue out;
    if (kind == ROP_DICTITERKIND_KEY) {
        out = key;
    }
    else if (kind == ROP_DICTITERKIND_VALUE) {
        out = val;
    }
    else {
        PyObject *tup = _PyTuple_FromPairTakeValue(key, val);
        if (tup == NULL) {
            return (_PyStatusValue){-1, PyValue_NULL};
        }
        out = PyValue_FromNonNumberSteal(tup);
    }
    *next = PyValue_TagIndex((exp_used << 24) | (pos + 1));
    return (_PyStatusValue){1, out};
}

Py_NO_INLINE PyAPI_FUNC(void)
_PyRop_DictSizeChangedErr(void)
{
    PyErr_SetString(PyExc_RuntimeError,
                    "dictionary changed size during iteration");
}

Py_NO_INLINE PyAPI_FUNC(void)
_PyRop_SetSizeChangedErr(void)
{
    PyErr_SetString(PyExc_RuntimeError,
                    "Set changed size during iteration");
}

/* Cold path for ForIter.Dict / DictItems / DictValues when a dense combined
 * dict acquires tombstones or converts mid-iteration while keeping ma_used ==
 * exp_used.  Allocates a real _PyDictIterObject positioned at (pos, exp_used,
 * len = exp_used - pos) and steps it once so exact CPython semantics (including
 * "dictionary keys changed during iteration") are preserved. */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_DictMaterializeIter(PyDictObject *d, Py_ssize_t pos, Py_ssize_t exp_used,
                           uint32_t kind, PyValue *out_iter)
{
    PyTypeObject *itertype;
    switch (kind) {
        case ROP_DICTITERKIND_KEY:
            itertype = &PyDictIterKey_Type;
            break;
        case ROP_DICTITERKIND_ITEM:
            itertype = &PyDictIterItem_Type;
            break;
        default:
            itertype = &PyDictIterValue_Type;
            break;
    }
    _PyDictIterObject *di = PyObject_GC_New(_PyDictIterObject, itertype);
    if (di == NULL) {
        return (_PyStatusValue){-1, PyValue_NULL};
    }
    di->di_dict = (PyDictObject *)Py_NewRef((PyObject *)d);
    di->di_used = exp_used;
    di->di_pos = pos;
    di->len = (exp_used >= pos) ? (exp_used - pos) : 0;
    di->di_result = NULL;
    _PyObject_GC_TRACK(di);

    _PyStatusValue step = _PyValue_IterStep((PyObject *)di);
    if (step.status == PYGEN_NEXT) {
        *out_iter = PyValue_FromNonNumberSteal((PyObject *)di);
        return (_PyStatusValue){1, step.value};
    }
    Py_DECREF(di);
    if (step.status == PYGEN_RETURN) {
        return (_PyStatusValue){0, PyValue_None};
    }
    return (_PyStatusValue){-1, PyValue_NULL};
}

/* Scan a set or frozenset table starting at `pos` for the next active entry
 * (skipping unused NULL slots and dummy hash == -1 tombstones).  Caller has
 * already checked so->used == exp_used and so->mask < (1 << 23). */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SetScanStep(PyValueBorrow set_val, Py_ssize_t pos, Py_ssize_t exp_used,
                   PyValue *next)
{
    PySetObject *so = (PySetObject *)PyValue_AsKnownObjectBorrow(set_val);
    setentry *table = so->table;
    Py_ssize_t mask = so->mask;
    Py_ssize_t i = pos;
    while (i <= mask) {
        PyValue k = table[i].key;
        if (!PyValue_IsNull(k) && table[i].hash != -1) {
            *next = PyValue_TagIndex((exp_used << 24) | (i + 1));
            return (_PyStatusValue){1, PyValue_DUP(k)};
        }
        i++;
    }
    return (_PyStatusValue){0, PyValue_None};
}

/* Cold path for ForIter.Set when mask grows past 2^23 mid-iteration with
 * unchanged used count: allocates a real set_iterator and steps it. */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SetMaterializeIter(PyValueBorrow set_val, Py_ssize_t pos,
                          Py_ssize_t exp_used, PyValue *out_iter)
{
    PyObject *so = PyValue_AsKnownObjectBorrow(set_val);
    PySetObject *s = (PySetObject *)so;
    if (s->used != exp_used) {
        PyErr_SetString(PyExc_RuntimeError,
                        "Set changed size during iteration");
        return (_PyStatusValue){-1, PyValue_NULL};
    }
    PyObject *it = PySet_Type.tp_iter(so);
    if (it == NULL) {
        return (_PyStatusValue){-1, PyValue_NULL};
    }
    /* Match _PySetIterObject layout (Objects/setobject.c:setiterobject) by
     * stepping through _PySet_NextValue if pos > 0, or simply scanning via
     * _PySet_NextValue when mask >= 2^23. */
    Py_ssize_t i = pos;
    PyValue key = PyValue_NULL;
    Py_hash_t hash = 0;
    if (!_PySet_NextValue(s, &i, &key, &hash)) {
        Py_DECREF(it);
        return (_PyStatusValue){0, PyValue_None};
    }
    /* Advance the newly created iterator to index i and compute accurate
     * remaining item count for __length_hint__ / __reduce__. */
    _PySetIterObject *si = (_PySetIterObject *)it;
    Py_ssize_t remaining = 0;
    if (i <= (s->mask + 1) / 2) {
        Py_ssize_t yielded = 0;
        for (Py_ssize_t j = 0; j < i; j++) {
            PyValue k = s->table[j].key;
            if (!PyValue_IsNull(k) &&
                !(PyValue_IsObject(k) &&
                  PyValue_AsKnownObjectBorrow(k) == _PySet_Dummy))
            {
                yielded++;
            }
        }
        remaining = exp_used - yielded;
    }
    else {
        for (Py_ssize_t j = i; j <= s->mask; j++) {
            PyValue k = s->table[j].key;
            if (!PyValue_IsNull(k) &&
                !(PyValue_IsObject(k) &&
                  PyValue_AsKnownObjectBorrow(k) == _PySet_Dummy))
            {
                remaining++;
            }
        }
    }
    si->si_used = exp_used;
    si->si_pos = i;
    si->len = remaining >= 0 ? remaining : 0;
    *out_iter = PyValue_FromNonNumberSteal(it);
    return (_PyStatusValue){1, key};
}

/* One step: 1 an item (its cursor in *next), 0 the end, -1 raised */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_ForIterStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   PyValueBorrow iter, PyValueBorrow cursor, PyValue *next)
{
    if (!PyValue_IsNull(cursor) && !PyValue_IsTaggedIndex(cursor) &&
        PyValue_IsObject(cursor))
    {
        /* Materialized dict/set iterator held in pair.cursor after mid-loop
         * mutation during Generic/Observed stepping. */
        PyObject *mat = PyValue_AsKnownObjectBorrow(cursor);
        _PyStatusValue step = _PyValue_IterStep(mat);
        if (step.status == PYGEN_NEXT) {
            *next = PyValue_DUP(cursor);
            return (_PyStatusValue){1, step.value};
        }
        if (step.status == PYGEN_RETURN) {
            return (_PyStatusValue){0, PyValue_IsNull(step.value) ? PyValue_None
                                                                  : step.value};
        }
        return (_PyStatusValue){-1, PyValue_NULL};
    }
    if (PyValue_IsTaggedIndex(cursor) && PyValue_IsObject(iter)) {
        PyObject *it_o = PyValue_AsKnownObjectBorrow(iter);
        PyTypeObject *tp = Py_TYPE(it_o);
        if (tp == &PyDict_Type || tp == &PyDictItems_Type ||
            tp == &PyDictValues_Type)
        {
            Py_ssize_t raw = PyValue_UntagIndex(cursor);
            Py_ssize_t pos = raw & 0xFFFFFF;
            Py_ssize_t exp_used = raw >> 24;
            PyDictObject *d = (tp == &PyDict_Type)
                ? (PyDictObject *)it_o
                : ((_PyDictViewObject *)it_o)->dv_dict;
            uint32_t kind = (tp == &PyDict_Type) ? ROP_DICTITERKIND_KEY
                : (tp == &PyDictItems_Type) ? ROP_DICTITERKIND_ITEM
                                            : ROP_DICTITERKIND_VALUE;
            return rop_dict_packed_step_generic(d, pos, exp_used, kind, next);
        }
        if (tp == &PySet_Type || tp == &PyFrozenSet_Type) {
            Py_ssize_t raw = PyValue_UntagIndex(cursor);
            Py_ssize_t pos = raw & 0xFFFFFF;
            Py_ssize_t exp_used = raw >> 24;
            PySetObject *so = (PySetObject *)it_o;
            if (so->used != exp_used) {
                PyErr_SetString(PyExc_RuntimeError,
                                "Set changed size during iteration");
                return (_PyStatusValue){-1, PyValue_NULL};
            }
            if (so->mask >= ((Py_ssize_t)1 << 23)) {
                return _PyRop_SetMaterializeIter(iter, pos, exp_used, next);
            }
            return _PyRop_SetScanStep(iter, pos, exp_used, next);
        }
    }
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
    for (Py_ssize_t i = 0; i < n; i++) {
        assert(PyValue_IsObject(vals[i]));
        objects[i] = PyValue_AsKnownObjectBorrow(vals[i]);
    }
    objects[n] = NULL;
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

/* ---- Generic C Buffer Protocol 1D/2D typed scalar indexing helpers ---- */

static int
rop_parse_buffer_format_prefixed(const char *fmt, Py_ssize_t itemsize,
                                 int allow_std_prefix)
{
    char c = fmt[0];
    int native_size = 1;
    if (c == '@') {
        c = fmt[1];
        if (c == '\0' || fmt[2] != '\0') {
            return _Py_BUF_FMT_UNSUPPORTED;
        }
    }
    else if (allow_std_prefix &&
             (c == '='
#ifndef WORDS_BIGENDIAN
              || c == '<'
#else
              || c == '>'
#endif
              ))
    {
        native_size = 0;
        c = fmt[1];
        if (c == '\0' || fmt[2] != '\0') {
            return _Py_BUF_FMT_UNSUPPORTED;
        }
    }
    else {
        return _Py_BUF_FMT_UNSUPPORTED;
    }
    switch (c) {
        case 'd': {
            Py_ssize_t expected = native_size ? (Py_ssize_t)sizeof(double) : 8;
            return (itemsize == expected && expected == (Py_ssize_t)sizeof(double))
                ? _Py_BUF_FMT_F64 : _Py_BUF_FMT_UNSUPPORTED;
        }
        case 'f': {
            Py_ssize_t expected = native_size ? (Py_ssize_t)sizeof(float) : 4;
            return (itemsize == expected && expected == (Py_ssize_t)sizeof(float))
                ? _Py_BUF_FMT_F32 : _Py_BUF_FMT_UNSUPPORTED;
        }
        case 'q': {
            Py_ssize_t expected = native_size ? (Py_ssize_t)sizeof(long long) : 8;
            return (itemsize == expected && expected == 8)
                ? _Py_BUF_FMT_I64 : _Py_BUF_FMT_UNSUPPORTED;
        }
        case 'l': {
            Py_ssize_t expected = native_size ? (Py_ssize_t)sizeof(long) : 4;
            if (itemsize != expected) {
                return _Py_BUF_FMT_UNSUPPORTED;
            }
            return expected == 8 ? _Py_BUF_FMT_I64 :
                   expected == 4 ? _Py_BUF_FMT_I32 : _Py_BUF_FMT_UNSUPPORTED;
        }
        case 'i': {
            Py_ssize_t expected = native_size ? (Py_ssize_t)sizeof(int) : 4;
            return (itemsize == expected && expected == 4)
                ? _Py_BUF_FMT_I32 : _Py_BUF_FMT_UNSUPPORTED;
        }
        case 'h': {
            Py_ssize_t expected = native_size ? (Py_ssize_t)sizeof(short) : 2;
            return (itemsize == expected && expected == 2)
                ? _Py_BUF_FMT_I16 : _Py_BUF_FMT_UNSUPPORTED;
        }
        case 'b':
            return itemsize == 1 ? _Py_BUF_FMT_I8 : _Py_BUF_FMT_UNSUPPORTED;
        case 'B':
            return itemsize == 1 ? _Py_BUF_FMT_U8 : _Py_BUF_FMT_UNSUPPORTED;
        case 'H': {
            Py_ssize_t expected = native_size ? (Py_ssize_t)sizeof(unsigned short) : 2;
            return (itemsize == expected && expected == 2)
                ? _Py_BUF_FMT_U16 : _Py_BUF_FMT_UNSUPPORTED;
        }
        case 'I': {
            Py_ssize_t expected = native_size ? (Py_ssize_t)sizeof(unsigned int) : 4;
            return (itemsize == expected && expected == 4)
                ? _Py_BUF_FMT_U32 : _Py_BUF_FMT_UNSUPPORTED;
        }
        case 'L': {
            Py_ssize_t expected = native_size ? (Py_ssize_t)sizeof(unsigned long) : 4;
            if (itemsize != expected) {
                return _Py_BUF_FMT_UNSUPPORTED;
            }
            return expected == 8 ? _Py_BUF_FMT_U64 :
                   expected == 4 ? _Py_BUF_FMT_U32 : _Py_BUF_FMT_UNSUPPORTED;
        }
        case 'Q': {
            Py_ssize_t expected = native_size ? (Py_ssize_t)sizeof(unsigned long long) : 8;
            return (itemsize == expected && expected == 8)
                ? _Py_BUF_FMT_U64 : _Py_BUF_FMT_UNSUPPORTED;
        }
        default:
            return _Py_BUF_FMT_UNSUPPORTED;
    }
}

static inline Py_ALWAYS_INLINE int
rop_parse_buffer_format(const char *fmt, Py_ssize_t itemsize,
                        int allow_std_prefix)
{
    if (fmt == NULL) {
        return itemsize == 1 ? _Py_BUF_FMT_U8 : _Py_BUF_FMT_UNSUPPORTED;
    }
    char c = fmt[0];
    if (c == '\0') {
        return _Py_BUF_FMT_UNSUPPORTED;
    }
    /* Fast path for unprefixed 1-char native formats ("d", "i", "B", ...). */
    if (fmt[1] == '\0') {
        switch (c) {
            case 'd':
                return itemsize == (Py_ssize_t)sizeof(double)
                    ? _Py_BUF_FMT_F64 : _Py_BUF_FMT_UNSUPPORTED;
            case 'f':
                return itemsize == (Py_ssize_t)sizeof(float)
                    ? _Py_BUF_FMT_F32 : _Py_BUF_FMT_UNSUPPORTED;
            case 'q':
                return (itemsize == (Py_ssize_t)sizeof(long long) &&
                        sizeof(long long) == 8)
                    ? _Py_BUF_FMT_I64 : _Py_BUF_FMT_UNSUPPORTED;
            case 'l':
                if (itemsize != (Py_ssize_t)sizeof(long)) {
                    return _Py_BUF_FMT_UNSUPPORTED;
                }
                return sizeof(long) == 8 ? _Py_BUF_FMT_I64 :
                       sizeof(long) == 4 ? _Py_BUF_FMT_I32 : _Py_BUF_FMT_UNSUPPORTED;
            case 'i':
                return (itemsize == (Py_ssize_t)sizeof(int) && sizeof(int) == 4)
                    ? _Py_BUF_FMT_I32 : _Py_BUF_FMT_UNSUPPORTED;
            case 'h':
                return (itemsize == (Py_ssize_t)sizeof(short) && sizeof(short) == 2)
                    ? _Py_BUF_FMT_I16 : _Py_BUF_FMT_UNSUPPORTED;
            case 'b':
                return itemsize == 1 ? _Py_BUF_FMT_I8 : _Py_BUF_FMT_UNSUPPORTED;
            case 'B':
                return itemsize == 1 ? _Py_BUF_FMT_U8 : _Py_BUF_FMT_UNSUPPORTED;
            case 'H':
                return (itemsize == (Py_ssize_t)sizeof(unsigned short) &&
                        sizeof(unsigned short) == 2)
                    ? _Py_BUF_FMT_U16 : _Py_BUF_FMT_UNSUPPORTED;
            case 'I':
                return (itemsize == (Py_ssize_t)sizeof(unsigned int) &&
                        sizeof(unsigned int) == 4)
                    ? _Py_BUF_FMT_U32 : _Py_BUF_FMT_UNSUPPORTED;
            case 'L':
                if (itemsize != (Py_ssize_t)sizeof(unsigned long)) {
                    return _Py_BUF_FMT_UNSUPPORTED;
                }
                return sizeof(unsigned long) == 8 ? _Py_BUF_FMT_U64 :
                       sizeof(unsigned long) == 4 ? _Py_BUF_FMT_U32 : _Py_BUF_FMT_UNSUPPORTED;
            case 'Q':
                return (itemsize == (Py_ssize_t)sizeof(unsigned long long) &&
                        sizeof(unsigned long long) == 8)
                    ? _Py_BUF_FMT_U64 : _Py_BUF_FMT_UNSUPPORTED;
            default:
                return _Py_BUF_FMT_UNSUPPORTED;
        }
    }
    return rop_parse_buffer_format_prefixed(fmt, itemsize, allow_std_prefix);
}

static int
rop_buffer_store_scalar(void *dst, int fmt_code, PyValueBorrow val)
{
    switch (fmt_code) {
        case _Py_BUF_FMT_F64: {
            double d;
            if (PyValue_IsInlineFloat(val)) {
                d = PyValue_InlineFloat(val);
            }
            else if (PyValue_IsInlineInt(val)) {
                d = (double)PyValue_InlineInt64(val);
            }
            else if (PyValue_IsObject(val)) {
                PyObject *vo = PyValue_AsKnownObjectBorrow(val);
                if (PyFloat_CheckExact(vo)) {
                    d = PyFloat_AS_DOUBLE(vo);
                }
                else {
                    return 0;
                }
            }
            else {
                return 0;
            }
            memcpy(dst, &d, sizeof(double));
            return 1;
        }
        case _Py_BUF_FMT_F32: {
            double d;
            if (PyValue_IsInlineFloat(val)) {
                d = PyValue_InlineFloat(val);
            }
            else if (PyValue_IsInlineInt(val)) {
                d = (double)PyValue_InlineInt64(val);
            }
            else if (PyValue_IsObject(val)) {
                PyObject *vo = PyValue_AsKnownObjectBorrow(val);
                if (PyFloat_CheckExact(vo)) {
                    d = PyFloat_AS_DOUBLE(vo);
                }
                else {
                    return 0;
                }
            }
            else {
                return 0;
            }
            float f = (float)d;
            /* Match PyFloat_Pack4: finite double overflowing float32 must
             * fall back to raise OverflowError; NaN falls back to preserve
             * sNaN/qNaN payload semantics. */
            if ((isinf(f) && !isinf(d)) || isnan(d)) {
                return 0;
            }
            memcpy(dst, &f, sizeof(float));
            return 1;
        }
        case _Py_BUF_FMT_I64: {
            if (!PyValue_IsInlineInt(val)) {
                return 0;
            }
            int64_t iv = PyValue_InlineInt64(val);
            memcpy(dst, &iv, sizeof(int64_t));
            return 1;
        }
        case _Py_BUF_FMT_I32: {
            if (!PyValue_IsInlineInt(val)) {
                return 0;
            }
            int64_t iv = PyValue_InlineInt64(val);
            if (iv < INT32_MIN || iv > INT32_MAX) {
                return 0;
            }
            int32_t v32 = (int32_t)iv;
            memcpy(dst, &v32, sizeof(int32_t));
            return 1;
        }
        case _Py_BUF_FMT_I16: {
            if (!PyValue_IsInlineInt(val)) {
                return 0;
            }
            int64_t iv = PyValue_InlineInt64(val);
            if (iv < INT16_MIN || iv > INT16_MAX) {
                return 0;
            }
            int16_t v16 = (int16_t)iv;
            memcpy(dst, &v16, sizeof(int16_t));
            return 1;
        }
        case _Py_BUF_FMT_I8: {
            if (!PyValue_IsInlineInt(val)) {
                return 0;
            }
            int64_t iv = PyValue_InlineInt64(val);
            if (iv < INT8_MIN || iv > INT8_MAX) {
                return 0;
            }
            int8_t v8 = (int8_t)iv;
            memcpy(dst, &v8, sizeof(int8_t));
            return 1;
        }
        case _Py_BUF_FMT_U8: {
            if (!PyValue_IsInlineInt(val)) {
                return 0;
            }
            int64_t iv = PyValue_InlineInt64(val);
            if ((uint64_t)iv > 255u) {
                return 0;
            }
            uint8_t u8 = (uint8_t)iv;
            memcpy(dst, &u8, sizeof(uint8_t));
            return 1;
        }
        case _Py_BUF_FMT_U16: {
            if (!PyValue_IsInlineInt(val)) {
                return 0;
            }
            int64_t iv = PyValue_InlineInt64(val);
            if ((uint64_t)iv > UINT16_MAX) {
                return 0;
            }
            uint16_t u16 = (uint16_t)iv;
            memcpy(dst, &u16, sizeof(uint16_t));
            return 1;
        }
        case _Py_BUF_FMT_U32: {
            if (!PyValue_IsInlineInt(val)) {
                return 0;
            }
            int64_t iv = PyValue_InlineInt64(val);
            if ((uint64_t)iv > UINT32_MAX) {
                return 0;
            }
            uint32_t u32 = (uint32_t)iv;
            memcpy(dst, &u32, sizeof(uint32_t));
            return 1;
        }
        case _Py_BUF_FMT_U64: {
            if (!PyValue_IsInlineInt(val)) {
                return 0;
            }
            int64_t iv = PyValue_InlineInt64(val);
            if (iv < 0) {
                return 0;
            }
            uint64_t u64 = (uint64_t)iv;
            memcpy(dst, &u64, sizeof(uint64_t));
            return 1;
        }
        default:
            return 0;
    }
}

/* Acquire a Py_buffer ONLY from a pure-C buffer exporter (rejecting PEP 688
 * Python __buffer__ / __release_buffer__ slots before invoking bf_getbuffer).
 * Safe to call from non-reentrant, no-runs_python JIT/ROP fast paths.
 * Returns 0 on success, -1 on fallback (clearing negotiation errors cleanly). */
static inline Py_ALWAYS_INLINE int
rop_get_pure_c_buffer(PyObject *obj, Py_buffer *view, int flags)
{
    PyTypeObject *tp = Py_TYPE(obj);
    if (!_PyBuffer_IsPureC(tp)) {
        return -1;
    }
    if (tp->tp_as_buffer->bf_getbuffer(obj, view, flags) < 0) {
        if (PyErr_Occurred()) {
            PyErr_Clear();
        }
        return -1;
    }
    return 0;
}

/* Value-native C Buffer Protocol 1D store.
 * Returns true on success, false on fallback (never raises). */
PYJIT_EXTERN(bool)
_PyRop_BufferSet1D(PyValueBorrow self, PyValueBorrow idx, PyValueBorrow val)
{
    if (!PyValue_IsObject(self) || !PyValue_IsInlineInt(idx)) {
        return false;
    }
    PyObject *obj = PyValue_AsKnownObjectBorrow(self);
    Py_buffer view;
    if (rop_get_pure_c_buffer(
            obj, &view, PyBUF_STRIDES | PyBUF_FORMAT | PyBUF_WRITABLE) < 0)
    {
        return false;
    }
    int ok = 0;
    if (view.ndim == 1 && view.suboffsets == NULL && !view.readonly &&
        view.shape != NULL && view.strides != NULL)
    {
        Py_ssize_t i = (Py_ssize_t)PyValue_InlineInt64(idx);
        Py_ssize_t n0 = view.shape[0];
        if (i < 0) {
            i += n0;
        }
        if ((size_t)i < (size_t)n0) {
            int fmt = rop_parse_buffer_format(view.format, view.itemsize,
                                              !PyMemoryView_Check(obj));
            if (fmt != _Py_BUF_FMT_UNSUPPORTED) {
                char *dst = (char *)view.buf + i * view.strides[0];
                ok = rop_buffer_store_scalar(dst, fmt, val);
            }
        }
    }
    PyBuffer_Release(&view);
    return ok != 0;
}

/* Value-native C Buffer Protocol 2D store.
 * Returns true on success, false on fallback (never raises). */
PYJIT_EXTERN(bool)
_PyRop_BufferSet2D(PyValueBorrow self, PyValueBorrow i0, PyValueBorrow i1,
                   PyValueBorrow val)
{
    if (!PyValue_IsObject(self) ||
        !PyValue_IsInlineInt(i0) || !PyValue_IsInlineInt(i1))
    {
        return false;
    }
    PyObject *obj = PyValue_AsKnownObjectBorrow(self);
    Py_buffer view;
    if (rop_get_pure_c_buffer(
            obj, &view, PyBUF_STRIDES | PyBUF_FORMAT | PyBUF_WRITABLE) < 0)
    {
        return false;
    }
    int ok = 0;
    if (view.ndim == 2 && view.suboffsets == NULL && !view.readonly &&
        view.shape != NULL && view.strides != NULL)
    {
        Py_ssize_t i = (Py_ssize_t)PyValue_InlineInt64(i0);
        Py_ssize_t j = (Py_ssize_t)PyValue_InlineInt64(i1);
        Py_ssize_t n0 = view.shape[0];
        Py_ssize_t n1 = view.shape[1];
        if (i < 0) {
            i += n0;
        }
        if (j < 0) {
            j += n1;
        }
        if ((size_t)i < (size_t)n0 && (size_t)j < (size_t)n1) {
            int fmt = rop_parse_buffer_format(view.format, view.itemsize,
                                              !PyMemoryView_Check(obj));
            if (fmt != _Py_BUF_FMT_UNSUPPORTED) {
                char *dst = (char *)view.buf +
                            i * view.strides[0] + j * view.strides[1];
                ok = rop_buffer_store_scalar(dst, fmt, val);
            }
        }
    }
    PyBuffer_Release(&view);
    return ok != 0;
}

/* Value-native C Buffer Protocol 1D scalar load for types whose __getitem__
 * returns exact Python int/float (e.g. array.array). Returns
 * PyValue_NotImplemented on fallback (never raises). */
PYJIT_EXTERN(PyValue)
_PyRop_BufferGet1D(PyValueBorrow self, PyValueBorrow idx)
{
    if (!PyValue_IsObject(self) || !PyValue_IsInlineInt(idx)) {
        return PyValue_NotImplemented;
    }
    PyObject *obj = PyValue_AsKnownObjectBorrow(self);
    Py_buffer view;
    if (rop_get_pure_c_buffer(obj, &view, PyBUF_STRIDES | PyBUF_FORMAT) < 0) {
        return PyValue_NotImplemented;
    }
    PyValue res = PyValue_NotImplemented;
    if (view.ndim == 1 && view.suboffsets == NULL &&
        view.shape != NULL && view.strides != NULL)
    {
        Py_ssize_t i = (Py_ssize_t)PyValue_InlineInt64(idx);
        Py_ssize_t n0 = view.shape[0];
        if (i < 0) {
            i += n0;
        }
        if ((size_t)i < (size_t)n0) {
            int fmt = rop_parse_buffer_format(view.format, view.itemsize,
                                              !PyMemoryView_Check(obj));
            const char *src = (const char *)view.buf + i * view.strides[0];
            switch (fmt) {
                case _Py_BUF_FMT_F64: {
                    double d;
                    memcpy(&d, src, sizeof(double));
                    if (!isnan(d)) {
                        res = PyValue_FromDouble(d);
                    }
                    break;
                }
                case _Py_BUF_FMT_F32: {
                    float f;
                    memcpy(&f, src, sizeof(float));
                    double d = (double)f;
                    if (!isnan(d)) {
                        res = PyValue_FromDouble(d);
                    }
                    break;
                }
                case _Py_BUF_FMT_I64: {
                    int64_t iv;
                    memcpy(&iv, src, sizeof(int64_t));
                    if (_PyValue_IntFitsInline(iv)) {
                        res = PyValue_FromInlineInt(iv);
                    }
                    break;
                }
                case _Py_BUF_FMT_I32: {
                    int32_t v32;
                    memcpy(&v32, src, sizeof(int32_t));
                    res = PyValue_FromInlineInt((int64_t)v32);
                    break;
                }
                case _Py_BUF_FMT_I16: {
                    int16_t v16;
                    memcpy(&v16, src, sizeof(int16_t));
                    res = PyValue_FromInlineInt((int64_t)v16);
                    break;
                }
                case _Py_BUF_FMT_I8: {
                    int8_t v8;
                    memcpy(&v8, src, sizeof(int8_t));
                    res = PyValue_FromInlineInt((int64_t)v8);
                    break;
                }
                case _Py_BUF_FMT_U8: {
                    uint8_t u8;
                    memcpy(&u8, src, sizeof(uint8_t));
                    res = PyValue_FromInlineInt((int64_t)u8);
                    break;
                }
                case _Py_BUF_FMT_U16: {
                    uint16_t u16;
                    memcpy(&u16, src, sizeof(uint16_t));
                    res = PyValue_FromInlineInt((int64_t)u16);
                    break;
                }
                case _Py_BUF_FMT_U32: {
                    uint32_t u32;
                    memcpy(&u32, src, sizeof(uint32_t));
                    res = PyValue_FromInlineInt((int64_t)u32);
                    break;
                }
                default:
                    break;
            }
        }
    }
    PyBuffer_Release(&view);
    return res;
}

#ifndef Py_GIL_DISABLED
_PyBufferLeaseView _PyRop_ActiveBufferLease;

/* Acquire a short-lived 2D writable Py_buffer lease for a pure non-reentrant
 * JIT-M store window (zero Python calls or object closes inside the window,
 * guaranteed released on every exit edge). Returns true on success, false on
 * fallback (never raises). */
PYJIT_EXTERN(bool)
_PyRop_BufferLeaseAcquire2D(PyValueBorrow self)
{
    if (_PyRop_ActiveBufferLease.active) {
        return false;
    }
    if (!PyValue_IsObject(self)) {
        return false;
    }
    PyObject *obj = PyValue_AsKnownObjectBorrow(self);
    _PyBufferLeaseView *L = &_PyRop_ActiveBufferLease;
    if (rop_get_pure_c_buffer(
            obj, &L->view, PyBUF_STRIDES | PyBUF_FORMAT | PyBUF_WRITABLE) < 0)
    {
        return false;
    }
    if (L->view.ndim != 2 || L->view.suboffsets != NULL || L->view.readonly ||
        L->view.shape == NULL || L->view.strides == NULL)
    {
        PyBuffer_Release(&L->view);
        return false;
    }
    int fmt = rop_parse_buffer_format(L->view.format, L->view.itemsize,
                                      !PyMemoryView_Check(obj));
    if (fmt != _Py_BUF_FMT_F64 && fmt != _Py_BUF_FMT_I64 &&
        fmt != _Py_BUF_FMT_I32 && fmt != _Py_BUF_FMT_U8)
    {
        PyBuffer_Release(&L->view);
        return false;
    }
    L->buf = L->view.buf;
    L->shape0 = L->view.shape[0];
    L->shape1 = L->view.shape[1];
    L->stride0 = L->view.strides[0];
    L->stride1 = L->view.strides[1];
    L->fmt_code = fmt;
    L->active = 1;
    return true;
}

PYJIT_EXTERN(void)
_PyRop_BufferLeaseRelease(void)
{
    assert(_PyRop_ActiveBufferLease.active);
    _PyRop_ActiveBufferLease.active = 0;
    PyBuffer_Release(&_PyRop_ActiveBufferLease.view);
}
#else
PYJIT_EXTERN(bool)
_PyRop_BufferLeaseAcquire2D(PyValueBorrow self)
{
    (void)self;
    return false;
}

PYJIT_EXTERN(void)
_PyRop_BufferLeaseRelease(void)
{
}
#endif

/* ---- Canonical PYJIT_EXTERN value, ops, and row definitions ---- */

PYJIT_EXTERN(bool)
(PyValue_IsNone)(PyValueBorrow ref)
{
    return _PyValue_IsNone_inline(ref);
}

PYJIT_EXTERN(PyValueBorrow)
(PyValue_FromObjectBorrow)(PyObject *obj)
{
    return _PyValue_FromObjectBorrow_inline(obj);
}

PYJIT_EXTERN(PyValue)
(PyValue_FromDouble)(double value)
{
    return _PyValue_FromDouble_inline(value);
}

PYJIT_EXTERN(bool)
(_PyDict_HintedValuePresent)(const PyDictObject *d,
                             const PyDictUnicodeEntry *e, uint32_t i)
{
    return _PyDict_HintedValuePresent_inline(d, e, i);
}

PYJIT_EXTERN(PyValue)
_PyRop_Subscript(PyValueBorrow container, PyValueBorrow key)
{
    return _PyEval_value_subscript(container, key);
}

PYJIT_EXTERN(int)
_PyRop_SetItem(PyValueBorrow container, PyValueBorrow key, PyValueBorrow value)
{
    return _PyValue_SetItem(container, key, value);
}

PYJIT_EXTERN(int)
_PyRop_DelItem(PyValueBorrow container, PyValueBorrow key)
{
    return _PyValue_DelItem(container, key);
}

PYJIT_EXTERN(PyValue)
_PyRop_BinarySlice(PyValueBorrow container, PyValueBorrow start, PyValueBorrow stop)
{
    return (_PyEval_BinarySlice)(container, start, stop);
}

PYJIT_EXTERN(int)
_PyRop_StoreSlice(PyValueBorrow container, PyValueBorrow start, PyValueBorrow stop,
                  PyValueBorrow value)
{
    return (_PyEval_StoreSlice)(value, container, start, stop);
}

PYJIT_EXTERN(PyValueBorrow)
_PyRop_UnicodeAsciiChar(PyValueBorrow v, PyValueBorrow k)
{
    PyObject *str = _PyValue_AsKnownObjectBorrowPointer(v);
    Py_ssize_t idx = PyValue_InlineInt64(k);
    if (idx < 0) {
        idx += PyUnicode_GET_LENGTH(str);
    }
    const PyASCIIObject *ascii = (const PyASCIIObject *)str;
    Py_UCS4 c;
    if (PyUnicode_IS_COMPACT_ASCII(str)) {
        c = ((const uint8_t *)(ascii + 1))[idx];
    }
    else {
        c = PyUnicode_READ_CHAR(str, idx);
        if (Py_ARRAY_LENGTH(_Py_SINGLETON(strings).ascii) <= c) {
            return PyValue_Borrow(PyValue_NULL);
        }
    }
    return _PyValue_FromImmortalNonNumberBorrow(
        (PyObject *)&_Py_SINGLETON(strings).ascii[c]);
}

PYJIT_EXTERN(bool)
_PyRop_DictSubscriptSlot(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)) {
        return false;
    }
    PyTypeObject *tp = Py_TYPE(PyValue_AsKnownObjectBorrow(v));
    return tp->tp_as_mapping != NULL
        && tp->tp_as_mapping->mp_subscript == _PyDict_Subscript;
}

PYJIT_EXTERN(bool)
_PyRop_DictAssignSlot(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)) {
        return false;
    }
    PyTypeObject *tp = Py_TYPE(PyValue_AsKnownObjectBorrow(v));
    return tp->tp_as_mapping != NULL
        && tp->tp_as_mapping->mp_ass_subscript == _PyDict_StoreSubscript;
}

PYJIT_EXTERN(bool)
_PyRop_DictFirstProbe(PyValueBorrow v, PyValueBorrow k, PyValueBorrow *out)
{
    PyValueBorrow hit = _PyDict_TryGetFastBorrow(v, k);
    if (PyValue_IsNull(hit)) {
        return false;
    }
    *out = hit;
    return true;
}

PYJIT_EXTERN(PyValue)
_PyRop_ListSlice(PyValueBorrow v, PyValueBorrow s)
{
    PyObject *res = _PyList_SliceSubscript(PyValue_AsKnownObjectBorrow(v),
                                           PyValue_AsKnownObjectBorrow(s));
    return res == NULL ? PyValue_NULL : PyValue_FromNonNumberSteal(res);
}

PYJIT_EXTERN(int)
_PyRop_DictStore(PyValueBorrow v, PyValueBorrow k, PyValueBorrow x)
{
    return _PyDict_SetValue((PyDictObject *)PyValue_AsKnownObjectBorrow(v), k, x);
}

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyRop_PushGetItem(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   PyValue container, PyValue sub)
{
    PyFunctionObject *getitem = _PyRop_CachedGetItem(PyValue_Borrow(container));
    assert(getitem != NULL);
    _PyInterpreterFrame *pushed = _PyFrame_PushUnchecked(
        tstate, PyValue_DUP(PyValue_FromObjectBorrow((PyObject *)getitem)), frame);
    pushed->slots[0] = container;
    pushed->slots[1] = sub;
    return pushed;
}

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyRop_PushBinary(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  const _PyFbBinary *fb, PyValueBorrow lhs, PyValueBorrow rhs)
{
    PyObject *func = (PyObject *)fb->method;
    assert(func != NULL);
    _PyInterpreterFrame *pushed = _PyFrame_PushUnchecked(
        tstate, PyValue_DUP(PyValue_FromObjectBorrow(func)), frame);
    pushed->slots[0] = PyValue_DUP(lhs);
    pushed->slots[1] = PyValue_DUP(rhs);
    return pushed;
}

PYJIT_EXTERN(void)
_PyRop_SetAttrErrorContext(PyValueBorrow owner, PyObject *name)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(owner);
    Py_INCREF(o);
    _PyObject_SetAttributeErrorContext(o, name);
    Py_DECREF(o);
}

static inline _PyBinarySavedOperands *
binary_saved_data(_PyThreadStateImpl *impl)
{
    return impl->binary_saved.heap_entries != NULL
        ? impl->binary_saved.heap_entries
        : impl->binary_saved.inline_entries;
}

static inline void
binary_saved_maybe_shrink(_PyThreadStateImpl *impl)
{
    if (impl->binary_saved.count == 0 &&
        impl->binary_saved.heap_entries != NULL)
    {
        PyMem_RawFree(impl->binary_saved.heap_entries);
        impl->binary_saved.heap_entries = NULL;
        impl->binary_saved.cap = 0;
    }
}

static bool
binary_saved_pop(_PyThreadStateImpl *impl, _PyInterpreterFrame *frame,
                 _PyBinarySavedOperands *out)
{
    int n = impl->binary_saved.count;
    if (n == 0) {
        return false;
    }
    _PyBinarySavedOperands *entries = binary_saved_data(impl);
    for (int i = n - 1; i >= 0; i--) {
        if (entries[i].frame == frame) {
            *out = entries[i];
            int tail = n - 1 - i;
            if (tail > 0) {
                memmove(&entries[i], &entries[i + 1],
                        (size_t)tail * sizeof(_PyBinarySavedOperands));
            }
            impl->binary_saved.count = n - 1;
            binary_saved_maybe_shrink(impl);
            return true;
        }
    }
    return false;
}

PYJIT_EXTERN(bool)
_PyRop_BinarySavedReady(PyThreadState *tstate, _PyInstr *site)
{
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*site);
    if ((word & (IR_F_LOCAL_B | IR_F_LOCAL_C)) == 0) {
        return true;
    }
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    int cap = impl->binary_saved.heap_entries != NULL
        ? impl->binary_saved.cap
        : _Py_BINARY_SAVED_INLINE_CAP;
    return impl->binary_saved.count < cap;
}

PYJIT_EXTERN(void)
_PyRop_SaveBinaryOperands(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          _PyInstr *site, PyValueBorrow lhs, PyValueBorrow rhs)
{
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*site);
    if ((word & (IR_F_LOCAL_B | IR_F_LOCAL_C)) == 0) {
        return;
    }
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    int cap = impl->binary_saved.heap_entries != NULL
        ? impl->binary_saved.cap
        : _Py_BINARY_SAVED_INLINE_CAP;
    if (impl->binary_saved.count == cap) {
        int new_cap = cap <= INT_MAX / 2 ? cap * 2 : 0;
        _PyBinarySavedOperands *grown = NULL;
        if (new_cap > cap &&
            (size_t)new_cap <= SIZE_MAX / sizeof(_PyBinarySavedOperands))
        {
            if (impl->binary_saved.heap_entries == NULL) {
                grown = PyMem_RawMalloc(
                    (size_t)new_cap * sizeof(_PyBinarySavedOperands));
                if (grown != NULL) {
                    memcpy(grown, impl->binary_saved.inline_entries,
                           (size_t)impl->binary_saved.count *
                               sizeof(_PyBinarySavedOperands));
                }
            }
            else {
                grown = PyMem_RawRealloc(
                    impl->binary_saved.heap_entries,
                    (size_t)new_cap * sizeof(_PyBinarySavedOperands));
            }
        }
        if (grown == NULL) {
            return;
        }
        impl->binary_saved.heap_entries = grown;
        impl->binary_saved.cap = new_cap;
    }
    _PyBinarySavedOperands *entries = binary_saved_data(impl);
    entries[impl->binary_saved.count++] = (_PyBinarySavedOperands){
        .frame = frame,
        .lhs = PyValue_DUP(lhs),
        .rhs = PyValue_DUP(rhs),
    };
}

PYJIT_EXTERN(void)
_PyRop_DropBinaryOperands(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    _PyBinarySavedOperands saved;
    if (!binary_saved_pop(impl, frame, &saved)) {
        return;
    }
    PyValue_XCLOSE(saved.rhs);
    PyValue_XCLOSE(saved.lhs);
}

PYJIT_EXTERN(PyValue)
_PyRop_BinaryAfterFirstSaved(PyThreadState *tstate, _PyInterpreterFrame *frame,
                             _PyInstr *site, uint32_t op)
{
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*site);
    if ((word & (IR_F_LOCAL_B | IR_F_LOCAL_C)) != 0) {
        _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
        _PyBinarySavedOperands saved;
        if (binary_saved_pop(impl, frame, &saved)) {
            PyValue res = _PyEval_value_binary_after_first(
                op, PyValue_Borrow(saved.lhs), PyValue_Borrow(saved.rhs));
            PyValue_XCLOSE(saved.rhs);
            PyValue_XCLOSE(saved.lhs);
            return res;
        }
    }
    PyValue *slots = _PyFrame_Slots(frame);
    return _PyEval_value_binary_after_first(
        op, PyValue_Borrow(slots[IR_B(word)]), PyValue_Borrow(slots[IR_C(word)]));
}

PYJIT_EXTERN(bool)
(_PyRop_IterByIndex)(PyValueBorrow v)
{
    return _PyRop_IterByIndex_inline(v);
}

PYJIT_EXTERN(bool)
(_PyRop_IterSelf)(PyValueBorrow v)
{
    return _PyRop_IterSelf_inline(v);
}

PYJIT_EXTERN(bool)
(_PyRop_ExactRangeIter)(PyValueBorrow v)
{
    return _PyRop_ExactRangeIter_inline(v);
}

PYJIT_EXTERN(bool)
(_PyRop_PairIdle)(const PyObject *pair)
{
    return _PyRop_PairIdle_inline(pair);
}

PYJIT_EXTERN(bool)
(_PyRop_HasIternextValue)(PyValueBorrow v)
{
    return _PyRop_HasIternextValue_inline(v);
}

PYJIT_EXTERN(bool)
(_PyRop_ExactGeneratorIter)(PyValueBorrow receiver)
{
    return _PyRop_ExactGeneratorIter_inline(receiver);
}

PYJIT_EXTERN(bool)
_PyRop_ClaimForGenerator(PyThreadState *tstate, PyValueBorrow receiver)
{
    if (IS_PEP523_HOOKED(tstate) || !_PyRop_IsObject(receiver)) {
        return false;
    }
    PyObject *object = PyValue_AsKnownObjectBorrow(receiver);
    return Py_TYPE(object) == &PyGen_Type &&
        gen_try_set_executing((PyGenObject *)object);
}

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyRop_EnterForClaimed(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValueBorrow receiver)
{
    PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(receiver);
    return _PyRop_LinkGenerator(tstate, frame, gen, PyValue_None);
}

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyRop_EnterForGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValueBorrow receiver)
{
    PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(receiver);
    if (!gen_claim(tstate, gen)) {
        return NULL;
    }
    /* Compiled ForIter.Gen dispatches directly to the generator's Resume entry
     * without passing through IR_START_FRAME(); enforce the Python recursion
     * limit here and clear the claimed generator on overflow. */
    if (Py_UNLIKELY(frame->depth >= tstate->py_recursion_limit) &&
        _Py_CheckRecursiveCallPy(tstate, frame->depth + 1))
    {
        PyObject *error = PyErr_GetRaisedException();
        gen->gi_exc_state.previous_item = tstate->exc_info;
        tstate->exc_info = &gen->gi_exc_state;
        _PyEval_FrameClearGeneratorNoDrain(tstate, &gen->gi_iframe);
        PyErr_SetRaisedException(error);
        return NULL;
    }
    _PyInterpreterFrame *child = _PyRop_EnterChain(
        tstate, _PyRop_LinkFrame(tstate, frame, gen), PyValue_Borrow(PyValue_None));
    _PyFrame_SetReturnValue(child, PyValue_None);
    return child;
}

PYJIT_EXTERN(bool)
(_PyRop_GoesBack)(_PyInstr *site, _PyInstr *target)
{
    return _PyRop_GoesBack_inline(site, target);
}

PYJIT_EXTERN(_PyRopItems)
(_PyRop_TupleSpan)(PyTupleObject *t, Py_ssize_t n)
{
    return _PyRop_TupleSpan_inline(t, n);
}

PYJIT_EXTERN(_PyRopItems)
(_PyRop_ListSpan)(PyListObject *l, Py_ssize_t n)
{
    return _PyRop_ListSpan_inline(l, n);
}

PYJIT_EXTERN(_PyRopItems)
(_PyRop_TupleItemsHeld)(PyValueBorrow v, Py_ssize_t n)
{
    return _PyRop_TupleItemsHeld_inline(v, n);
}

PYJIT_EXTERN(int)
(_PyRop_UnpackIterable)(PyValueBorrow source, Py_ssize_t n, _PyRopItems *out)
{
    return _PyRop_UnpackIterable_inline(source, n, out);
}

PYJIT_EXTERN(int)
(_PyRop_UnpackStar)(PyValueBorrow source, uint32_t shape, _PyRopItems *out)
{
    return _PyRop_UnpackStar_inline(source, shape, out);
}

PYJIT_EXTERN(int)
(_PyRop_ListCopyItems)(PyValueBorrow source, Py_ssize_t n, _PyRopItems *out)
{
    return _PyRop_ListCopyItems_inline(source, n, out);
}

PYJIT_EXTERN(PyValue)
_PyRop_LoadGlobal(_PyInterpreterFrame *frame, PyObject *name)
{
    PyValue v = PyValue_NULL;
    _PyEval_LoadGlobalValue(_PyFrame_GetGlobals(frame), _PyFrame_GetBuiltins(frame),
                            name, &v);
    return v;
}

PYJIT_EXTERN(int)
(_PyRop_AbsScaled)(int64_t a, int64_t *out)
{
    return _PyRop_AbsScaled_inline(a, out);
}

PYJIT_EXTERN(int64_t)
(_PyRop_MinScaled)(int64_t a, int64_t b)
{
    return _PyRop_MinScaled_inline(a, b);
}

PYJIT_EXTERN(int64_t)
(_PyRop_MaxScaled)(int64_t a, int64_t b)
{
    return _PyRop_MaxScaled_inline(a, b);
}

PYJIT_EXTERN(double)
(_PyRop_MinDoubles)(double x, double y)
{
    return _PyRop_MinDoubles_inline(x, y);
}

PYJIT_EXTERN(double)
(_PyRop_MaxDoubles)(double x, double y)
{
    return _PyRop_MaxDoubles_inline(x, y);
}

PYJIT_EXTERN(PyValue)
_PyRop_ConcatText(PyValueBorrow a, PyValueBorrow b)
{
    PyObject *res = PyUnicode_Concat(PyValue_AsKnownObjectBorrow(a),
                                     PyValue_AsKnownObjectBorrow(b));
    if (res == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromNonNumberSteal(res);
}

PYJIT_EXTERN(bool)
_PyRop_ExtensionApplies(const _PyFbBinary *fb, PyValueBorrow a, PyValueBorrow b)
{
    const _PyBinaryOpSpecializationDescr *d =
        _PyBinaryOp_ExtendDescr((PyObject *)fb->descr);
    return d != NULL && _PyRop_IsObject(a) && _PyRop_IsObject(b) &&
           Py_TYPE(PyValue_AsKnownObjectBorrow(a)) == d->lhs_type &&
           Py_TYPE(PyValue_AsKnownObjectBorrow(b)) == d->rhs_type;
}

PYJIT_EXTERN(PyValue)
_PyRop_RunExtension(const _PyFbBinary *fb, PyValueBorrow a, PyValueBorrow b)
{
    const _PyBinaryOpSpecializationDescr *d =
        _PyBinaryOp_ExtendDescr((PyObject *)fb->descr);
    PyObject *res = d->action(PyValue_AsKnownObjectBorrow(a),
                              PyValue_AsKnownObjectBorrow(b));
    if (res == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal(res);
}

PYJIT_EXTERN(PyValue)
_PyRop_MultiplyWide(int64_t a, int64_t b)
{
    return _PyValue_MultiplyInt64(_PyValue_UnscaleInt(a), _PyValue_UnscaleInt(b));
}

PYJIT_EXTERN(PyValue)
_PyRop_LshiftWide(int64_t a, int64_t b)
{
    int64_t x = _PyValue_UnscaleInt(a);
    int64_t y = _PyValue_UnscaleInt(b);
    assert(y >= 0 && x != 0);
    if (y < 63) {
        int64_t shifted = (int64_t)((uint64_t)x << y);
        if (Py_ARITHMETIC_RIGHT_SHIFT(int64_t, shifted, y) == x) {
            return PyValue_FromInt64(shifted);
        }
    }
    return _PyValue_LshiftInt64(x, y);
}

PYJIT_EXTERN(_PyRopCaseDouble)
_PyRop_FloatPower(double x, double y)
{
    if (!(x > 0.0 && isfinite(x) && isfinite(y))) {
        return (_PyRopCaseDouble){1, 0.0};
    }
    double z = pow(x, y);
    if (!(z == 0.0 || isnormal(z))) {
        return (_PyRopCaseDouble){1, 0.0};
    }
    return (_PyRopCaseDouble){0, z};
}

PYJIT_EXTERN(bool)
(_PyRop_OwnerIsNone)(PyValue v)
{
    return _PyRop_OwnerIsNone_inline(v);
}

PYJIT_EXTERN(bool)
(_PyRop_OwnerIsNotImplemented)(PyValue v)
{
    return _PyRop_OwnerIsNotImplemented_inline(v);
}

PYJIT_EXTERN(bool)
(_PyRop_BranchKeeps)(uint32_t mode)
{
    return _PyRop_BranchKeeps_inline(mode);
}

PYJIT_EXTERN(bool)
(_PyRop_ExactInt)(PyValueBorrow v)
{
    return _PyRop_ExactInt_inline(v);
}

PYJIT_EXTERN(bool)
(_PyRop_IntNonzero)(PyValueBorrow v)
{
    return _PyRop_IntNonzero_inline(v);
}

PYJIT_EXTERN(bool)
(_PyRop_StrNonempty)(PyValueBorrow v)
{
    return _PyRop_StrNonempty_inline(v);
}

PYJIT_EXTERN(int)
_PyRop_ValueTruth(PyValueBorrow v)
{
    return _PyValue_IsTrue(v);
}

PYJIT_EXTERN(int)
_PyRop_SlotTruth(PyValueBorrow v)
{
    return _PyValue_IsTrueSlow(v);
}

PYJIT_EXTERN(int)
_PyRop_BuiltinSizeOf(PyValueBorrow x, Py_ssize_t *out)
{
    if (!PyValue_IsObject(x)) {
        return 1;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(x);
    PyTypeObject *t = Py_TYPE(o);
    if (t == &PySet_Type || t == &PyFrozenSet_Type) {
        *out = PySet_GET_SIZE(o);
    }
    else if (t == &PyDict_Type) {
        *out = PyDict_GET_SIZE(o);
    }
    else if (t == &PyUnicode_Type) {
        *out = PyUnicode_GET_LENGTH(o);
    }
    else if (t == &PyBytes_Type) {
        *out = PyBytes_GET_SIZE(o);
    }
    else {
        return 1;
    }
    return 0;
}

PYJIT_EXTERN(bool)
_PyRop_CalleeBound(PyValueBorrow fn, const void *def)
{
    if (!PyValue_IsObject(fn)) {
        return false;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(fn);
    if (!Py_IS_TYPE(o, &PyCFunction_Type)) {
        return false;
    }
    const PyCFunctionObject *cf = (const PyCFunctionObject *)o;
    if ((const void *)cf->m_ml != def) {
        return false;
    }
    PyValueBorrow m_self = PyValue_Borrow(cf->m_self);
    return PyValue_IsNull(m_self) ||
           (PyValue_IsObject(m_self) &&
            PyModule_Check(PyValue_AsKnownObjectBorrow(m_self)));
}

PYJIT_EXTERN(bool)
_PyRop_CalleeBoundMethod(PyValueBorrow fn, const void *def)
{
    if (!PyValue_IsObject(fn)) {
        return false;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(fn);
    return Py_IS_TYPE(o, &PyMethodDescr_Type) &&
           (const void *)((PyMethodDescrObject *)o)->d_method == def;
}

PYJIT_EXTERN(bool)
(_PyRop_IsInstanceOfType)(PyValueBorrow x, const PyTypeObject *t)
{
    return _PyRop_IsInstanceOfType_inline(x, t);
}

PYJIT_EXTERN(bool)
(_PyRop_HasObjectClass)(PyValueBorrow x)
{
    return _PyRop_HasObjectClass_inline(x);
}

PYJIT_EXTERN(bool)
(_PyRop_IsTypeOf)(PyValueBorrow x, PyValueBorrow c)
{
    return _PyRop_IsTypeOf_inline(x, c);
}

PYJIT_EXTERN(bool)
(_PyRop_PlainMetaclass)(const PyTypeObject *meta)
{
    return _PyRop_PlainMetaclass_inline(meta);
}

PYJIT_EXTERN(bool)
_PyRop_PlainClasses(const PyTupleObject *t)
{
    Py_ssize_t n = Py_SIZE(t);
    const PyValue *items = _PyTuple_ITEMS(t);
    if (n == 2) {
        return _PyRop_PlainClass(PyValue_Borrow(items[0]))
               && _PyRop_PlainClass(PyValue_Borrow(items[1]));
    }
    for (Py_ssize_t i = 0; i < n; i++) {
        if (!_PyRop_PlainClass(PyValue_Borrow(items[i]))) {
            return false;
        }
    }
    return true;
}

PYJIT_EXTERN(bool)
_PyRop_IsInstanceOfAny(PyValueBorrow x, const PyTupleObject *t)
{
    PyTypeObject *type = PyValue_TYPE(x);
    Py_ssize_t n = Py_SIZE(t);
    if (n == 0) {
        return false;
    }
    const PyValue *items = _PyTuple_ITEMS(t);
    PyTypeObject *c0 = (PyTypeObject *)PyValue_AsKnownObjectBorrow(
        PyValue_Borrow(items[0]));
    if (type == c0 || _PyType_IsSubtypeFast(type, c0)) {
        return true;
    }
    if (n == 1) {
        return false;
    }
    /* Advancing past a non-matching element is only valid when type keeps
     * object.__class__; otherwise element 0 must read obj.__class__ (which may
     * raise or have side effects) before later tuple elements are tested.
     * Returning false lets the caller's HasObjectClass check refuse to the
     * full PyObject_IsInstance fallback. */
    if (!_PyType_HasObjectClassFast(type)) {
        return false;
    }
    if (n == 2) {
        PyTypeObject *c1 = (PyTypeObject *)PyValue_AsKnownObjectBorrow(
            PyValue_Borrow(items[1]));
        return type == c1 || _PyType_IsSubtypeFast(type, c1) != 0;
    }
    for (Py_ssize_t i = 1; i < n; i++) {
        PyTypeObject *cls = (PyTypeObject *)PyValue_AsKnownObjectBorrow(
            PyValue_Borrow(items[i]));
        if (type == cls || _PyType_IsSubtypeFast(type, cls)) {
            return true;
        }
    }
    return false;
}

PYJIT_EXTERN(bool)
_PyRop_EqualStrings(uint32_t relation, PyValueBorrow a, PyValueBorrow b)
{
    assert(relation == ROP_RELATION_EQ || relation == ROP_RELATION_NE);
    const PyASCIIObject *s1 = (const PyASCIIObject *)_PyValue_AsKnownObjectBorrowPointer(a);
    const PyASCIIObject *s2 = (const PyASCIIObject *)_PyValue_AsKnownObjectBorrowPointer(b);
    if (s1 == s2) {
        return relation == ROP_RELATION_EQ;
    }
    Py_ssize_t len = s1->length;
    if (s2->length != len) {
        return relation != ROP_RELATION_EQ;
    }
#ifdef _Py_COMPACT_ASCII_OBJECT
    if (((s1->ob_base.ob_flags & s2->ob_base.ob_flags) &
         _PyUnicode_STATE_COMPACT_ASCII_MASK) == _PyUnicode_STATE_COMPACT_ASCII_MASK)
#else
    if ((s1->state.ascii & s1->state.compact &
         s2->state.ascii & s2->state.compact) != 0)
#endif
    {
        if (len == 0) {
            return relation == ROP_RELATION_EQ;
        }
        const uint8_t *d1 = (const uint8_t *)(s1 + 1);
        const uint8_t *d2 = (const uint8_t *)(s2 + 1);
        if (d1[0] != d2[0]) {
            return relation != ROP_RELATION_EQ;
        }
        if (len == 1) {
            return relation == ROP_RELATION_EQ;
        }
        int eq = (memcmp(d1 + 1, d2 + 1, (size_t)(len - 1)) == 0);
        return (relation == ROP_RELATION_EQ) == (eq != 0);
    }
    int eq = _PyUnicode_Equal((PyObject *)s1, (PyObject *)s2);
    return (relation == ROP_RELATION_EQ) == (eq != 0);
}

PYJIT_EXTERN(PyValue)
_PyRop_RichCompare(uint32_t relation, PyValueBorrow a, PyValueBorrow b)
{
    return _PyValue_RichCompare(a, b, relation);
}

PYJIT_EXTERN(int)
_PyRop_CompareTruth(uint32_t relation, PyValueBorrow a, PyValueBorrow b)
{
    PyValue cmp = _PyValue_RichCompare(a, b, relation);
    if (PyValue_IsNull(cmp)) {
        return -1;
    }
    int res = _PyValue_IsTrue(cmp);
    PyValue_CLOSE(cmp);
    return res;
}

PYJIT_EXTERN(bool)
(_PyRop_ExactAnySet)(PyValueBorrow c)
{
    return _PyRop_ExactAnySet_inline(c);
}

PYJIT_EXTERN(bool)
(_PyRop_ExactAnyDict)(PyValueBorrow c)
{
    return _PyRop_ExactAnyDict_inline(c);
}

PYJIT_EXTERN(bool)
(_PyRop_ExactSequence)(PyValueBorrow c)
{
    return _PyRop_ExactSequence_inline(c);
}

PYJIT_EXTERN(int)
_PyRop_SetContains(PyValueBorrow c, PyValueBorrow item)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(c);
    assert(PyAnySet_CheckExact(o));
    return _PySet_Contains((PySetObject *)o, item);
}

PYJIT_EXTERN(int)
_PyRop_DictContains(PyValueBorrow c, PyValueBorrow item)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(c);
    assert(PyAnyDict_CheckExact(o));
    return _PyDict_ContainsValue((PyDictObject *)o, item);
}

PYJIT_EXTERN(int)
_PyRop_SequenceContains(PyValueBorrow c, PyValueBorrow item)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(c);
    _Py_containsvaluefunc contains_slot = _PyType_VALUE_SLOT(Py_TYPE(o), contains);
    return contains_slot(o, item);
}

PYJIT_EXTERN(int)
_PyRop_ValueContains(PyValueBorrow c, PyValueBorrow item)
{
    return _PyValue_Contains(c, item);
}

PYJIT_EXTERN(_PyRopCaseDouble)
_PyRop_MathSin(double x)
{
    return _PyRop_Math1Of(x, sin);
}

PYJIT_EXTERN(_PyRopCaseDouble)
_PyRop_MathCos(double x)
{
    return _PyRop_Math1Of(x, cos);
}

PYJIT_EXTERN(_PyRopCaseDouble)
_PyRop_MathTan(double x)
{
    return _PyRop_Math1Of(x, tan);
}

PYJIT_EXTERN(_PyRopCaseDouble)
_PyRop_MathAtan(double x)
{
    return _PyRop_Math1Of(x, atan);
}

PYJIT_EXTERN(_PyRopCaseDouble)
_PyRop_MathExp(double x)
{
    return _PyRop_Math1Of(x, exp);
}

PYJIT_EXTERN(_PyRopCaseDouble)
_PyRop_MathLog(double x)
{
    return _PyRop_MathLogOf(x, log);
}

PYJIT_EXTERN(_PyRopCaseDouble)
_PyRop_MathLog2(double x)
{
    return _PyRop_MathLogOf(x, log2);
}

PYJIT_EXTERN(_PyRopCaseDouble)
_PyRop_MathLog10(double x)
{
    return _PyRop_MathLogOf(x, log10);
}

PYJIT_EXTERN(bool)
(_PyRop_MathIsFinite)(double x)
{
    return _PyRop_MathIsFinite_inline(x);
}

PYJIT_EXTERN(bool)
(_PyRop_MathIsNan)(double x)
{
    return _PyRop_MathIsNan_inline(x);
}

PYJIT_EXTERN(bool)
(_PyRop_MathIsInf)(double x)
{
    return _PyRop_MathIsInf_inline(x);
}

/* Cold zero-refcount dealloc + finalizer drain shared by Return.Empty,
 * inline SpendArgs, and inline Unpack.Tuple fast paths. */
Py_NO_INLINE _Py_COLD_FUNCTION void
_PyRop_CloseZeroDraining(PyValue v)
{
    _PyValue_RestoreLast(v);
    _PyValue_XCloseDraining(v);
}
