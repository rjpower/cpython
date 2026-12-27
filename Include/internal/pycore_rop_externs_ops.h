/*
 * Arithmetic, container, iteration, display, pattern, and slicing ROP leaf
 * declarations and inline fast paths backing Python/register_ops/{displays,
 * items,iteration,numeric,patterns,text}.rop.
 *
 * Every inline fast path either returns an owned PyValue or falls back
 * cleanly with exception state intact. Out-of-line slow paths live in
 * Python/rop_externs_ops.c.
 */

#ifndef Py_INTERNAL_ROP_EXTERNS_OPS_H
#define Py_INTERNAL_ROP_EXTERNS_OPS_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_dict.h"            // _PyDict_SetValue()
#include "pycore_feedback.h"        // _PyFbBinary
#include "pycore_frame.h"           // _PyInterpreterFrame
#include "pycore_function.h"        // PyFunctionObject
#include "pycore_gc.h"              // _PyObject_GC_TRACK(), _PyGC_ValueMayBeTracked()
#include "pycore_genobject.h"       // PyGenObject, PyGen_Type
#include "pycore_interpframe.h"     // _PyFrame_PushUnchecked()
#include "pycore_ir.h"              // _PyInstr
#include "pycore_list.h"            // _PyList_BinarySlice(), _PyList_SliceSubscript()
#include "pycore_object.h"          // _PyObject_IsUniquelyReferenced()
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_*
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_range.h"           // PyRangeIter_Type
#include "pycore_rop_externs_frame.h" // IS_PEP523_HOOKED(), gen_claim(), _PyRop_EnterChain()
#include "pycore_rop_rows.h"        // _PyRop_IsObject(), _PyStatusValue
#include "pycore_tuple.h"           // _PyTuple_BinarySlice()
#include "pycore_unicodeobject.h"   // _PyUnicode_BinarySlice()
#include "pycore_value.h"           // PyValue, PyValueBorrow
#include "pycore_value_ops.h"       // _PyValue_GetItem(), _PyValue_SetItem()

#include <stdbool.h>

/* Core evaluator helper prototypes referenced by leaf rows */
PyAPI_FUNC(PyValue) _PyEval_value_subscript(PyValueBorrow container, PyValueBorrow key);
PyAPI_FUNC(PyValue) _PyEval_value_binary_op(uint32_t oparg, PyValueBorrow lhs, PyValueBorrow rhs);
PyAPI_FUNC(PyValue) _PyEval_value_binary_after_first(uint32_t oparg, PyValueBorrow lhs, PyValueBorrow rhs);
PyAPI_FUNC(PyValue) _PyEval_GetAIter(PyThreadState *tstate, PyValue obj);
PyAPI_FUNC(PyObject *) _PyEval_slice_of_bounds(PyValueBorrow start, PyValueBorrow stop);

/* The bounds of a slice with no step, as PySlice_Unpack() gives them, if
   start and stop are each an inline int or None, and one is an inline int. */
static inline bool
inline_slice_bounds(PyValueBorrow start, PyValueBorrow stop,
                    Py_ssize_t *istart, Py_ssize_t *istop)
{
    if (!PyValue_IsInlineInt(start) && !PyValue_IsInlineInt(stop)) {
        return false;
    }
    if (PyValue_IsInlineInt(start)) {
        *istart = PyValue_InlineInt64(start);
    }
    else if (PyValue_IsNone(start)) {
        *istart = 0;
    }
    else {
        return false;
    }
    if (PyValue_IsInlineInt(stop)) {
        *istop = PyValue_InlineInt64(stop);
    }
    else if (PyValue_IsNone(stop)) {
        *istop = PY_SSIZE_T_MAX;
    }
    else {
        return false;
    }
    return true;
}

/* container[start:stop], for BINARY_SLICE: an owner of the item, or
 * PyValue_NULL with an exception set. */
static inline Py_ALWAYS_INLINE PyValue
(_PyEval_BinarySlice)(PyValueBorrow container_st, PyValueBorrow start_st, PyValueBorrow stop_st)
{
    if (PyValue_IsPointerSpace(container_st)) {
        PyObject *container = PyValue_AsKnownObjectBorrow(container_st);
        PyObject *res = NULL;
        Py_ssize_t start, stop;
        if (inline_slice_bounds(start_st, stop_st, &start, &stop)) {
            if (PyList_CheckExact(container)) {
                PySlice_AdjustIndices(PyList_GET_SIZE(container), &start, &stop, 1);
                res = PyList_GetSlice(container, start, stop);
                goto done;
            }
            if (PyTuple_CheckExact(container)) {
                PySlice_AdjustIndices(PyTuple_GET_SIZE(container), &start, &stop, 1);
                res = PyTuple_GetSlice(container, start, stop);
                goto done;
            }
            if (PyUnicode_CheckExact(container)) {
                PySlice_AdjustIndices(PyUnicode_GET_LENGTH(container), &start, &stop, 1);
                res = PyUnicode_Substring(container, start, stop);
                goto done;
            }
        }
        else if (PyValue_IsPointerSpace(start_st) &&
                 PyValue_IsPointerSpace(stop_st))
        {
            /* Object bounds (None, or an object with __index__): the type's
               own slicing reads them without a slice object. */
            PyObject *start_o = PyValue_AsKnownObjectBorrow(start_st);
            PyObject *stop_o = PyValue_AsKnownObjectBorrow(stop_st);
            if (PyList_CheckExact(container)) {
                res = _PyList_BinarySlice(container, start_o, stop_o);
                goto done;
            }
            if (PyTuple_CheckExact(container)) {
                res = _PyTuple_BinarySlice(container, start_o, stop_o);
                goto done;
            }
            if (PyUnicode_CheckExact(container)) {
                res = _PyUnicode_BinarySlice(container, start_o, stop_o);
                goto done;
            }
        }
        goto generic;
done:
        return res == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res);
    }
generic:;
    PyObject *slice = _PyEval_slice_of_bounds(start_st, stop_st);
    if (slice == NULL) {
        return PyValue_NULL;
    }
    PyValue res = _PyValue_GetItem(container_st, PyValue_FromObjectBorrow(slice));
    Py_DECREF(slice);
    return res;
}

#define _PyEval_BinarySlice(V0, V1, V2) \
    (_PyEval_BinarySlice)(PyValue_Borrow(V0), PyValue_Borrow(V1), PyValue_Borrow(V2))

int (_PyEval_StoreSlice)(PyValueBorrow v_st, PyValueBorrow container_st,
                         PyValueBorrow start_st, PyValueBorrow stop_st);

/* lib/arith.rop */
static inline Py_ssize_t
_PyRop_FoldFromEnd(Py_ssize_t index, Py_ssize_t size)
{
    return index < 0 ? index + size : index;
}

/* lib/val.rop */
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

static inline Py_ssize_t
_PyRop_ScaledIndex(int64_t s)
{
    return (Py_ssize_t)Py_ARITHMETIC_RIGHT_SHIFT(int64_t, s, Py_INT_SHIFT);
}

/* displays.rop */
PyAPI_FUNC(int) _PyRop_SetAdd(PyValueBorrow set, PyValue item);
PyAPI_FUNC(int) _PyRop_DictPut(PyValueBorrow dict, PyValue key, PyValue value);
PyAPI_FUNC(int) _PyRop_ListExtend(PyValueBorrow list, PyValueBorrow it);
PyAPI_FUNC(int) _PyRop_SetUnion(PyValueBorrow set, PyValueBorrow it);
PyAPI_FUNC(int) _PyRop_DictOverlay(PyValueBorrow dict, PyValueBorrow update);
PyAPI_FUNC(int) _PyRop_MergeKeywords(PyValueBorrow fn, PyValueBorrow dict, PyValueBorrow update);
void _PyEval_rop_take_items(const _PyRopSpan *span, PyValue *vals);

/* Fast inline 2- and 3-element span item take for Build.Tuple (head carries
 * the first two element slots in C/D with first == 0, nhead == 2, fixed == 0),
 * avoiding the out-of-line _PyEval_rop_take_items() call on small tuples. */
static inline Py_ALWAYS_INLINE void
_PyRop_TakeItemsFast(const _PyRopSpan *span, PyValue *vals)
{
    if (span->first == 0 && span->nhead == 2 && span->fixed == 0 &&
        (span->count == 2 || span->count == 3))
    {
        _PyInterpreterFrame *frame = span->frame;
        int nlocals = _PyCode_IRFixed(_PyFrame_GetCode(frame));
        PyValue *slots = frame->slots;
        _PyIRWord w0 = span->head[0];
        int s0 = (int)IR_C(w0);
        int s1 = (int)IR_D(w0);
        PyValue *h0 = &slots[s0];
        PyValue *h1 = &slots[s1];
        vals[0] = s0 < nlocals ? PyValue_DUP(PyValue_Borrow(*h0))
                               : _PyFrame_TakeHome(frame, h0);
        vals[1] = s1 < nlocals ? PyValue_DUP(PyValue_Borrow(*h1))
                               : _PyFrame_TakeHome(frame, h1);
        if (span->count == 3) {
            int s2 = (int)IR_A(span->head[1]);
            PyValue *h2 = &slots[s2];
            vals[2] = s2 < nlocals ? PyValue_DUP(PyValue_Borrow(*h2))
                                   : _PyFrame_TakeHome(frame, h2);
        }
        return;
    }
    _PyEval_rop_take_items(span, vals);
}

/* Inline GC-tracking check for newly constructed 2- and 3-tuples in
 * Build.Tuple, falling back to canonical _PyRop_TupleTrack() for other sizes. */
static inline int
_PyRop_TupleItemTrackedCheck(PyValue v, bool *has_counted)
{
    _PyValue_CheckHome(v);
    assert(!PyValue_IsNull(v));
#if SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    if (_PyValue_OwnsCountNotNull(v)) {
        *has_counted = true;
        if (_PyGC_ValueMayBeTracked(PyValue_Borrow(v))) {
            return 1;
        }
    }
    return 0;
#else
    if (_PyGC_ValueMayBeTracked(PyValue_Borrow(v))) {
        return 1;
    }
    *has_counted |= PyValue_RefcountOnObject(v);
    return 0;
#endif
}

static inline Py_ALWAYS_INLINE void
_PyRop_TupleTrack_inline(PyTupleObject *tuple)
{
    Py_ssize_t n = Py_SIZE(tuple);
    if (n == 2 || n == 3) {
        PyValue *items = tuple->ob_item;
        bool has_counted = false;
        if (_PyRop_TupleItemTrackedCheck(items[0], &has_counted) ||
            _PyRop_TupleItemTrackedCheck(items[1], &has_counted) ||
            (n == 3 && _PyRop_TupleItemTrackedCheck(items[2], &has_counted)))
        {
            _PyObject_GC_TRACK(tuple);
            return;
        }
        if (!has_counted) {
            _PyObject_SetNoCountedRefs((PyObject *)tuple);
        }
        return;
    }
    (_PyRop_TupleTrack)(tuple);
}
#define _PyRop_TupleTrack(...) _PyRop_TupleTrack_inline(__VA_ARGS__)

/* Fast inline 2- and 3-element span publish for Unpack.Tuple / Unpack.List /
 * Unpack.Generic (first == 0, nhead == 1, fixed == 0, hold == NULL).  Handles
 * both local and temporary sources inline without calling out-of-line
 * _PyRop_PublishItemsOwned(), stealing items directly from uniquely owned
 * temporary exact tuples to eliminate redundant DUP+DECREF traffic. */
static inline Py_ALWAYS_INLINE bool
_PyRop_PublishItemsFast(const _PyRopSpan *d, _PyRopItems *v, PyValue own_source)
{
    assert(v->count == d->count);
    if (d->first == 0 && d->nhead == 1 && d->fixed == 0 &&
        PyValue_IsNull(v->hold) && (d->count == 2 || d->count == 3))
    {
        const PyValue *items = v->items;
        PyValue i0, i1;
        PyValue i2 = PyValue_NULL;
        bool drained = false;
        if (!PyValue_IsNull(own_source)) {
            PyObject *src_o = PyValue_IsObject(PyValue_Borrow(own_source))
                ? PyValue_AsKnownObjectBorrow(PyValue_Borrow(own_source))
                : NULL;
            if (src_o != NULL && PyTuple_CheckExact(src_o) &&
                items == _PyTuple_ITEMS(src_o) &&
                _PyObject_IsUniquelyReferenced(src_o))
            {
                PyValue *hitems = _PyTuple_ITEMS(src_o);
                i0 = hitems[0];
                hitems[0] = PyValue_NULL;
                i1 = hitems[1];
                hitems[1] = PyValue_NULL;
                if (d->count == 3) {
                    i2 = hitems[2];
                    hitems[2] = PyValue_NULL;
                }
                PyValue_CLOSE(own_source);
            }
            else {
                i0 = PyValue_DUP(PyValue_Borrow(items[0]));
                i1 = PyValue_DUP(PyValue_Borrow(items[1]));
                if (d->count == 3) {
                    i2 = PyValue_DUP(PyValue_Borrow(items[2]));
                }
                _PyRop_CloseDisplaced(own_source, &drained);
            }
        }
        else {
            i0 = PyValue_DUP(PyValue_Borrow(items[0]));
            i1 = PyValue_DUP(PyValue_Borrow(items[1]));
            if (d->count == 3) {
                i2 = PyValue_DUP(PyValue_Borrow(items[2]));
            }
        }
        _PyInterpreterFrame *frame = d->frame;
        PyValue *slots = frame->slots;
        _PyIRWord w1 = d->head[1];
        PyValue *h0 = &slots[IR_D(d->head[0])];
        PyValue old0 = *h0;
        _PyFrame_WriteHome(frame, h0, i0);
        _PyRop_CloseDisplaced(old0, &drained);
        PyValue *h1 = &slots[IR_A(w1)];
        PyValue old1 = *h1;
        _PyFrame_WriteHome(frame, h1, i1);
        _PyRop_CloseDisplaced(old1, &drained);
        if (d->count == 3) {
            PyValue *h2 = &slots[IR_B(w1)];
            PyValue old2 = *h2;
            _PyFrame_WriteHome(frame, h2, i2);
            _PyRop_CloseDisplaced(old2, &drained);
        }
        return drained;
    }
    return _PyRop_PublishItems(d, v, own_source);
}

/* items.rop */
PYJIT_EXTERN(PyValue)
_PyRop_Subscript(PyValueBorrow container, PyValueBorrow key);
PYJIT_EXTERN(int)
_PyRop_SetItem(PyValueBorrow container, PyValueBorrow key, PyValueBorrow value);
PYJIT_EXTERN(int)
_PyRop_DelItem(PyValueBorrow container, PyValueBorrow key);
PYJIT_EXTERN(PyValue)
_PyRop_BinarySlice(PyValueBorrow container, PyValueBorrow start, PyValueBorrow stop);
PYJIT_EXTERN(int)
_PyRop_StoreSlice(PyValueBorrow container, PyValueBorrow start, PyValueBorrow stop,
                  PyValueBorrow value);

static inline bool
_PyRop_CompactAsciiStr(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)) {
        return false;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(v);
    return PyUnicode_CheckExact(o) && PyUnicode_IS_COMPACT_ASCII(o);
}

static inline bool
_PyRop_StrInBounds(PyValueBorrow v, PyValueBorrow k)
{
    Py_ssize_t index = PyValue_InlineInt64(k);
    return 0 <= index && index < PyUnicode_GET_LENGTH(PyValue_AsKnownObjectBorrow(v));
}

static inline PyValueBorrow
_PyRop_AsciiCharAt(PyASCIIObject *s, Py_ssize_t index)
{
    uint8_t c = PyUnicode_1BYTE_DATA((PyObject *)s)[index];
    assert(c < 128);
    return _PyValue_FromImmortalNonNumberBorrow(
        (PyObject *)&_Py_SINGLETON(strings).ascii[c]);
}

PYJIT_EXTERN(PyValueBorrow)
_PyRop_UnicodeAsciiChar(PyValueBorrow v, PyValueBorrow k);

PYJIT_EXTERN(bool)
_PyRop_DictSubscriptSlot(PyValueBorrow v);

PYJIT_EXTERN(bool)
_PyRop_DictAssignSlot(PyValueBorrow v);

PYJIT_EXTERN(bool)
_PyRop_DictFirstProbe(PyValueBorrow v, PyValueBorrow k, PyValueBorrow *out);

PYJIT_EXTERN(PyValue)
_PyRop_ListSlice(PyValueBorrow v, PyValueBorrow s);

PYJIT_EXTERN(int)
_PyRop_DictStore(PyValueBorrow v, PyValueBorrow k, PyValueBorrow x);

PyAPI_FUNC(PyValue) _PyRop_SliceFromParts(PyValue *parts, Py_ssize_t n);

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
    uint32_t want = FT_ATOMIC_LOAD_UINT32_RELAXED(ht->_spec_cache.getitem_version);
    if (getitem == NULL ||
        !_PyFunction_IsVersionValid(want) ||
        getitem->func_version != want)
    {
        return NULL;
    }
    return getitem;
}

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyRop_PushGetItem(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   PyValue container, PyValue sub);

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyRop_PushBinary(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  const _PyFbBinary *fb, PyValueBorrow lhs, PyValueBorrow rhs);

PYJIT_EXTERN(void)
_PyRop_SetAttrErrorContext(PyValueBorrow owner, PyObject *name);

PYJIT_EXTERN(bool)
_PyRop_BinarySavedReady(PyThreadState *tstate, _PyInstr *site);

PYJIT_EXTERN(void)
_PyRop_SaveBinaryOperands(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          _PyInstr *site, PyValueBorrow lhs, PyValueBorrow rhs);

PYJIT_EXTERN(void)
_PyRop_DropBinaryOperands(PyThreadState *tstate, _PyInterpreterFrame *frame);

PYJIT_EXTERN(PyValue)
_PyRop_BinaryAfterFirstSaved(PyThreadState *tstate, _PyInterpreterFrame *frame,
                             _PyInstr *site, uint32_t op);


/* iteration.rop */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_OpenIter(_PyInterpreterFrame *frame, PyValueBorrow source, uint32_t mode);
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_ForIterStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   PyValueBorrow iter, PyValueBorrow cursor, PyValue *next);

PYJIT_EXTERN(bool)
_PyRop_IterByIndex(PyValueBorrow v);
static inline Py_ALWAYS_INLINE bool
_PyRop_IterByIndex_inline(PyValueBorrow v)
{
    return _PyType_IteratesByIndex(PyValue_TYPE(v));
}
#define _PyRop_IterByIndex(...) _PyRop_IterByIndex_inline(__VA_ARGS__)

PYJIT_EXTERN(bool)
_PyRop_IterSelf(PyValueBorrow v);
static inline Py_ALWAYS_INLINE bool
_PyRop_IterSelf_inline(PyValueBorrow v)
{
    return PyValue_TYPE(v)->tp_iter == PyObject_SelfIter;
}
#define _PyRop_IterSelf(...) _PyRop_IterSelf_inline(__VA_ARGS__)

PYJIT_EXTERN(bool)
_PyRop_ExactRangeIter(PyValueBorrow v);
static inline Py_ALWAYS_INLINE bool
_PyRop_ExactRangeIter_inline(PyValueBorrow v)
{
    if (!_PyRop_IsObject(v)
        || Py_TYPE(PyValue_AsKnownObjectBorrow(v)) != &PyRangeIter_Type) {
        return false;
    }
#ifdef Py_GIL_DISABLED
    return _PyObject_IsUniquelyReferenced(PyValue_AsKnownObjectBorrow(v));
#else
    return true;
#endif
}
#define _PyRop_ExactRangeIter(...) _PyRop_ExactRangeIter_inline(__VA_ARGS__)

PYJIT_EXTERN(bool)
_PyRop_PairIdle(const PyObject *pair);
static inline Py_ALWAYS_INLINE bool
_PyRop_PairIdle_inline(const PyObject *pair)
{
    return _PyObject_IsUniquelyReferenced((PyObject *)pair);
}
#define _PyRop_PairIdle(...) _PyRop_PairIdle_inline(__VA_ARGS__)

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

PYJIT_EXTERN(bool)
_PyRop_HasIternextValue(PyValueBorrow v);
static inline Py_ALWAYS_INLINE bool
_PyRop_HasIternextValue_inline(PyValueBorrow v)
{
    return _PyRop_IsObject(v)
        && _PyType_VALUE_SLOT(Py_TYPE(PyValue_AsKnownObjectBorrow(v)), iternext) != NULL;
}
#define _PyRop_HasIternextValue(...) _PyRop_HasIternextValue_inline(__VA_ARGS__)

Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_IndexedStep(PyValueBorrow iter, PyValueBorrow cursor, PyValue *next);
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SlotStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow iter);
Py_NO_INLINE PyAPI_FUNC(void)
_PyRop_DictSizeChangedErr(void);
Py_NO_INLINE PyAPI_FUNC(void)
_PyRop_SetSizeChangedErr(void);
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_DictMaterializeIter(PyDictObject *d, Py_ssize_t pos, Py_ssize_t exp_used,
                           uint32_t kind, PyValue *out_iter);
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SetScanStep(PyValueBorrow set_val, Py_ssize_t pos, Py_ssize_t exp_used,
                   PyValue *next);
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_SetMaterializeIter(PyValueBorrow set_val, Py_ssize_t pos,
                          Py_ssize_t exp_used, PyValue *out_iter);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_StopIterationEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          _PyInstr *site, PyValueBorrow receiver,
                          PyValue value);

PYJIT_EXTERN(bool)
_PyRop_ExactGeneratorIter(PyValueBorrow receiver);
static inline Py_ALWAYS_INLINE bool
_PyRop_ExactGeneratorIter_inline(PyValueBorrow receiver)
{
    return _PyRop_IsObject(receiver) &&
        !_PyInterpreterState_CallsHooked(_PyInterpreterState_GET()) &&
        Py_TYPE(PyValue_AsKnownObjectBorrow(receiver)) == &PyGen_Type;
}
#define _PyRop_ExactGeneratorIter(...) _PyRop_ExactGeneratorIter_inline(__VA_ARGS__)

PYJIT_EXTERN(bool)
_PyRop_ClaimForGenerator(PyThreadState *tstate, PyValueBorrow receiver);

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyRop_EnterForClaimed(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValueBorrow receiver);

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyRop_EnterForGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValueBorrow receiver);
#if IR_OBSERVING
static inline _PyInterpreterFrame *
_PyRop_EnterForGenerator_observing(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                   PyValueBorrow receiver)
{
    PyGenObject *gen = (PyGenObject *)PyValue_AsKnownObjectBorrow(receiver);
    if (!gen_claim(tstate, gen)) {
        return NULL;
    }
    _PyInterpreterFrame *child = _PyRop_LinkFrame(tstate, frame, gen);
    _PyFrame_SetReturnValue(child, PyValue_None);
    return child;
}
#  define _PyRop_EnterForGenerator(tstate, frame, receiver) \
    _PyRop_EnterForGenerator_observing((tstate), (frame), (receiver))
#endif

/* numeric.rop */
PyAPI_FUNC(PyValue) _PyRop_UnaryOp(uint32_t op, PyValue x);
PyAPI_FUNC(PyValue) _PyRop_AppendText(PyValue left, PyValueBorrow right);

/* patterns.rop */
PyAPI_FUNC(PyValue) _PyRop_ValueLength(PyValueBorrow v);
PyAPI_FUNC(bool) _PyRop_TypeHasFlag(uint32_t kind, PyValueBorrow v);
PyAPI_FUNC(PyValue) _PyRop_MatchClass(uint16_t count, PyValueBorrow subject, PyValueBorrow type,
                                      PyValueBorrow names);
PyAPI_FUNC(PyValue) _PyRop_MatchKeys(PyValueBorrow subject, PyValueBorrow keys);

/* text.rop */
PyAPI_FUNC(PyValue) _PyRop_ConvertValue(uint32_t kind, PyValueBorrow v);
PyAPI_FUNC(PyValue) _PyRop_FormatPlain(PyValueBorrow v);
PyAPI_FUNC(PyValue) _PyRop_FormatValue(PyValueBorrow v, PyValueBorrow spec);

/* truth.rop */
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_JumpEvent(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site);

PYJIT_EXTERN(bool)
_PyRop_GoesBack(_PyInstr *site, _PyInstr *target);
static inline Py_ALWAYS_INLINE bool
_PyRop_GoesBack_inline(_PyInstr *site, _PyInstr *target)
{
    return target <= site;
}
#define _PyRop_GoesBack(...) _PyRop_GoesBack_inline(__VA_ARGS__)

/* values.rop */
PyAPI_FUNC(void) _PyRop_UnboundLocal(_PyInterpreterFrame *frame, uint16_t slot);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_ROP_EXTERNS_OPS_H */
