/*
 * Owns arithmetic, container, iteration, and slicing ROP leaf declarations and helpers.
 * Layer 1 — runtime leaf interface backing numeric, item, iteration, display, and pattern .rop files.
 * Invariant — every fast inline path either returns an owned PyValue or falls back cleanly with error state intact.
 * Excludes out-of-line operator leaves, which live in Python/rop_externs_ops.c.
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

/* items.rop */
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

static inline PyValueBorrow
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
_PyRop_DictFirstProbe(PyValueBorrow v, PyValueBorrow k, PyValueBorrow *out)
{
    PyValueBorrow hit = _PyDict_TryGetFastBorrow(v, k);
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

static inline _PyInterpreterFrame *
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


/* iteration.rop */
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_OpenIter(_PyInterpreterFrame *frame, PyValueBorrow source, uint32_t mode);
Py_NO_INLINE PyAPI_FUNC(_PyStatusValue)
_PyRop_ForIterStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   PyValueBorrow iter, PyValueBorrow cursor, PyValue *next);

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
    return _PyObject_IsUniquelyReferenced(PyValue_AsKnownObjectBorrow(v));
#else
    return true;
#endif
}

static inline bool
_PyRop_PairIdle(const PyObject *pair)
{
    return _PyObject_IsUniquelyReferenced((PyObject *)pair);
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

static inline bool
_PyRop_ExactGeneratorIter(PyValueBorrow receiver)
{
    return _PyRop_IsObject(receiver) &&
        !_PyInterpreterState_CallsHooked(_PyInterpreterState_GET()) &&
        Py_TYPE(PyValue_AsKnownObjectBorrow(receiver)) == &PyGen_Type;
}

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

static inline bool
_PyRop_GoesBack(_PyInstr *site, _PyInstr *target)
{
    return target <= site;
}

/* values.rop */
PyAPI_FUNC(void) _PyRop_UnboundLocal(_PyInterpreterFrame *frame, uint16_t slot);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_ROP_EXTERNS_OPS_H */
