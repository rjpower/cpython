/*
 * Static assertions, span/source views, and inline row helpers bridging
 * Python/register_ops/ row bodies to CPython object and frame internals.
 *
 * Row-facing enum values and bitmasks (e.g., _Py_FB_READ_SHAPE, NB_* numeric
 * codes, eval-breaker masks) are statically asserted against Include/opcode.h
 * and pycore_ir.h. Code generation of row handlers lives in
 * Tools/cases_generator/.
 */

#ifndef Py_INTERNAL_ROP_ROWS_H
#define Py_INTERNAL_ROP_ROWS_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_cell.h"         // _PyCell_GetValue()
#include "pycore_ceval.h"         // _PyEval_LoadGlobalValue()
#include "pycore_code.h"          // _PyBinaryOp_ExtendDescr()
#include "pycore_feedback.h"      // _PyFbBinary
#include "pycore_finalizer_queue.h" // _PyValue_XCloseDraining()
#include "pycore_interpframe.h"   // _PyFrame_TakeHome()
#include "pycore_list.h"          // _PyList_ITEMS()
#include "pycore_methodobject.h"  // PyCFunctionObject
#include "pycore_object.h"        // _PyObject_IsUniquelyReferenced()
#include "pycore_value.h"         // PyValue
#include "pycore_opcode_utils.h"  // NUM_COMMON_CONSTANTS
#include "pycore_rop_bind.h"      // _PyRop_CallBound1()
#include "pycore_rop_metadata.h"  // ROP_RELATION_LT and the other declared enums
#include "pycore_pystate.h"       // _PyInterpreterState_GET()
#include "pycore_runtime_structs.h" // _PY_NSMALLPOSINTS
#include "pycore_tuple.h"         // PyTuple_GET_VALUE()
#include "pycore_typeobject.h"    // _PyType_HasObjectClass()
#include "pycore_dict.h"          // _PyDict_ContainsValue()
#include "pycore_setobject.h"     // _PySet_Contains()
#include "pycore_unicodeobject.h" // _PyUnicode_Equal()
#include "pycore_value_slots.h"   // _PyType_VALUE_SLOT()

/* Binary's op operand is BINARY_OP's oparg, so the declared Numeric enum
 * numbers its members as Include/opcode.h numbers NB_*. */
static_assert(ROP_FBREAD_SHAPE == _Py_FB_READ_SHAPE, "FbRead SHAPE");
/* frame.EventsPending tests the event bits of the eval breaker */
static_assert(_PY_EVAL_EVENTS_MASK == 2047, "frame.EventsPending's mask");
/* frame.FinalizersPending tests the finalizer queue's pending bit */
static_assert(_PY_FINALIZERS_PENDING_BIT == 512, "frame.FinalizersPending's bit");
static_assert(ROP_NUMERIC_NB_ADD == NB_ADD, "Numeric NB_ADD");
static_assert(ROP_NUMERIC_NB_AND == NB_AND, "Numeric NB_AND");
static_assert(ROP_NUMERIC_NB_FLOOR_DIVIDE == NB_FLOOR_DIVIDE, "Numeric NB_FLOOR_DIVIDE");
static_assert(ROP_NUMERIC_NB_LSHIFT == NB_LSHIFT, "Numeric NB_LSHIFT");
static_assert(ROP_NUMERIC_NB_MATRIX_MULTIPLY == NB_MATRIX_MULTIPLY, "Numeric NB_MATRIX_MULTIPLY");
static_assert(ROP_NUMERIC_NB_MULTIPLY == NB_MULTIPLY, "Numeric NB_MULTIPLY");
static_assert(ROP_NUMERIC_NB_REMAINDER == NB_REMAINDER, "Numeric NB_REMAINDER");
static_assert(ROP_NUMERIC_NB_OR == NB_OR, "Numeric NB_OR");
static_assert(ROP_NUMERIC_NB_POWER == NB_POWER, "Numeric NB_POWER");
static_assert(ROP_NUMERIC_NB_RSHIFT == NB_RSHIFT, "Numeric NB_RSHIFT");
static_assert(ROP_NUMERIC_NB_SUBTRACT == NB_SUBTRACT, "Numeric NB_SUBTRACT");
static_assert(ROP_NUMERIC_NB_TRUE_DIVIDE == NB_TRUE_DIVIDE, "Numeric NB_TRUE_DIVIDE");
static_assert(ROP_NUMERIC_NB_XOR == NB_XOR, "Numeric NB_XOR");
static_assert(ROP_NUMERIC_NB_INPLACE_ADD == NB_INPLACE_ADD, "Numeric NB_INPLACE_ADD");
static_assert(ROP_NUMERIC_NB_INPLACE_AND == NB_INPLACE_AND, "Numeric NB_INPLACE_AND");
static_assert(ROP_NUMERIC_NB_INPLACE_FLOOR_DIVIDE == NB_INPLACE_FLOOR_DIVIDE, "Numeric NB_INPLACE_FLOOR_DIVIDE");
static_assert(ROP_NUMERIC_NB_INPLACE_LSHIFT == NB_INPLACE_LSHIFT, "Numeric NB_INPLACE_LSHIFT");
static_assert(ROP_NUMERIC_NB_INPLACE_MATRIX_MULTIPLY == NB_INPLACE_MATRIX_MULTIPLY, "Numeric NB_INPLACE_MATRIX_MULTIPLY");
static_assert(ROP_NUMERIC_NB_INPLACE_MULTIPLY == NB_INPLACE_MULTIPLY, "Numeric NB_INPLACE_MULTIPLY");
static_assert(ROP_NUMERIC_NB_INPLACE_REMAINDER == NB_INPLACE_REMAINDER, "Numeric NB_INPLACE_REMAINDER");
static_assert(ROP_NUMERIC_NB_INPLACE_OR == NB_INPLACE_OR, "Numeric NB_INPLACE_OR");
static_assert(ROP_NUMERIC_NB_INPLACE_POWER == NB_INPLACE_POWER, "Numeric NB_INPLACE_POWER");
static_assert(ROP_NUMERIC_NB_INPLACE_RSHIFT == NB_INPLACE_RSHIFT, "Numeric NB_INPLACE_RSHIFT");
static_assert(ROP_NUMERIC_NB_INPLACE_SUBTRACT == NB_INPLACE_SUBTRACT, "Numeric NB_INPLACE_SUBTRACT");
static_assert(ROP_NUMERIC_NB_INPLACE_TRUE_DIVIDE == NB_INPLACE_TRUE_DIVIDE, "Numeric NB_INPLACE_TRUE_DIVIDE");
static_assert(ROP_NUMERIC_NB_INPLACE_XOR == NB_INPLACE_XOR, "Numeric NB_INPLACE_XOR");

/* An arm's operand (a B) is an object exactly when it is in pointer space:
 * it is never NULL, and the other words below Py_PTR_LIMIT that
 * PyValue_IsObject() rejects are a debug build's PyValue_Wrap() pointers,
 * which no operand holds.  The rows test their B operands with this, as the
 * is_object primitive does (Python/register_ops/lib/val.rop). */
static inline bool
_PyRop_IsObject(PyValueBorrow v)
{
    assert(!PyValue_IsNull(v));
    assert(PyValue_IsPointerSpace(v) == (bool)PyValue_IsObject(v));
    return PyValue_IsPointerSpace(v);
}
#define _PyRop_IsObject(V0) (_PyRop_IsObject)(PyValue_Borrow(V0))

/* The C bodies of the call-boundary rows of Python/register_ops/lib/call.rop.
 * The generated handlers build the arguments from the word: a `Span<Src>`
 * is the homes and local flags of the listed operands, in order. */

#define _PY_ROP_MAX_SRCS 4

typedef struct {
    _PyInterpreterFrame *frame;
    uint8_t n;
    uint8_t local[_PY_ROP_MAX_SRCS];
    PyValue *home[_PY_ROP_MAX_SRCS];
} _PyRopSrcs;

/* A span operand of the instruction whose head is head: count homes from
 * element first of the word's spans, with the constant geometry of the
 * arm's layout (pycore_ir.h, _PyIR_SpanElementAt()), which the generated
 * handler gives as literals */
typedef struct {
    _PyInterpreterFrame *frame;
    const _PyIRWord *head;
    int first;
    int count;
    int nhead;
    int fixed;
} _PyRopSpan;

/* The frame index of home i of a span */
static inline Py_ALWAYS_INLINE int
_PyRopSpan_Slot(const _PyRopSpan *span, int i)
{
    return _PyIR_SpanElementAt(span->head, span->nhead, span->fixed,
                               span->first + i);
}

/* The rows of the Move arms, in ceval.c */
PyAPI_FUNC(void) _PyFrame_ApplyRecipe(_PyInterpreterFrame *frame,
                                      const int32_t *recipe);
PyAPI_FUNC(void) _PyRop_MoveInOrder(const _PyRopSpan *d, const _PyRopSpan *s);
PyAPI_FUNC(void) _PyRop_RotateHomes(_PyInterpreterFrame *frame,
                                    const _PyRopSpan *homes);
PyAPI_FUNC(void) _PyRop_CloseSpan(const _PyRopSpan *s);
PyAPI_FUNC(void) _PyRop_CopyHomes(const _PyRopSpan *d, const _PyRopSpan *s);

/* Build, AddElement, AddEntry, UpdateContainer and MergeKeywords, in ceval.c */
PyAPI_FUNC(PyValue) _PyRop_BuildList(PyValue *vals, Py_ssize_t n);
PyAPI_FUNC(PyValue) _PyRop_BuildSet(PyValue *vals, Py_ssize_t n);
PyAPI_FUNC(PyValue) _PyRop_BuildMap(PyValue *vals, Py_ssize_t n);
/* BuildText, in ceval.c */
PyAPI_FUNC(PyValue) _PyRop_JoinText(PyValue *vals, Py_ssize_t n);
PyAPI_FUNC(PyValue) _PyRop_BuildInterpolation(PyValueBorrow value, PyValueBorrow text,
                                              uint8_t flags);
PyAPI_FUNC(PyValue) _PyRop_BuildInterpolationFormat(PyValueBorrow value, PyValueBorrow text,
                                                    PyValueBorrow format, uint8_t flags);
PyAPI_FUNC(PyValue) _PyRop_BuildTemplate(PyValueBorrow strings,
                                         PyValueBorrow interpolations);
PyAPI_FUNC(int) _PyRop_ListAppend(PyValueBorrow list, PyValue item);
PyAPI_FUNC(int) _PyRop_SetAdd(PyValueBorrow set, PyValue item);
PyAPI_FUNC(int) _PyRop_DictPut(PyValueBorrow dict, PyValue key, PyValue value);
PyAPI_FUNC(int) _PyRop_ListExtend(PyValueBorrow list, PyValueBorrow iterable);
PyAPI_FUNC(int) _PyRop_SetUnion(PyValueBorrow set, PyValueBorrow iterable);
PyAPI_FUNC(int) _PyRop_DictOverlay(PyValueBorrow dict, PyValueBorrow update);
PyAPI_FUNC(int) _PyRop_MergeKeywords(PyValueBorrow fn, PyValueBorrow dict, PyValueBorrow update);

/* A Span<O> value: `count` items that a publish `d[] = v` writes into the
 * homes of d.  For exact tuples/lists up to _PY_ROP_PARK elements, `items`
 * borrows the container's ob_item array (`hold == PyValue_NULL`); for wider
 * sequences or iterables, `hold` owns either a private staging tuple or a
 * reference to the source tuple until `_PyRop_PublishItems()` transfers or
 * duplicates the elements and releases `hold`. */
typedef struct {
    const PyValue *items;
    PyValue hold;
    Py_ssize_t count;
} _PyRopItems;

PyAPI_FUNC(PyObject *) _PyRop_StageIterable(PyValueBorrow source, int before,
                                             int after, Py_ssize_t count);
PyAPI_FUNC(PyObject *) _PyRop_CopyList(PyValueBorrow source, Py_ssize_t n);

/* obj.TupleSpan: the n items of the tuple, its own array, nothing held */
static inline Py_ALWAYS_INLINE _PyRopItems
_PyRop_TupleSpan(PyTupleObject *t, Py_ssize_t n)
{
    assert(PyTuple_GET_SIZE(t) == n);
    return (_PyRopItems){_PyTuple_ITEMS(t), PyValue_NULL, n};
}

/* obj.ListSpan: the n items of the list, its own array, nothing held: no
 * Python code runs until a displaced owner hits refcount 0, at which point
 * _PyRop_PublishItemsSequential() duplicates remaining elements before
 * draining finalizers. */
static inline Py_ALWAYS_INLINE _PyRopItems
_PyRop_ListSpan(PyListObject *l, Py_ssize_t n)
{
    assert(PyList_GET_SIZE(l) == n);
    return (_PyRopItems){_PyList_ITEMS(l), PyValue_NULL, n};
}

/* The items of an exact tuple wider than _PY_ROP_PARK, held by a reference
 * to the tuple until _PyRop_PublishItemsOwned() secures independent element
 * references and releases the hold before publishing destinations. */
static inline Py_ALWAYS_INLINE _PyRopItems
_PyRop_TupleItemsHeld(PyValueBorrow v, Py_ssize_t n)
{
    PyObject *seq_o = PyValue_AsKnownObjectBorrow(v);
    assert(PyTuple_CheckExact(seq_o) && PyTuple_GET_SIZE(seq_o) == n);
    assert(n > _PY_ROP_PARK);
    return (_PyRopItems){_PyTuple_ITEMS(seq_o), PyValue_FromNonNumberSteal(Py_NewRef(seq_o)), n};
}

/* The rows that unpack an iterable are inline and their out-of-line parts
 * (_PyRop_StageIterable(), _PyRop_CopyList()) return the staged tuple, so
 * the items stay in the arm's registers: an arm that passed their address
 * to an out-of-line function would need the stack protector.  0 with the
 * count items of staged, or -1 when staging failed, the exception set. */
static inline Py_ALWAYS_INLINE int
_PyRop_StagedItems(PyObject *staged, Py_ssize_t count, _PyRopItems *out)
{
    if (staged == NULL) {
        return -1;
    }
    assert(PyTuple_GET_SIZE(staged) == count);
    *out = (_PyRopItems){_PyTuple_ITEMS(staged), PyValue_FromNonNumberSteal(staged), count};
    return 0;
}

/* Unpack's generic arm: the n values of any iterable, in a new tuple */
static inline Py_ALWAYS_INLINE int
_PyRop_UnpackIterable(PyValueBorrow source, Py_ssize_t n, _PyRopItems *out)
{
    return _PyRop_StagedItems(
        _PyRop_StageIterable(source, (int)n, -1, n),
        n, out);
}

/* UnpackStar: before values, a list of the rest, then after values */
static inline Py_ALWAYS_INLINE int
_PyRop_UnpackStar(PyValueBorrow source, uint16_t shape, _PyRopItems *out)
{
    int before = shape & 0xFF, after = (int)(shape >> 8);
    Py_ssize_t count = before + 1 + after;
    return _PyRop_StagedItems(
        _PyRop_StageIterable(source, before, after, count), count, out);
}

/* A copy of the n items of the exact list of the source (obj.ListItems), in
 * its critical section: 0 with the items, 1 when the length is not n any
 * more (nothing held, no exception), -1 when the copy failed */
static inline Py_ALWAYS_INLINE int
_PyRop_ListCopyItems(PyValueBorrow source, Py_ssize_t n, _PyRopItems *out)
{
    PyObject *copy = _PyRop_CopyList(source, n);
    if (copy == NULL) {
        return PyErr_Occurred() ? -1 : 1;
    }
    *out = (_PyRopItems){_PyTuple_ITEMS(copy), PyValue_FromNonNumberSteal(copy), n};
    return 0;
}

/* Sequential tail of a borrowed local-source span publish whose element i
 * displaced `last`, a value that _PyValue_DropNoDealloc() left with refcount 0.
 * Duplicate items[i+1..count-1] onto the stack before closing `last` so a
 * finalizer that frees a displaced local source or mutates a source list
 * cannot invalidate them, then publish each remaining target sequentially. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
static Py_NO_INLINE void
_PyRop_PublishItemsSequential(_PyInterpreterFrame *frame, const _PyIRWord *head,
                              int first, int count, int nhead, int fixed,
                              const PyValue *items, int i, PyValue last)
{
    _PyRopSpan d = {frame, head, first, count, nhead, fixed};
    _PyValue_RestoreLast(last);
    assert(count <= _PY_ROP_PARK);
    PyValue rem[_PY_ROP_PARK];
    for (int k = i + 1; k < count; k++) {
        rem[k - (i + 1)] = PyValue_DUP(PyValue_Borrow(items[k]));
    }
    _PyValue_XCloseDraining(last);
    for (int k = i + 1; k < count; k++) {
        PyValue *home = &frame->slots[_PyRopSpan_Slot(&d, k)];
        PyValue old = *home;
        _PyFrame_WriteHome(frame, home, rem[k - (i + 1)]);
        _PyValue_XCloseDraining(old);
    }
}

/* Publish a span when a staging/held tuple (`hold`) or a temporary source
 * (`own_source`) must be retired before destination assignments/finalizers.
 * For `count <= _PY_ROP_PARK`, transfer/duplicate into stack storage, release
 * `hold` first, then close `own_source` (draining), then publish targets
 * sequentially.  For wider spans, close `own_source` first, then either steal
 * elements one-by-one from a uniquely owned staging tuple (clearing each slot
 * before closing the displaced destination so neither finalizers nor duplicate
 * targets observe an extra hold reference) or copy into a temporary heap array
 * and release a shared `hold` before publishing. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
static Py_NO_INLINE void
_PyRop_PublishItemsOwned(_PyInterpreterFrame *frame, const _PyIRWord *head,
                         int first, int count, int nhead, int fixed,
                         const PyValue *items, PyValue hold,
                         PyValue own_source)
{
    _PyRopSpan d = {frame, head, first, count, nhead, fixed};
    if (count <= _PY_ROP_PARK) {
        PyValue buf[_PY_ROP_PARK];
        PyObject *hold_obj = PyValue_IsObject(PyValue_Borrow(hold))
            ? PyValue_AsKnownObjectBorrow(PyValue_Borrow(hold))
            : NULL;
        if (hold_obj != NULL && PyTuple_CheckExact(hold_obj) &&
            _PyObject_IsUniquelyReferenced(hold_obj))
        {
            PyValue *hitems = _PyTuple_ITEMS(hold_obj);
            for (int k = 0; k < count; k++) {
                buf[k] = hitems[k];
                hitems[k] = PyValue_NULL;
            }
            PyValue_CLOSE(hold);
        }
        else {
            for (int k = 0; k < count; k++) {
                buf[k] = PyValue_DUP(PyValue_Borrow(items[k]));
            }
            _PyValue_XCloseDraining(hold);
        }
        _PyValue_XCloseDraining(own_source);
        for (int k = 0; k < count; k++) {
            PyValue *home = &frame->slots[_PyRopSpan_Slot(&d, k)];
            PyValue old = *home;
            _PyFrame_WriteHome(frame, home, buf[k]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(old))) {
                _PyValue_RestoreLast(old);
                _PyValue_XCloseDraining(old);
            }
        }
        return;
    }

    assert(!PyValue_IsNull(hold));
    _PyValue_XCloseDraining(own_source);
    PyObject *hold_obj = PyValue_IsObject(PyValue_Borrow(hold))
        ? PyValue_AsKnownObjectBorrow(PyValue_Borrow(hold))
        : NULL;
    if (hold_obj != NULL && PyTuple_CheckExact(hold_obj) &&
        _PyObject_IsUniquelyReferenced(hold_obj))
    {
        PyValue *hitems = _PyTuple_ITEMS(hold_obj);
        for (int k = 0; k < count; k++) {
            PyValue val = hitems[k];
            hitems[k] = PyValue_NULL;
            PyValue *home = &frame->slots[_PyRopSpan_Slot(&d, k)];
            PyValue old = *home;
            _PyFrame_WriteHome(frame, home, val);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(old))) {
                _PyValue_RestoreLast(old);
                _PyValue_XCloseDraining(old);
            }
        }
        PyValue_CLOSE(hold);
        return;
    }

    PyValue *buf = (PyValue *)PyMem_Malloc((size_t)count * sizeof(PyValue));
    if (buf != NULL) {
        for (int k = 0; k < count; k++) {
            buf[k] = PyValue_DUP(PyValue_Borrow(items[k]));
        }
        _PyValue_XCloseDraining(hold);
        for (int k = 0; k < count; k++) {
            PyValue *home = &frame->slots[_PyRopSpan_Slot(&d, k)];
            PyValue old = *home;
            _PyFrame_WriteHome(frame, home, buf[k]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(old))) {
                _PyValue_RestoreLast(old);
                _PyValue_XCloseDraining(old);
            }
        }
        PyMem_Free(buf);
        return;
    }

    /* Extreme OOM fallback when duplicating a wide shared tuple fails. */
    for (int k = 0; k < count; k++) {
        PyValue *home = &frame->slots[_PyRopSpan_Slot(&d, k)];
        PyValue old = *home;
        _PyFrame_WriteHome(frame, home, PyValue_DUP(PyValue_Borrow(items[k])));
        if (Py_UNLIKELY(_PyValue_DropNoDealloc(old))) {
            _PyValue_RestoreLast(old);
            _PyValue_XCloseDraining(old);
        }
    }
    _PyValue_XCloseDraining(hold);
}

/* The publish `d[] = v` of a Span<O>: item i goes to home i of d, straight
 * through the word's element fields with the arm's constant layout (the
 * head's elements, then four to an operand word), and the value each home
 * held loses its count at once.  When a staging/held tuple (`v->hold`) or a
 * temporary source (`own_source`) is present, _PyRop_PublishItemsOwned()
 * retires them before destination finalizers can observe them.  Otherwise
 * (local exact tuple/list up to _PY_ROP_PARK), if any displaced value hits
 * refcount 0, _PyRop_PublishItemsSequential() finishes sequentially. */
static inline Py_ALWAYS_INLINE void
_PyRop_PublishItems(const _PyRopSpan *d, _PyRopItems *v, PyValue own_source)
{
    assert(v->count == d->count);
    assert(d->count <= _PY_ROP_PARK || !PyValue_IsNull(v->hold));
    if (Py_UNLIKELY(!PyValue_IsNull(v->hold) || !PyValue_IsNull(own_source))) {
        _PyRop_PublishItemsOwned(d->frame, d->head, d->first, d->count,
                                 d->nhead, d->fixed, v->items, v->hold,
                                 own_source);
        v->hold = PyValue_NULL;
        return;
    }
    PyValue *homes = d->frame->slots;
    int i = 0;
    int j = d->first;
    /* The head's fields, the last nhead of its four */
    for (; i < d->count && j < d->nhead; i++, j++) {
        PyValue *home = &homes[_PyIR_SpanElementAt(d->head, d->nhead, d->fixed, j)];
        PyValue old = *home;
        _PyFrame_WriteHome(d->frame, home, PyValue_DUP(PyValue_Borrow(v->items[i])));
        if (_PyValue_DropNoDealloc(old)) {
            _PyRop_PublishItemsSequential(d->frame, d->head, d->first, d->count,
                                          d->nhead, d->fixed, v->items, i, old);
            return;
        }
    }
    /* The operand words: one load for four fields */
    int k = j - d->nhead;
    const _PyIRWord *w = d->head + 1 + d->fixed + k / IR_OPERANDS_PER_WORD;
    int left = 0;
    uint64_t fields = 0;
    if (i < d->count && k % IR_OPERANDS_PER_WORD) {
        left = IR_OPERANDS_PER_WORD - k % IR_OPERANDS_PER_WORD;
        fields = *w++ >> (16 + 12 * (k % IR_OPERANDS_PER_WORD));
    }
    for (; i < d->count; i++) {
        if (left == 0) {
            fields = *w++ >> 16;
            left = IR_OPERANDS_PER_WORD;
        }
        PyValue *home = &homes[fields & IR_FIELD_MAX];
        fields >>= 12;
        left--;
        PyValue old = *home;
        _PyFrame_WriteHome(d->frame, home, PyValue_DUP(PyValue_Borrow(v->items[i])));
        if (_PyValue_DropNoDealloc(old)) {
            _PyRop_PublishItemsSequential(d->frame, d->head, d->first, d->count,
                                          d->nhead, d->fixed, v->items, i, old);
            return;
        }
    }
}

/* The sources of a span operand (at most four), for a call that reads them */
PyAPI_FUNC(_PyRopSrcs) _PyRop_SrcsOfSpan(const _PyRopSpan *span);

/* The failure of a call: each temporary source, in the order listed, is
 * taken out of its home and closed with the pending exception set aside. */
static inline void
_PyRop_RetireFailedSrcs(const _PyRopSrcs *s)
{
    PyObject *exc = PyErr_GetRaisedException();
    for (int i = 0; i < s->n; i++) {
        if (!s->local[i]) {
            PyValue_XCLOSE(_PyFrame_TakeHome(s->frame, s->home[i]));
        }
    }
    PyErr_SetRaisedException(exc);
}

/* The temporary sources of a span, taken out of their homes and closed;
 * out of line, as the rows that took the parts closed them */
PyAPI_FUNC(void) _PyRop_RetireSources(const _PyRopSpan *span);

static inline void
_PyRop_RetireFailedSpan(const _PyRopSpan *span)
{
    _PyRopSrcs s = _PyRop_SrcsOfSpan(span);
    _PyRop_RetireFailedSrcs(&s);
}

/* The sources of a failed call are the listed operands or a span */
#define _PyRop_RetireFailedCall(S) \
    _Generic((S), \
        const _PyRopSpan *: _PyRop_RetireFailedSpan, \
        _PyRopSpan *: _PyRop_RetireFailedSpan, \
        default: _PyRop_RetireFailedSrcs)(S)

/* GlobalRead: the name in the frame's globals, then its builtins; an owned
 * value, or PyValue_NULL with an exception set */
static inline PyValue
_PyRop_LoadGlobal(_PyInterpreterFrame *frame, PyObject *name)
{
    PyValue v = PyValue_NULL;
    _PyEval_LoadGlobalValue(_PyFrame_GetGlobals(frame), _PyFrame_GetBuiltins(frame), name, &v);
    return v;
}

/* Add: floats, text and the extension descriptor */

static inline Py_ALWAYS_INLINE bool
_PyRop_FloatOperands(PyValueBorrow a, PyValueBorrow b)
{
    return PyValue_FloatOperandsCheck(a, b);
}

static inline double
_PyRop_AddDoubles(double x, double y)
{
    return x + y;
}

/* The numeric primitives (Python/register_ops/lib/arith.rop).  Ints are
 * Scaled51: an int51 scaled to fill 64 bits, so a result fits int51 exactly
 * when the scaled operation fits 64 bits.  Python's // rounds towards minus
 * infinity and % takes the sign of the divisor, where C truncates; int51
 * operands do not trap in int64 division.  A shift by a count of 64 or more
 * is Python's, not the hardware's masked count. */

static inline Py_ALWAYS_INLINE bool
_PyRop_SubScaled(int64_t a, int64_t b, int64_t *out)
{
    int64_t difference;
    if (__builtin_sub_overflow(a, b, &difference)) {
        *out = _PyValue_UnscaleInt(a) - _PyValue_UnscaleInt(b);
        return true;
    }
    *out = difference;
    return false;
}

static inline Py_ALWAYS_INLINE int
_PyRop_MulScaled(int64_t a, int64_t b, int64_t *out)
{
    return __builtin_mul_overflow(a, _PyValue_UnscaleInt(b), out) ? 1 : 0;
}

static inline Py_ALWAYS_INLINE bool
_PyRop_NegScaled(int64_t a, int64_t *out)
{
    int64_t negation;
    if (__builtin_sub_overflow((int64_t)0, a, &negation)) {
        *out = -_PyValue_UnscaleInt(a);
        return true;
    }
    *out = negation;
    return false;
}

static inline Py_ALWAYS_INLINE int
_PyRop_AbsScaled(int64_t a, int64_t *out)
{
    if (a >= 0) {
        *out = a;
        return 0;
    }
    return __builtin_sub_overflow((int64_t)0, a, out) ? 1 : 0;
}

/* min and max of two ints as builtin min_max compares them: the second
 * replaces the first only when it compares less (greater) */
static inline Py_ALWAYS_INLINE int64_t
_PyRop_MinScaled(int64_t a, int64_t b)
{
    return b < a ? b : a;
}

static inline Py_ALWAYS_INLINE int64_t
_PyRop_MaxScaled(int64_t a, int64_t b)
{
    return b > a ? b : a;
}

static inline Py_ALWAYS_INLINE int
_PyRop_LshiftScaled(int64_t a, int64_t b, int64_t *out)
{
    if (b < 0) {
        return 2;
    }
    int64_t count = _PyValue_UnscaleInt(b);
    if (a == 0) {
        *out = 0;
        return 0;
    }
    if (count >= 64) {
        return 1;
    }
    int64_t shifted = (int64_t)((uint64_t)a << count);
    if (Py_ARITHMETIC_RIGHT_SHIFT(int64_t, shifted, count) != a) {
        return 1;
    }
    *out = shifted;
    return 0;
}

static inline Py_ALWAYS_INLINE int
_PyRop_RshiftScaled(int64_t a, int64_t b, int64_t *out)
{
    if (b < 0) {
        return 1;
    }
    int64_t count = _PyValue_UnscaleInt(b);
    *out = _PyValue_FloorScaled(Py_ARITHMETIC_RIGHT_SHIFT(int64_t, a, count < 63 ? count : 63));
    return 0;
}

static inline Py_ALWAYS_INLINE int
_PyRop_FloorDivScaled(int64_t a, int64_t b, int64_t *out)
{
    if (b == 0) {
        return 2;
    }
    int64_t x = _PyValue_UnscaleInt(a);
    int64_t y = _PyValue_UnscaleInt(b);
    int64_t quotient = x / y;
    if (quotient * y != x && (x ^ y) < 0) {
        quotient--;
    }
    if (!_PyValue_IntFitsInline(quotient)) {
        *out = quotient;
        return 1;
    }
    *out = _PyValue_ScaleInt(quotient);
    return 0;
}

static inline Py_ALWAYS_INLINE int
_PyRop_ModScaled(int64_t a, int64_t b, int64_t *out)
{
    if (b == 0) {
        return 1;
    }
    int64_t x = _PyValue_UnscaleInt(a);
    int64_t y = _PyValue_UnscaleInt(b);
    int64_t remainder = x % y;
    if (remainder != 0 && (remainder ^ y) < 0) {
        remainder += y;
    }
    *out = _PyValue_ScaleInt(remainder);
    return 0;
}

static inline Py_ALWAYS_INLINE double
_PyRop_IntToDouble(int64_t a)
{
    return (double)_PyValue_UnscaleInt(a);
}

static inline Py_ALWAYS_INLINE double
_PyRop_SubDoubles(double x, double y)
{
    return x - y;
}

static inline Py_ALWAYS_INLINE double
_PyRop_MulDoubles(double x, double y)
{
    return x * y;
}

static inline Py_ALWAYS_INLINE int
_PyRop_DivDoubles(double x, double y, double *out)
{
    if (y == 0.0) {
        return 1;
    }
    *out = x / y;
    return 0;
}

static inline Py_ALWAYS_INLINE double
_PyRop_NegDouble(double x)
{
    return -x;
}

static inline Py_ALWAYS_INLINE double
_PyRop_AbsDouble(double x)
{
    return fabs(x);
}

/* The square root of a number that is not below zero (a NaN included, whose
 * root is itself); case 1 for a number below zero, which math.sqrt raises
 * on */
static inline Py_ALWAYS_INLINE int
_PyRop_SqrtDouble(double x, double *out)
{
    if (x < 0.0) {
        return 1;
    }
    *out = sqrt(x);
    return 0;
}

/* A NaN compares false: the first operand stays */
static inline Py_ALWAYS_INLINE double
_PyRop_MinDoubles(double x, double y)
{
    return y < x ? y : x;
}

static inline Py_ALWAYS_INLINE double
_PyRop_MaxDoubles(double x, double y)
{
    return y > x ? y : x;
}

static inline Py_ALWAYS_INLINE bool
_PyRop_EqDoubles(double x, double y)
{
    return x == y;
}

static inline Py_ALWAYS_INLINE bool
_PyRop_LtDoubles(double x, double y)
{
    return x < y;
}

static inline Py_ALWAYS_INLINE bool
_PyRop_LeDoubles(double x, double y)
{
    return x <= y;
}

static inline Py_ALWAYS_INLINE bool
_PyRop_DoubleNonzero(double x)
{
    return x != 0.0;
}

static inline bool
_PyRop_BothExactStr(PyValueBorrow a, PyValueBorrow b)
{
    return _PyRop_IsObject(a) && _PyRop_IsObject(b) &&
           PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(a)) &&
           PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(b));
}

static inline PyValue
_PyRop_ConcatText(PyValueBorrow a, PyValueBorrow b)
{
    PyObject *res = PyUnicode_Concat(PyValue_AsKnownObjectBorrow(a),
                                     PyValue_AsKnownObjectBorrow(b));
    if (res == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromNonNumberSteal(res);
}

static inline bool
_PyRop_ExtensionApplies(const _PyFbBinary *fb, PyValueBorrow a, PyValueBorrow b)
{
    const _PyBinaryOpSpecializationDescr *d =
        _PyBinaryOp_ExtendDescr((PyObject *)fb->descr);
    // The descriptors guard objects: inline operands go to the generic arm
    return d != NULL && _PyRop_IsObject(a) && _PyRop_IsObject(b) &&
           Py_TYPE(PyValue_AsKnownObjectBorrow(a)) == d->lhs_type &&
           Py_TYPE(PyValue_AsKnownObjectBorrow(b)) == d->rhs_type;
}

static inline PyValue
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

/* Binary: the leaves of the int and float operations (numeric.rop); the
 * operations themselves are the arith primitives above, one statement per
 * operator in arith.IntBinary and arith.FloatBinary. */

/* The product of two int51s outside int51 */
static inline PyValue
_PyRop_MultiplyWide(int64_t a, int64_t b)
{
    return _PyValue_MultiplyInt64(_PyValue_UnscaleInt(a), _PyValue_UnscaleInt(b));
}

/* a << b outside int51, for a count of 0 or more: made in int64 when the
 * shift fits there, else a long int */
static inline PyValue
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

/* float_pow returns pow(x, y) itself for a positive finite base and a finite
 * exponent unless the result overflows (OverflowError) or underflows to a
 * nonzero subnormal, where errno decides; every other case is special-cased
 * there or raises: case 1, the generic arm's.  Case 0 has the power. */
static inline _PyRopCaseDouble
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

/* Text: only the in-place add of two exact strings reaches Binary; the
 * plain add is Add's. */
static inline bool
_PyRop_TextBinaryApplies(uint32_t op, PyValueBorrow a, PyValueBorrow b)
{
    return op == NB_INPLACE_ADD && _PyRop_BothExactStr(a, b);
}

/* The rows of the constants and locals (Python/register_ops/values.rop).
 * A home operand is passed as the address of its home. */
/* The rows of the cell families (Python/register_ops/cells.rop) */
static inline bool
_PyRop_OwnerPresent(PyValue v)
{
    return !PyValue_IsNull(v);
}

/* Whether an owned value is None, which a completion tests before it moves
 * or closes the value */
static inline bool
_PyRop_OwnerIsNone(PyValue v)
{
    return PyValue_IsNone(v);
}

/* Whether a value that the arm owns is NotImplemented, which it still owns */
static inline bool
_PyRop_OwnerIsNotImplemented(PyValue v)
{
    return PyValue_Is(v, PyValue_NotImplemented);
}

/* Python/ceval.c: the error of an empty cell */
PyAPI_FUNC(void) _PyRop_UnboundCell(_PyInterpreterFrame *frame, uint16_t slot);
/* The binding taken out of the local into a new cell, or NULL with the
 * exception set (the binding is closed) */
PyAPI_FUNC(PyValue) _PyRop_MakeCell(PyValue binding);
PyAPI_FUNC(PyValue) _PyRop_GetAwaitable(PyValue x, uint32_t origin);
PyAPI_FUNC(PyValue) _PyRop_GetANext(PyValueBorrow aiter);
PyAPI_FUNC(_PyStatusValue) _PyRop_LoadFromDictCell(
    PyThreadState *, _PyInterpreterFrame *, PyValueBorrow, uint16_t);

/* Python/ceval.c: UnboundLocalError for the local in home */
PyAPI_FUNC(void) _PyRop_UnboundLocal(_PyInterpreterFrame *frame, uint16_t slot);
PyAPI_FUNC(PyValue) _PyRop_AppendText(PyValue left, PyValueBorrow right);


/* The name at index in the code's co_names: every name operand of an arm
 * and the namespace rows (Python/register_ops/namespaces.rop), which pass
 * the index because an operand holds it in 16 bits, wider than a name
 * field.  Code construction admits only exact str names
 * (Objects/codeobject.c, intern_strings), so the word is an object and the
 * read is checked in debug builds only. */
static inline PyObject *
_PyRop_NameAt(_PyInterpreterFrame *frame, uint32_t index)
{
    PyValueBorrow name = PyTuple_GET_VALUE(_PyFrame_GetCode(frame)->co_names, index);
    assert(PyValue_IsObject(name) &&
           PyUnicode_CheckExact(_PyValue_AsKnownObjectBorrowPointer(name)));
    return _PyValue_AsKnownObjectBorrowPointer(name);
}

PyAPI_FUNC(PyValue) _PyRop_LoadName(PyThreadState *, _PyInterpreterFrame *, uint16_t);
PyAPI_FUNC(PyValue) _PyRop_LoadBuildClass(PyThreadState *, _PyInterpreterFrame *);
PyAPI_FUNC(_PyStatusValue) _PyRop_LoadFromDict(PyThreadState *, _PyInterpreterFrame *,
                                               PyValueBorrow, uint16_t);
PyAPI_FUNC(PyValue) _PyRop_LoadGlobalOrBuiltin(_PyInterpreterFrame *, uint16_t);
PyAPI_FUNC(int) _PyRop_StoreName(PyThreadState *, _PyInterpreterFrame *,
                                 uint16_t, PyValue);
PyAPI_FUNC(int) _PyRop_DeleteName(PyThreadState *, _PyInterpreterFrame *, uint16_t);
PyAPI_FUNC(int) _PyRop_StoreGlobal(PyThreadState *, _PyInterpreterFrame *,
                                   uint16_t, PyValue);
PyAPI_FUNC(int) _PyRop_DeleteGlobal(PyThreadState *, _PyInterpreterFrame *, uint16_t);
PyAPI_FUNC(int) _PyRop_SetupAnnotations(PyThreadState *, _PyInterpreterFrame *);
PyAPI_FUNC(PyValue) _PyRop_ImportName(PyThreadState *, _PyInterpreterFrame *,
                                      PyObject *, PyValue, PyValue, uint32_t);
PyAPI_FUNC(PyValue) _PyRop_ImportFrom(PyThreadState *, _PyInterpreterFrame *,
                                      PyValue, uint16_t);

/* Truth, BranchTruth and BranchNone (Python/register_ops/truth.rop).  Of
 * BranchMode's members (pycore_rop_metadata.h), the jump is taken when the
 * test is true in the odd modes, false in the even ones, and the KEEP modes
 * leave the owner in its home on the jump edge. */

static inline bool
_PyRop_BranchTaken(int mode, bool test)
{
    return test == (bool)(mode & 1);
}

static inline bool
_PyRop_BranchKeeps(uint32_t mode)
{
    return mode >= ROP_BRANCHMODE_BRANCH_KEEP_IF_FALSE;
}

static inline bool
_PyRop_SameBool(bool a, bool b)
{
    return a == b;
}

static inline PyValue
_PyRop_TruthObject(bool test, bool invert)
{
    return test != invert ? PyValue_True : PyValue_False;
}

static inline bool
_PyRop_NotNone(PyValueBorrow v)
{
    return !PyValue_IsNone(v);
}

static inline bool
_PyRop_ExactInt(PyValueBorrow v)
{
    return PyValue_LongCheckExact(v);
}

static inline bool
_PyRop_IntNonzero(PyValueBorrow v)
{
    if (PyValue_IsInlineInt(v)) {
        return PyValue_InlineInt64(v) != 0;
    }
    return !_PyLong_IsZero((PyLongObject *)PyValue_AsKnownObjectBorrow(v));
}

static inline bool
_PyRop_StrNonempty(PyValueBorrow v)
{
    return PyUnicode_GET_LENGTH(PyValue_AsKnownObjectBorrow(v)) != 0;
}

/* The truth of any value, and of an object whose type's slots decide */
static inline int
_PyRop_ValueTruth(PyValueBorrow v)
{
    return _PyValue_IsTrue(v);
}

static inline int
_PyRop_SlotTruth(PyValueBorrow v)
{
    return _PyValue_IsTrueSlow(v);
}

/* Python/register_ops/tests.rop: Compare, Identity, Contains, TestBranch */

static inline bool
_PyRop_TestIsIdentity(int test)
{
    return test == ROP_BRANCHTEST_IDENTITY;
}

static inline bool
_PyRop_TestIsContains(int test)
{
    return test == ROP_BRANCHTEST_CONTAINS;
}

static inline int
_PyRop_RelationOf(int test)
{
    return test >= ROP_BRANCHTEST_TEST_LT ? test - ROP_BRANCHTEST_TEST_LT : ROP_RELATION_LT;
}

static inline bool
_PyRop_ResultIsTruth(int result)
{
    return result == ROP_COMPARERESULT_TRUTH;
}

static inline bool
_PyRop_EqualityRelation(int relation)
{
    return relation == ROP_RELATION_EQ || relation == ROP_RELATION_NE;
}

static inline Py_ALWAYS_INLINE bool
_PyRop_SizeInline(Py_ssize_t n, PyValue *out)
{
    if (!_PyValue_IntFitsInline((int64_t)n)) {
        return false;
    }
    *out = PyValue_FromInlineInt((int64_t)n);
    return true;
}

/* builtins.SizeOf: the size of an exact set, frozenset, dict, str or bytes */
static inline int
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

/* call.CalleeBound: fn is exactly a builtin function of definition def */
static inline bool
_PyRop_CalleeBound(PyValueBorrow fn, const void *def)
{
    if (!PyValue_IsObject(fn)) {
        return false;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(fn);
    return Py_IS_TYPE(o, &PyCFunction_Type) &&
           (const void *)((PyCFunctionObject *)o)->m_ml == def;
}

/* val.None */
static inline PyValue
_PyRop_None(void)
{
    return PyValue_None;
}

/* val.NullBorrow */
static inline Py_ALWAYS_INLINE PyValueBorrow
_PyRop_NullBorrow(void)
{
    return PyValue_Borrow(PyValue_NULL);
}

/* val.MaybeBorrow */
static inline Py_ALWAYS_INLINE PyValueBorrow
_PyRop_MaybeBorrow(PyValueBorrow v)
{
    return v;
}

/* call.CalleeBoundMethod: fn is exactly a method descriptor of definition def */
static inline bool
_PyRop_CalleeBoundMethod(PyValueBorrow fn, const void *def)
{
    if (!PyValue_IsObject(fn)) {
        return false;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(fn);
    return Py_IS_TYPE(o, &PyMethodDescr_Type) &&
           (const void *)((PyMethodDescrObject *)o)->d_method == def;
}

/* list.Reserve: 0 when the array has room for one more element, 1 when
 * the allocation failed (no exception is left pending) */
static inline int
_PyRop_ListReserve(PyListObject *list)
{
    return _PyList_ReserveOne(list) < 0;
}

/* obj.ListEnsureRoom: true when the array has room for one more element
 * (growing via _PyList_ReserveOne on the rare slow path); false on OOM
 * (no exception pending, list unchanged) or free-threaded builds. */
static inline bool
_PyRop_ListEnsureRoom(PyListObject *list)
{
#ifdef Py_GIL_DISABLED
    (void)list;
    return false;
#else
    if (Py_UNLIKELY(Py_SIZE(list) >= list->allocated)) {
        return _PyList_ReserveOne(list) == 0;
    }
    return true;
#endif
}

/* list.PlaceItem: the item is the element at i, which is past the size */
static inline void
_PyRop_ListPlaceItem(PyListObject *list, Py_ssize_t i, PyValue item)
{
    _PyList_MaintainTracking(list, PyValue_Borrow(item));
    list->ob_item[i] = item;
    _PyValue_CheckHome(item);
}

/* isinstance's true case: the value's type is t or a subtype of it */
static inline bool
_PyRop_IsInstanceOfType(PyValueBorrow x, const PyTypeObject *t)
{
    PyTypeObject *type = PyValue_TYPE(x);
    return type == t || _PyType_IsSubtypeFast(type, (PyTypeObject *)t) != 0;
}

/* isinstance's false case: no instance of the value's type has another
 * class than its type */
static inline bool
_PyRop_HasObjectClass(PyValueBorrow x)
{
    return _PyType_HasObjectClassFast(PyValue_TYPE(x)) != 0;
}

/* isinstance's other classes: one whose metaclass keeps type's
 * __instancecheck__, and a tuple of them */
static inline bool
_PyRop_IsTypeOf(PyValueBorrow x, PyValueBorrow c)
{
    return PyValue_IsObject(c)
           && (PyObject *)PyValue_TYPE(x) == PyValue_AsKnownObjectBorrow(c);
}

static inline bool
_PyRop_PlainMetaclass(const PyTypeObject *meta)
{
    return meta == &PyType_Type
           || _PyType_HasPlainInstanceCheck((PyTypeObject *)meta);
}

static inline bool
_PyRop_PlainClass(PyValueBorrow c)
{
    if (!PyValue_IsObject(c)) {
        return false;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(c);
    PyTypeObject *meta = Py_TYPE(o);
    if (meta == &PyType_Type) {
        return true;
    }
    return PyType_FastSubclass(meta, Py_TPFLAGS_TYPE_SUBCLASS)
           && _PyType_HasPlainInstanceCheck(meta);
}

static inline bool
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

static inline bool
_PyRop_IsInstanceOfAny(PyValueBorrow x, const PyTupleObject *t)
{
    PyTypeObject *type = PyValue_TYPE(x);
    Py_ssize_t n = Py_SIZE(t);
    const PyValue *items = _PyTuple_ITEMS(t);
    if (n == 2) {
        PyTypeObject *c0 = (PyTypeObject *)PyValue_AsKnownObjectBorrow(
            PyValue_Borrow(items[0]));
        if (type == c0 || _PyType_IsSubtypeFast(type, c0)) {
            return true;
        }
        PyTypeObject *c1 = (PyTypeObject *)PyValue_AsKnownObjectBorrow(
            PyValue_Borrow(items[1]));
        return type == c1 || _PyType_IsSubtypeFast(type, c1) != 0;
    }
    for (Py_ssize_t i = 0; i < n; i++) {
        PyTypeObject *cls = (PyTypeObject *)PyValue_AsKnownObjectBorrow(
            PyValue_Borrow(items[i]));
        if (type == cls || _PyType_IsSubtypeFast(type, cls)) {
            return true;
        }
    }
    return false;
}

static inline bool
_PyRop_BothInlineFloat(PyValueBorrow a, PyValueBorrow b)
{
    return PyValue_IsInlineFloat(a) && PyValue_IsInlineFloat(b);
}

static inline bool
_PyRop_CompareScaled(int relation, int64_t a, int64_t b)
{
    switch (relation) {
        case ROP_RELATION_LT: return a < b;
        case ROP_RELATION_LE: return a <= b;
        case ROP_RELATION_EQ: return a == b;
        case ROP_RELATION_NE: return a != b;
        case ROP_RELATION_GT: return a > b;
        default: return a >= b;
    }
}

/* IEEE: every relation but NE is false when either is NaN */
static inline bool
_PyRop_CompareFloats(int relation, PyValueBorrow a, PyValueBorrow b)
{
    double x = PyValue_InlineFloat(a);
    double y = PyValue_InlineFloat(b);
    switch (relation) {
        case ROP_RELATION_LT: return x < y;
        case ROP_RELATION_LE: return x <= y;
        case ROP_RELATION_EQ: return x == y;
        case ROP_RELATION_NE: return x != y;
        case ROP_RELATION_GT: return x > y;
        default: return x >= y;
    }
}

static inline bool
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

static inline PyValue
_PyRop_RichCompare(uint32_t relation, PyValueBorrow a, PyValueBorrow b)
{
    return _PyValue_RichCompare(a, b, relation);
}

/* The comparison as a truth value: the rich result is closed before the
 * conversion's failure is reported */
static inline int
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

static inline bool
_PyRop_ExactAnySet(PyValueBorrow c)
{
    return _PyRop_IsObject(c) && PyAnySet_CheckExact(PyValue_AsKnownObjectBorrow(c));
}

static inline bool
_PyRop_ExactAnyDict(PyValueBorrow c)
{
    return _PyRop_IsObject(c) && PyAnyDict_CheckExact(PyValue_AsKnownObjectBorrow(c));
}

static inline bool
_PyRop_ExactSequence(PyValueBorrow c)
{
    if (!_PyRop_IsObject(c)) {
        return false;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(c);
    return PyUnicode_CheckExact(o) || PyTuple_CheckExact(o) || PyList_CheckExact(o);
}

static inline int
_PyRop_SetContains(PyValueBorrow c, PyValueBorrow item)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(c);
    assert(PyAnySet_CheckExact(o));
    return _PySet_Contains((PySetObject *)o, item);
}

static inline int
_PyRop_DictContains(PyValueBorrow c, PyValueBorrow item)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(c);
    assert(PyAnyDict_CheckExact(o));
    return _PyDict_ContainsValue((PyDictObject *)o, item);
}

static inline int
_PyRop_SequenceContains(PyValueBorrow c, PyValueBorrow item)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(c);
    _Py_containsvaluefunc contains_slot = _PyType_VALUE_SLOT(Py_TYPE(o), contains);
    return contains_slot(o, item);
}

static inline int
_PyRop_ValueContains(PyValueBorrow c, PyValueBorrow item)
{
    return _PyValue_Contains(c, item);
}

/* Python/specialize.c: the adaptation rows */
PyAPI_FUNC(bool) _PyRop_FindExtension(_PyFbBinary *fb, uint32_t op, PyValueBorrow a, PyValueBorrow b);
PyAPI_FUNC(bool) _PyRop_FindPyMethod(_PyFbBinary *fb, uint32_t op, PyValueBorrow a, PyValueBorrow b);
PyAPI_FUNC(void) _PyRop_Backoff(_PyFbHeader *fb);
PyAPI_FUNC(void) _PyRop_RecordOperands(_PyFbBinary *fb, PyValueBorrow a, PyValueBorrow b);
PyAPI_FUNC(int) _PyRop_Install(_PyInstr *site, _PyFbHeader *fb, int handler);
PyAPI_FUNC(void) _PyRop_BeginTruth(_PyFbUnary *fb, PyValueBorrow v);
PyAPI_FUNC(bool) _PyRop_ValidatePlain(_PyFbUnary *fb, PyValueBorrow v);
PyAPI_FUNC(bool) _PyRop_ValidateGenMethod(PyValueBorrow v);
PyAPI_FUNC(bool) _PyRop_ValidateSlot(_PyFbUnary *fb, PyValueBorrow v);
PyAPI_FUNC(int) _PyRop_ClassifyGetItem(_PyFbBinary *fb, PyValueBorrow v, PyValueBorrow k);
PyAPI_FUNC(int) _PyRop_ClassifySetItem(_PyFbBinary *fb, PyValueBorrow v, PyValueBorrow k);
PyAPI_FUNC(int) _PyRop_ClassifyCall(_PyInstr *site, _PyFbCall *fb, PyValueBorrow fn,
                                    const _PyIRWord *head);
PyAPI_FUNC(int) _PyRop_ClassifyCallKw(_PyInstr *site, _PyFbCall *fb, PyValueBorrow fn,
                                      const _PyIRWord *head);
PyAPI_FUNC(int) _PyRop_ClassifyCallEx(_PyInstr *site, _PyFbCall *fb, PyValueBorrow fn,
                                      const _PyIRWord *head);

/* The rows of the math module's bound bodies (Modules/mathmodule.rop).  Each
 * is math_1's function and its three tests: case 1 where the generic call
 * raises (a NaN result for a number, an infinite result for a finite
 * argument) or where errno speaks (a finite result with errno set); case 0
 * has the value. */
static inline _PyRopCaseDouble
_PyRop_Math1Result(double x, double r, int err)
{
    if ((isnan(r) && !isnan(x)) || (isinf(r) && isfinite(x)) || (isfinite(r) && err != 0)) {
        return (_PyRopCaseDouble){1, 0.0};
    }
    return (_PyRopCaseDouble){0, r};
}

static inline Py_ALWAYS_INLINE _PyRopCaseDouble
_PyRop_Math1Of(double x, double (*func)(double))
{
    errno = 0;
    double r = func(x);
    int err = errno;
    errno = 0;
    return _PyRop_Math1Result(x, r, err);
}

static inline _PyRopCaseDouble
_PyRop_MathSin(double x)
{
    return _PyRop_Math1Of(x, sin);
}

static inline _PyRopCaseDouble
_PyRop_MathCos(double x)
{
    return _PyRop_Math1Of(x, cos);
}

static inline _PyRopCaseDouble
_PyRop_MathTan(double x)
{
    return _PyRop_Math1Of(x, tan);
}

static inline _PyRopCaseDouble
_PyRop_MathAtan(double x)
{
    return _PyRop_Math1Of(x, atan);
}

static inline _PyRopCaseDouble
_PyRop_MathExp(double x)
{
    return _PyRop_Math1Of(x, exp);
}

/* The logarithms of a positive argument; every other argument is the generic
 * call's (a zero or a negative raises, a NaN is returned) */
static inline Py_ALWAYS_INLINE _PyRopCaseDouble
_PyRop_MathLogOf(double x, double (*func)(double))
{
    if (!(x > 0.0)) {
        return (_PyRopCaseDouble){1, 0.0};
    }
    return (_PyRopCaseDouble){0, func(x)};
}

static inline _PyRopCaseDouble
_PyRop_MathLog(double x)
{
    return _PyRop_MathLogOf(x, log);
}

static inline _PyRopCaseDouble
_PyRop_MathLog2(double x)
{
    return _PyRop_MathLogOf(x, log2);
}

static inline _PyRopCaseDouble
_PyRop_MathLog10(double x)
{
    return _PyRop_MathLogOf(x, log10);
}

/* floor and ceil of a double as the scaled int51 of the integral value, or
 * case 1 for a NaN, an infinity or a value outside int51 */
static inline Py_ALWAYS_INLINE _PyRopCaseInt
_PyRop_MathRoundOf(double x, double (*func)(double))
{
    double r = func(x);
    if (!(r >= (double)Py_INT_MIN && r <= (double)Py_INT_MAX)) {
        return (_PyRopCaseInt){1, 0};
    }
    return (_PyRopCaseInt){0, _PyValue_ScaleInt((int64_t)r)};
}

static inline _PyRopCaseInt
_PyRop_MathFloor(double x)
{
    return _PyRop_MathRoundOf(x, floor);
}

static inline _PyRopCaseInt
_PyRop_MathCeil(double x)
{
    return _PyRop_MathRoundOf(x, ceil);
}

static inline _PyRopCaseInt
_PyRop_TruncDoubleToInt51(double x)
{
    return _PyRop_MathRoundOf(x, trunc);
}

static inline Py_ALWAYS_INLINE bool
_PyRop_MathIsFinite(double x)
{
    return isfinite(x);
}

static inline Py_ALWAYS_INLINE bool
_PyRop_MathIsNan(double x)
{
    return isnan(x);
}

static inline Py_ALWAYS_INLINE bool
_PyRop_MathIsInf(double x)
{
    return isinf(x);
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_ROP_ROWS_H */
