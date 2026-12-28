/*
 * Live-value C runtime helpers for Method-JIT virtual iterators (list/slice
 * snapshots and cold side-exit iterator materialization for enumerate, zip2,
 * adjacent-zip, and slice loops).
 *
 * Called exclusively from generated IR emitted by lower/viter.c when entering
 * a snapshotted virtual loop or exiting a virtual-iterator region to cold or
 * interpreted code.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_enumobject.h"
#include "pycore_gc.h"
#include "pycore_global_objects.h"
#include "pycore_iterobject.h"
#include "pycore_list.h"
#include "pycore_object.h"
#include "pycore_range.h"
#include "pycore_tuple.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"
#include "pycore_value_call.h"
#include "pycore_value_ops.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower/lower.h"

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4

/* Return 1 when releasing v cannot invoke Python __del__, weakref callbacks,
 * or child-object teardown.  Uncounted values and exact immutable atomic
 * builtins have no finalizers, no weakref lists, and no GC children, so
 * single-snapshot teardown is observationally indistinguishable from a
 * two-slice zip. */
static inline int
mj_value_teardown_unobservable(PyValueBorrow v)
{
    if (!_PyValue_OwnsCountNotNull(v)) {
        return 1;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(v);
    PyTypeObject *tp = Py_TYPE(o);
    return tp == &PyBytes_Type ||
           tp == &PyUnicode_Type ||
           tp == &PyFloat_Type ||
           tp == &PyLong_Type ||
           tp == &PyComplex_Type;
}

/* Prepare an exact list or tuple for adjacent-zip virtualization.
 * Returns PyValue_None (sentinel to bail to two-slice zip) if any element
 * could have observable teardown, so single-snapshot teardown can never
 * reorder element __del__ or weakref callbacks.
 *
 * When args[0] == 0 (unpacked or enumerate adj-zip): returns a zero-copy
 * tuple ref (if seq is a tuple) or a 1-alloc untracked tuple snapshot (if seq
 * is a list).
 * When args[0] == 1 (non-unpack MJ_VITER_ADJ_ZIP): returns a single packed
 * (n + 1)-tuple [res_pair, seq[0], ..., seq[n-1]] where res_pair is a
 * uniquely-referenced untracked (None, None) 2-tuple mirroring zip_new()'s
 * lz->result, avoiding PyList_GetSlice/list_dealloc and outer cap indirection.
 * The caller tags cur_slot with MJ_VITER_LEN2_BIT when seq was a list so
 * cold materialization reconstructs list slices for exact CPython parity. */
PyValue
_PyMethodRuntime_ViterPrepareAdjZip(PyValueBorrow seq_v, const PyValue *args,
                                    Py_ssize_t nargs, PyObject *kwnames)
{
    (void)kwnames;
    int need_res_pair = (nargs >= 1 &&
                         PyValue_InlineInt64(PyValue_Borrow(args[0])) != 0);
    PyObject *seq = PyValue_AsKnownObjectBorrow(seq_v);
    int is_tuple = PyTuple_CheckExact(seq);
    assert(is_tuple || PyList_CheckExact(seq));
    Py_ssize_t n = is_tuple ? PyTuple_GET_SIZE(seq) : PyList_GET_SIZE(seq);
    const PyValue *src = is_tuple
        ? ((PyTupleObject *)seq)->ob_item
        : ((PyListObject *)seq)->ob_item;
    for (Py_ssize_t i = 0; i < n; i++) {
        if (!mj_value_teardown_unobservable(PyValue_Borrow(src[i]))) {
            return PyValue_None;
        }
    }
    if (!need_res_pair) {
        if (is_tuple) {
            return PyValue_DUP(seq_v);
        }
        PyObject *tup = _PyTuple_FromUntrackedValueArray(src, n);
        if (tup == NULL) {
            return PyValue_NULL;
        }
        return PyValue_FromObjectSteal(tup);
    }
    PyObject *res = _PyTuple_New2Untracked();
    if (res == NULL) {
        return PyValue_NULL;
    }
    /* Do NOT set _Py_GC_NO_COUNTED_REFS on res: inline recycling replaces
     * ob_item[0..1] directly with arbitrary unobservable elements (including
     * counted bytes/str/float/int) while keeping res untracked (no GC type can
     * pass mj_value_teardown_unobservable). */
    ((PyTupleObject *)res)->ob_item[0] = PyValue_None;
    ((PyTupleObject *)res)->ob_item[1] = PyValue_None;
    PyObject *packed = PyTuple_New(n + 1);
    if (packed == NULL) {
        Py_DECREF(res);
        return PyValue_NULL;
    }
    PyValue *dst = ((PyTupleObject *)packed)->ob_item;
    dst[0] = PyValue_FromObjectSteal(res);
    for (Py_ssize_t i = 0; i < n; i++) {
        dst[i + 1] = PyValue_DUP(PyValue_Borrow(src[i]));
    }
    return PyValue_FromObjectSteal(packed);
}

/* Populate a freshly-created enumerate object's internal recycled result pair
 * so materialized virtual enumerate iterators retain the current yielded item
 * until the next enum_next() or enum_dealloc(). */
static void
mj_viter_set_enum_result(PyObject *en_obj, PyValueBorrow v0, PyValueBorrow v1)
{
    assert(Py_IS_TYPE(en_obj, &PyEnum_Type));
    enumobject *en = (enumobject *)en_obj;
    PyObject *res = en->en_result;
    if (res == NULL || !PyTuple_CheckExact(res) ||
        PyTuple_GET_SIZE(res) != 2 || !_PyObject_IsUniquelyReferenced(res))
    {
        return;
    }
    _PyTuple_ReplaceTakeValue(res, 0, PyValue_DUP(v0));
    _PyTuple_ReplaceTakeValue(res, 1, PyValue_DUP(v1));
    _PyTuple_RecycleAfterFill(res);
}

/* Open a real iterator for seq and advance it to idx (cold side-exit only). */
static PyObject *
mj_viter_advance_seq_iter(PyValueBorrow seq_v, Py_ssize_t idx)
{
    PyObject *it = _PyValue_GetIter(seq_v);
    if (it == NULL) {
        return NULL;
    }
    if (idx <= 0) {
        return it;
    }
    if (Py_IS_TYPE(it, &PyListIter_Type)) {
        _PyListIterObject *li = (_PyListIterObject *)it;
        if (li->it_seq != NULL) {
            /* Keep it_seq alive with it_index = idx even when
             * idx >= len(seq), matching CPython's listiterator before next()
             * observes exhaustion so regrown lists still yield appended items. */
            li->it_index = idx;
        }
        return it;
    }
    if (Py_IS_TYPE(it, &PyTupleIter_Type)) {
        _PyTupleIterObject *ti = (_PyTupleIterObject *)it;
        if (ti->it_seq != NULL) {
            /* Match tupleiter_next_value(): yielding the final element leaves
             * it_index == len(seq) with it_seq still alive throughout the last
             * loop body; it_seq is only cleared on the next exhausting step. */
            if (idx > PyTuple_GET_SIZE(ti->it_seq)) {
                Py_CLEAR(ti->it_seq);
            }
            else {
                ti->it_index = idx;
            }
        }
        return it;
    }
    if (Py_IS_TYPE(it, &PyRangeIter_Type)) {
        _PyRangeIterObject *ri = (_PyRangeIterObject *)it;
        long adv = (idx >= ri->len) ? ri->len : (long)idx;
        ri->start += adv * ri->step;
        ri->len -= adv;
        return it;
    }
    for (Py_ssize_t i = 0; i < idx; i++) {
        _PyStatusValue step = _PyValue_IterStep(it);
        PyValue_XCLOSE(step.value);
        if (step.status == PYGEN_ERROR) {
            Py_DECREF(it);
            return NULL;
        }
        if (step.status != PYGEN_NEXT) {
            break;
        }
    }
    return it;
}

PyValue
_PyMethodRuntime_ViterMaterializeEnum(PyValueBorrow seq_v, const PyValue *args,
                          Py_ssize_t nargs, PyObject *kwnames)
{
    (void)nargs;
    (void)kwnames;
    Py_ssize_t idx = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[0]));
    PyValueBorrow start_v = PyValue_Borrow(args[1]);
    PyObject *sit = mj_viter_advance_seq_iter(seq_v, idx);
    if (sit == NULL) {
        return PyValue_NULL;
    }
    PyValue idx_v = PyValue_FromInt64((int64_t)idx);
    if (PyValue_IsNull(idx_v)) {
        Py_DECREF(sit);
        return PyValue_NULL;
    }
    PyValue cur_count = _PyValue_Add(start_v, PyValue_Borrow(idx_v));
    PyValue_CLOSE(idx_v);
    if (PyValue_IsNull(cur_count)) {
        Py_DECREF(sit);
        return PyValue_NULL;
    }
    PyValue call_args[2];
    _PyValue_WindowPut(&call_args[0], PyValue_FromObjectBorrow(sit));
    _PyValue_WindowPut(&call_args[1], PyValue_Borrow(cur_count));
    PyValue res = _PyValue_Vectorcall(
        PyValue_FromObjectBorrow((PyObject *)&PyEnum_Type),
        call_args, 2, NULL);
    PyValue_CLOSE(cur_count);
    Py_DECREF(sit);
    if (!PyValue_IsNull(res) && idx > 0 && nargs >= 3 &&
        !PyValue_IsNull(PyValue_Borrow(args[2])) && PyValue_IsObject(res))
    {
        PyValue prev_idx_v = PyValue_FromInt64((int64_t)(idx - 1));
        if (PyValue_IsNull(prev_idx_v)) {
            PyValue_CLOSE(res);
            return PyValue_NULL;
        }
        PyValue prev_count = _PyValue_Add(start_v, PyValue_Borrow(prev_idx_v));
        PyValue_CLOSE(prev_idx_v);
        if (PyValue_IsNull(prev_count)) {
            PyValue_CLOSE(res);
            return PyValue_NULL;
        }
        mj_viter_set_enum_result(PyValue_AsKnownObjectBorrow(res),
                                 PyValue_Borrow(prev_count),
                                 PyValue_Borrow(args[2]));
        PyValue_CLOSE(prev_count);
    }
    return res;
}

PyValue
_PyMethodRuntime_ViterMaterializeZip2(PyValueBorrow pair_v, const PyValue *args,
                          Py_ssize_t nargs, PyObject *kwnames)
{
    (void)kwnames;
    if (!PyValue_IsObject(pair_v)) {
        PyErr_BadInternalCall();
        return PyValue_NULL;
    }
    PyObject *pair = PyValue_AsKnownObjectBorrow(pair_v);
    if (!PyTuple_CheckExact(pair) || PyTuple_GET_SIZE(pair) != 2) {
        PyErr_BadInternalCall();
        return PyValue_NULL;
    }
    PyValueBorrow seq1_v = PyValue_Borrow(((PyTupleObject *)pair)->ob_item[0]);
    PyValueBorrow seq2_v = PyValue_Borrow(((PyTupleObject *)pair)->ob_item[1]);
    Py_ssize_t idx = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[0]));
    PyObject *it0 = mj_viter_advance_seq_iter(seq1_v, idx);
    if (it0 == NULL) {
        return PyValue_NULL;
    }
    PyObject *it1 = mj_viter_advance_seq_iter(seq2_v, idx);
    if (it1 == NULL) {
        Py_DECREF(it0);
        return PyValue_NULL;
    }
    PyValue call_args[2];
    _PyValue_WindowPut(&call_args[0], PyValue_FromObjectBorrow(it0));
    _PyValue_WindowPut(&call_args[1], PyValue_FromObjectBorrow(it1));
    PyValue res = _PyValue_Vectorcall(
        PyValue_FromObjectBorrow((PyObject *)&PyZip_Type),
        call_args, 2, NULL);
    Py_DECREF(it1);
    Py_DECREF(it0);
    if (!PyValue_IsNull(res) && idx > 0 && nargs >= 3 && PyValue_IsObject(res)) {
        PyValueBorrow v0 = PyValue_Borrow(args[1]);
        PyValueBorrow v1 = PyValue_Borrow(args[2]);
        if (!PyValue_IsNull(v0) && !PyValue_IsNull(v1)) {
            _PyZip_RestoreResult(PyValue_AsKnownObjectBorrow(res), v0, v1);
        }
        else if (!PyValue_IsNull(v0) && PyValue_IsNull(v1) &&
                 PyValue_IsObject(v0))
        {
            PyObject *tup = PyValue_AsKnownObjectBorrow(v0);
            if (PyTuple_CheckExact(tup) && PyTuple_GET_SIZE(tup) == 2) {
                _PyZip_RestoreResult(
                    PyValue_AsKnownObjectBorrow(res),
                    PyTuple_GET_VALUE(tup, 0), PyTuple_GET_VALUE(tup, 1));
            }
        }
    }
    return res;
}

static PyValue
mj_viter_slice_from_values(const PyValue *src, Py_ssize_t start,
                           Py_ssize_t stop, int is_list)
{
    Py_ssize_t n = (stop > start) ? (stop - start) : 0;
    if (is_list) {
        PyObject *lst = PyList_New(n);
        if (lst == NULL) {
            return PyValue_NULL;
        }
        PyValue *dst = ((PyListObject *)lst)->ob_item;
        for (Py_ssize_t i = 0; i < n; i++) {
            dst[i] = PyValue_DUP(PyValue_Borrow(src[start + i]));
        }
        return PyValue_FromObjectSteal(lst);
    }
    if (n == 0) {
        return PyValue_DUP(PyValue_FromObjectBorrow(
            (PyObject *)&_Py_SINGLETON(tuple_empty)));
    }
    PyObject *tup = PyTuple_New(n);
    if (tup == NULL) {
        return PyValue_NULL;
    }
    PyValue *dst = ((PyTupleObject *)tup)->ob_item;
    for (Py_ssize_t i = 0; i < n; i++) {
        dst[i] = PyValue_DUP(PyValue_Borrow(src[start + i]));
    }
    return PyValue_FromObjectSteal(tup);
}

PyValue
_PyMethodRuntime_ViterMaterializeAdjZip(PyValueBorrow seq_v, const PyValue *args,
                             Py_ssize_t nargs, PyObject *kwnames)
{
    (void)nargs;
    (void)kwnames;
    int64_t raw = PyValue_InlineInt64(PyValue_Borrow(args[0]));
    Py_ssize_t idx = (Py_ssize_t)(raw & MJ_VITER_IDX_MASK);
    int is_list = (raw & MJ_VITER_LEN2_BIT) != 0;
    int adj_mode = (int)PyValue_InlineInt64(PyValue_Borrow(args[1]));
    int is_enum = (adj_mode == 1);
    int has_res_pair = (adj_mode == 2);
    if (!PyValue_IsObject(seq_v)) {
        PyErr_BadInternalCall();
        return PyValue_NULL;
    }
    PyObject *seq = PyValue_AsKnownObjectBorrow(seq_v);
    if (!PyTuple_CheckExact(seq)) {
        PyErr_BadInternalCall();
        return PyValue_NULL;
    }
    Py_ssize_t raw_len = PyTuple_GET_SIZE(seq);
    const PyValue *src = ((PyTupleObject *)seq)->ob_item;
    PyObject *res_pair = NULL;
    Py_ssize_t len = raw_len;
    if (has_res_pair) {
        if (raw_len < 1) {
            PyErr_BadInternalCall();
            return PyValue_NULL;
        }
        PyValueBorrow res_v = PyValue_Borrow(src[0]);
        if (!PyValue_IsObject(res_v)) {
            PyErr_BadInternalCall();
            return PyValue_NULL;
        }
        res_pair = PyValue_AsKnownObjectBorrow(res_v);
        if (!PyTuple_CheckExact(res_pair) || PyTuple_GET_SIZE(res_pair) != 2) {
            PyErr_BadInternalCall();
            return PyValue_NULL;
        }
        src += 1;
        len = raw_len - 1;
    }
    PyValue s0, s1;
    if (idx + 1 >= len) {
        s0 = mj_viter_slice_from_values(src, 0, 0, is_list);
        if (PyValue_IsNull(s0)) {
            return PyValue_NULL;
        }
        s1 = mj_viter_slice_from_values(src, 0, 0, is_list);
        if (PyValue_IsNull(s1)) {
            PyValue_CLOSE(s0);
            return PyValue_NULL;
        }
    }
    else {
        s0 = mj_viter_slice_from_values(src, idx, len - 1, is_list);
        if (PyValue_IsNull(s0)) {
            return PyValue_NULL;
        }
        s1 = mj_viter_slice_from_values(src, idx + 1, len, is_list);
        if (PyValue_IsNull(s1)) {
            PyValue_CLOSE(s0);
            return PyValue_NULL;
        }
    }
    PyValue zargs[2];
    _PyValue_WindowPut(&zargs[0], PyValue_Borrow(s0));
    _PyValue_WindowPut(&zargs[1], PyValue_Borrow(s1));
    PyValue z = _PyValue_Vectorcall(
        PyValue_FromObjectBorrow((PyObject *)&PyZip_Type), zargs, 2, NULL);
    PyValue_CLOSE(s1);
    PyValue_CLOSE(s0);
    if (PyValue_IsNull(z)) {
        return PyValue_NULL;
    }
    if (has_res_pair) {
        if (PyValue_IsObject(z)) {
            _PyZip_SetResult(PyValue_AsKnownObjectBorrow(z), res_pair);
        }
        return z;
    }
    int have_prev = (idx > 0 && idx < len);
    int is_odd_enum = is_enum && have_prev && (((idx - 1) & 1) != 0);
    PyValueBorrow prev0 = PyValue_Borrow(PyValue_NULL);
    PyValueBorrow prev1 = PyValue_Borrow(PyValue_NULL);
    PyObject *z_res = NULL;
    if (have_prev && PyValue_IsObject(z)) {
        prev0 = PyValue_Borrow(src[idx - 1]);
        prev1 = PyValue_Borrow(src[idx]);
        if (is_odd_enum) {
            /* On odd enumerate iterations (i = idx - 1, idx >= 2),
             * en->en_result[1] still held lz->result during zip_next(), so
             * zip_next() allocated a fresh (seq[i], seq[i+1]) and left
             * lz->result holding the previous even pair (seq[i-1], seq[i]). */
            assert(idx >= 2);
            PyValueBorrow z0 = PyValue_Borrow(src[idx - 2]);
            PyValueBorrow z1 = PyValue_Borrow(src[idx - 1]);
            (void)_PyZip_RestoreResult(PyValue_AsKnownObjectBorrow(z), z0, z1);
        }
        else {
            z_res = _PyZip_RestoreResult(PyValue_AsKnownObjectBorrow(z), prev0, prev1);
        }
    }
    if (!is_enum) {
        return z;
    }
    PyValue idx_v = PyValue_FromInt64((int64_t)idx);
    if (PyValue_IsNull(idx_v)) {
        PyValue_CLOSE(z);
        return PyValue_NULL;
    }
    PyValue eargs[2];
    _PyValue_WindowPut(&eargs[0], PyValue_Borrow(z));
    _PyValue_WindowPut(&eargs[1], PyValue_Borrow(idx_v));
    PyValue en = _PyValue_Vectorcall(
        PyValue_FromObjectBorrow((PyObject *)&PyEnum_Type), eargs, 2, NULL);
    PyValue_CLOSE(idx_v);
    if (!PyValue_IsNull(en) && have_prev && PyValue_IsObject(en)) {
        PyValue prev_idx_v = PyValue_FromInt64((int64_t)(idx - 1));
        if (PyValue_IsNull(prev_idx_v)) {
            PyValue_CLOSE(z);
            PyValue_CLOSE(en);
            return PyValue_NULL;
        }
        if (!is_odd_enum && z_res != NULL) {
            /* On even enumerate iterations, en->en_result[1] shares lz->result
             * (refcnt == 2) so the next odd interpreter step does not recycle
             * lz->result. */
            mj_viter_set_enum_result(PyValue_AsKnownObjectBorrow(en),
                                     PyValue_Borrow(prev_idx_v),
                                     PyValue_FromObjectBorrow(z_res));
        }
        else {
            PyObject *prev_pair = PyTuple_New(2);
            if (prev_pair == NULL) {
                PyValue_CLOSE(prev_idx_v);
                PyValue_CLOSE(z);
                PyValue_CLOSE(en);
                return PyValue_NULL;
            }
            ((PyTupleObject *)prev_pair)->ob_item[0] = PyValue_DUP(prev0);
            ((PyTupleObject *)prev_pair)->ob_item[1] = PyValue_DUP(prev1);
            _PyTuple_RecycleAfterFill(prev_pair);
            mj_viter_set_enum_result(PyValue_AsKnownObjectBorrow(en),
                                     PyValue_Borrow(prev_idx_v),
                                     PyValue_FromObjectBorrow(prev_pair));
            Py_DECREF(prev_pair);
        }
        PyValue_CLOSE(prev_idx_v);
    }
    PyValue_CLOSE(z);
    return en;
}

PyValue
_PyMethodRuntime_ViterSnapshotListSlice(PyValueBorrow seq_v, const PyValue *args,
                             Py_ssize_t nargs, PyObject *kwnames)
{
    (void)nargs;
    (void)kwnames;
    PyListObject *lst = (PyListObject *)PyValue_AsKnownObjectBorrow(seq_v);
    Py_ssize_t len = Py_SIZE(lst);
    Py_ssize_t st = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[0]));
    Py_ssize_t en = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[1]));
    int open_stop = (int)PyValue_InlineInt64(PyValue_Borrow(args[2]));
    if (st < 0) {
        st += len;
        if (st < 0) st = 0;
    }
    else if (st > len) {
        st = len;
    }
    if (open_stop) {
        en = len;
    }
    else if (en < 0) {
        en += len;
        if (en < 0) en = 0;
    }
    else if (en > len) {
        en = len;
    }
    Py_ssize_t n = (en > st) ? (en - st) : 0;
    if (n == 0) {
        return PyValue_None;
    }
    PyObject *copy = PyList_GetSlice((PyObject *)lst, st, en);
    if (copy == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal(copy);
}

PyValue
_PyMethodRuntime_ViterMaterializeSlice(PyValueBorrow seq_v, const PyValue *args,
                           Py_ssize_t nargs, PyObject *kwnames)
{
    (void)nargs;
    (void)kwnames;
    int64_t raw = PyValue_InlineInt64(PyValue_Borrow(args[0]));
    Py_ssize_t idx = (Py_ssize_t)(raw & MJ_VITER_IDX_MASK);
    int is_sliced = (raw & MJ_VITER_LEN2_BIT) != 0;
    if (is_sliced) {
        PyObject *it = mj_viter_advance_seq_iter(seq_v, idx);
        return it != NULL ? PyValue_FromObjectSteal(it) : PyValue_NULL;
    }
    Py_ssize_t stop_arg = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[1]));
    int open_stop = (int)PyValue_InlineInt64(PyValue_Borrow(args[2]));
    Py_ssize_t len = _PyValue_Size(seq_v);
    if (len < 0) {
        return PyValue_NULL;
    }
    Py_ssize_t stop;
    if (open_stop) {
        stop = len;
    }
    else {
        stop = (stop_arg < 0) ? (len + stop_arg) : stop_arg;
        if (stop < 0) stop = 0;
        if (stop > len) stop = len;
    }
    if (idx < 0) idx = 0;
    if (idx > stop) idx = stop;
    PyValue sl = _PyValue_SequenceGetSlice(seq_v, idx, stop);
    if (PyValue_IsNull(sl)) {
        return PyValue_NULL;
    }
    PyObject *it = _PyValue_GetIter(PyValue_Borrow(sl));
    PyValue_CLOSE(sl);
    if (it == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal(it);
}

int
_PyMethodRuntime_MaterializeViter(PyValue *slots, const MJViterDesc *vl)
{
    if (vl == NULL || vl->kind == MJ_VITER_NONE) {
        return 0;
    }
    PyValueBorrow cur = PyValue_Borrow(slots[vl->cur_slot]);
    if (!PyValue_IsTaggedIndex(cur)) {
        return 0;
    }
    int64_t raw = (int64_t)PyValue_UntagIndex(cur);
    if ((raw >> 46) != 1) {
        return 0;
    }
    PyValueBorrow seq_v = PyValue_Borrow(slots[vl->it_slot]);
    int uses_pair = (vl->kind == MJ_VITER_ZIP2 ||
                     (vl->kind == MJ_VITER_ENUM && !vl->has_const_start));
    if (uses_pair) {
        if (!PyValue_IsObject(seq_v)) {
            return 0;
        }
        PyObject *obj = PyValue_AsKnownObjectBorrow(seq_v);
        if (!PyTuple_CheckExact(obj) || PyTuple_GET_SIZE(obj) != 2) {
            return 0;
        }
    }
    int64_t idx = raw & MJ_VITER_IDX_MASK;
    PyValue mat = PyValue_NULL;
    if (vl->kind == MJ_VITER_ENUM) {
        PyValueBorrow enum_seq = vl->has_const_start
            ? seq_v
            : PyTuple_GET_VALUE(PyValue_AsKnownObjectBorrow(seq_v), 0);
        PyValue args[3];
        _PyValue_WindowPut(&args[0], PyValue_Borrow(PyValue_FromInlineInt(idx)));
        _PyValue_WindowPut(&args[1], vl->has_const_start
            ? PyValue_Borrow(PyValue_FromInlineInt(vl->const_start))
            : PyTuple_GET_VALUE(PyValue_AsKnownObjectBorrow(seq_v), 1));
        _PyValue_WindowPut(&args[2], (vl->has_unpack2 && vl->dst1_slot >= 0)
            ? PyValue_Borrow(slots[vl->dst1_slot])
            : PyValue_Borrow(PyValue_NULL));
        mat = _PyMethodRuntime_ViterMaterializeEnum(enum_seq, args, 3, NULL);
    }
    else if (vl->kind == MJ_VITER_ZIP2) {
        PyValue args[3];
        _PyValue_WindowPut(&args[0], PyValue_Borrow(PyValue_FromInlineInt(idx)));
        if (vl->has_unpack2 && vl->dst0_slot >= 0 && vl->dst1_slot >= 0) {
            _PyValue_WindowPut(&args[1], PyValue_Borrow(slots[vl->dst0_slot]));
            _PyValue_WindowPut(&args[2], PyValue_Borrow(slots[vl->dst1_slot]));
        }
        else if (vl->item_slot >= 0) {
            _PyValue_WindowPut(&args[1], PyValue_Borrow(slots[vl->item_slot]));
            _PyValue_WindowPut(&args[2], PyValue_Borrow(PyValue_NULL));
        }
        else {
            _PyValue_WindowPut(&args[1], PyValue_Borrow(PyValue_NULL));
            _PyValue_WindowPut(&args[2], PyValue_Borrow(PyValue_NULL));
        }
        mat = _PyMethodRuntime_ViterMaterializeZip2(seq_v, args, 3, NULL);
    }
    else if (vl->kind == MJ_VITER_ADJ_ZIP ||
             vl->kind == MJ_VITER_ENUM_ADJ_ZIP)
    {
        int adj_mode = (vl->kind == MJ_VITER_ENUM_ADJ_ZIP)
            ? 1 : (!vl->has_unpack2 ? 2 : 0);
        PyValue args[2];
        _PyValue_WindowPut(&args[0], PyValue_Borrow(PyValue_FromInlineInt(raw)));
        _PyValue_WindowPut(&args[1], PyValue_Borrow(PyValue_FromInlineInt(adj_mode)));
        mat = _PyMethodRuntime_ViterMaterializeAdjZip(seq_v, args, 2, NULL);
    }
    else {
        if ((raw & MJ_VITER_LEN2_BIT) != 0) {
            /* Already holds the exact sliced list/tuple in it_slot; strip the
             * virtual tag bits so ForIter resumes indexed cursor iteration
             * without allocating a spurious list_iterator/tuple_iterator. */
            slots[vl->cur_slot] = PyValue_TagIndex((Py_ssize_t)idx);
            return 0;
        }
        PyValue args[3];
        _PyValue_WindowPut(&args[0], PyValue_Borrow(PyValue_FromInlineInt(raw)));
        _PyValue_WindowPut(&args[1], PyValue_Borrow(PyValue_FromInlineInt(vl->const_stop)));
        _PyValue_WindowPut(&args[2], PyValue_Borrow(PyValue_FromInlineInt(vl->slice_open_stop)));
        mat = _PyMethodRuntime_ViterMaterializeSlice(seq_v, args, 3, NULL);
    }
    if (PyValue_IsNull(mat)) {
        return -1;
    }
    slots[vl->cur_slot] = PyValue_NULL;
    PyValue_XSETREF(slots[vl->it_slot], mat);
    return 0;
}

#else

int
_PyMethodRuntime_MaterializeViter(PyValue *slots, const MJViterDesc *vl)
{
    (void)slots;
    (void)vl;
    return 0;
}

#endif

#endif  /* _PY_JIT_SUPPORTED */
