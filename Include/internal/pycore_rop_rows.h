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
#include "pycore_value.h"         // PyValue
#include "pycore_opcode_utils.h"  // NUM_COMMON_CONSTANTS
#include "pycore_rop_metadata.h"  // ROP_RELATION_LT and the other declared enums
#include "pycore_pystate.h"       // _PyInterpreterState_GET()
#include "pycore_runtime_structs.h" // _PY_NSMALLPOSINTS
#include "pycore_tuple.h"         // PyTuple_GET_VALUE()
#include "pycore_dict.h"          // _PyDict_ContainsValue()
#include "pycore_setobject.h"     // _PySet_Contains()
#include "pycore_unicodeobject.h" // _PyUnicode_Equal()
#include "pycore_value_slots.h"   // _PyType_VALUE_SLOT()

/* Binary's op operand is BINARY_OP's oparg, so the declared Numeric enum
 * numbers its members as Include/opcode.h numbers NB_*. */
static_assert(ROP_FBREAD_SHAPE == _Py_FB_READ_SHAPE, "FbRead SHAPE");
/* frame.EventsPending tests the event bits of the eval breaker */
static_assert(_PY_EVAL_EVENTS_MASK == 2047, "frame.EventsPending's mask");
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
                                              int flags);
PyAPI_FUNC(PyValue) _PyRop_BuildInterpolationFormat(PyValueBorrow value, PyValueBorrow text,
                                                    PyValueBorrow format, int flags);
PyAPI_FUNC(PyValue) _PyRop_BuildTemplate(PyValueBorrow strings,
                                         PyValueBorrow interpolations);
PyAPI_FUNC(int) _PyRop_ListAppend(PyValueBorrow list, PyValue item);
PyAPI_FUNC(int) _PyRop_SetAdd(PyValueBorrow set, PyValue item);
PyAPI_FUNC(int) _PyRop_DictPut(PyValueBorrow dict, PyValue key, PyValue value);
PyAPI_FUNC(int) _PyRop_ListExtend(PyValueBorrow list, PyValueBorrow iterable);
PyAPI_FUNC(int) _PyRop_SetUnion(PyValueBorrow set, PyValueBorrow iterable);
PyAPI_FUNC(int) _PyRop_DictOverlay(PyValueBorrow dict, PyValueBorrow update);
PyAPI_FUNC(int) _PyRop_MergeKeywords(PyValueBorrow fn, PyValueBorrow dict, PyValueBorrow update);

/* A Span<O> value: the count items that a publish `d[] = v` writes into
 * the homes of d, a count of each.  The items are those of a tuple or list
 * that the arm holds while it publishes: a temporary source taken from its
 * home, a local source in its home (parked if a destination displaces it),
 * or hold, a count of the container (a tuple the row made, or a tuple
 * source too long for one park).  No code runs between the row and the last
 * write of the first park, so a list's items stay as the row found them
 * (_PyRop_PublishItems()). */
typedef struct {
    const PyValue *items;
    PyObject *hold;
    Py_ssize_t count;
} _PyRopItems;

/* The displaced values that the rest of a publish holds until every home
 * of the park is written (_PyRop_PublishItemsRest()) */
#define _PY_ROP_PARK 16

PyAPI_FUNC(PyObject *) _PyRop_StageIterable(PyValueBorrow source, int before,
                                             int after, Py_ssize_t count);
PyAPI_FUNC(PyObject *) _PyRop_StageList(PyValueBorrow source, Py_ssize_t n);

/* The items of the exact tuple of n items v, borrowed from the source home
 * (Unpack.Tuple).  A span longer than a park holds a count: a park's closes
 * may close a local source that a destination displaced. */
static inline Py_ALWAYS_INLINE _PyRopItems
_PyRop_UnpackTuple(PyValueBorrow v, size_t n)
{
    PyObject *seq_o = PyValue_AsKnownObjectBorrow(v);
    assert(PyTuple_CheckExact(seq_o) && (size_t)PyTuple_GET_SIZE(seq_o) == n);
    return (_PyRopItems){_PyTuple_ITEMS(seq_o),
                         n > _PY_ROP_PARK ? Py_NewRef(seq_o) : NULL,
                         (Py_ssize_t)n};
}

/* The rows that unpack an iterable are inline and their out-of-line parts
 * (_PyRop_StageIterable(), _PyRop_StageList()) return the staged tuple, so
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
    *out = (_PyRopItems){_PyTuple_ITEMS(staged), staged, count};
    return 0;
}

/* Unpack's generic arm: the n values of any iterable, in a new tuple */
static inline Py_ALWAYS_INLINE int
_PyRop_UnpackIterable(PyValueBorrow source, size_t n, _PyRopItems *out)
{
    return _PyRop_StagedItems(
        _PyRop_StageIterable(source, (int)n, -1, (Py_ssize_t)n),
        (Py_ssize_t)n, out);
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

/* The items of the exact list of n items of the source (Unpack.List).
 * The guard has checked the type and length; the length is checked again
 * where no code can run before the publish.  A list no longer than a park
 * gives its own items, except in the free-threaded build; any other is
 * staged (_PyRop_StageList()). */
static inline Py_ALWAYS_INLINE int
_PyRop_UnpackList(PyValueBorrow source, size_t n, _PyRopItems *out)
{
#ifndef Py_GIL_DISABLED
    PyObject *seq_o = PyValue_AsKnownObjectBorrow(source);
    assert(PyList_CheckExact(seq_o));
    if (n <= _PY_ROP_PARK && (size_t)PyList_GET_SIZE(seq_o) == n) {
        *out = (_PyRopItems){_PyList_ITEMS(seq_o), NULL, (Py_ssize_t)n};
        return 0;
    }
#endif
    return _PyRop_StagedItems(_PyRop_StageList(source, (Py_ssize_t)n),
                              (Py_ssize_t)n, out);
}

/* The count that ref owns is dropped, as PyValue_XCLOSE() drops it, but an
 * object that this leaves with no count is not deallocated: the result is
 * true, and the caller gives the object its last count back
 * (_PyValue_RestoreLast()) before any code runs, then closes it once no
 * code that the close could run may observe a half-done write.  The count
 * must be back before any code runs: a finalizer may collect garbage, which
 * must not find an object with no count.  The fast path is the decrement
 * and test of PyValue_XCLOSE().  The free-threaded build closes at once. */
static inline Py_ALWAYS_INLINE bool
_PyValue_DropNoDealloc(PyValue ref)
{
#ifdef Py_GIL_DISABLED
    PyValue_XCLOSE(ref);
    return false;
#else
    if (!PyValue_RefcountOnObject(ref)) {
        return false;
    }
    PyObject *op = BITS_TO_PTR(ref);
    assert(!_Py_IsStaticImmortal(op));
#ifdef Py_REF_DEBUG
    if (op->ob_refcnt <= 0) {
        _Py_NegativeRefcount(__FILE__, __LINE__, op);
    }
#endif
    if (Py_UNLIKELY(--op->ob_refcnt == 0)) {
        return true;
    }
#ifdef Py_REF_DEBUG
    if (!_Py_IsImmortal(op)) {
        _Py_DECREF_DecRefTotal();
    }
#endif
    _Py_DECREF_STAT_INC();
    return false;
#endif
}

/* The last count of an object that _PyValue_DropNoDealloc() left with none,
 * which ref owns again */
static inline void
_PyValue_RestoreLast(PyValue ref)
{
    PyObject *op = BITS_TO_PTR(ref);
    assert(op->ob_refcnt == 0);
    op->ob_refcnt = 1;
}

/* The rest of a publish whose element i displaced last, a value that
 * _PyValue_DropNoDealloc() left with no count; it takes the hold (in
 * ceval.c).  The span's fields and the items come as scalars, so the arm
 * needs no stack protector: GCC and clang protect a frame whose address
 * escapes, and clang one that holds a copy of an argument passed by value
 * in memory (an aggregate over 16 bytes). */
PyAPI_FUNC(void) _PyRop_PublishItemsRest(_PyInterpreterFrame *frame,
                                         const _PyIRWord *head, int first,
                                         int count, int nhead, int fixed,
                                         const PyValue *items, PyObject *hold,
                                         int i, PyValue last);

/* The publish `d[] = v` of a Span<O>: item i goes to home i of d, straight
 * through the word's element fields with the arm's constant layout (the
 * head's elements, then four to an operand word), and the value each home
 * held loses its count at once.  A value that would lose its last count
 * hands the rest of the publish to _PyRop_PublishItemsRest(), which parks
 * it and the values the later homes displace and closes them after the
 * last write: no code runs before every home is written, so a finalizer
 * sees the publish done and the items, a tuple's or a list's, cannot change
 * under it (a span longer than a park holds a count: a park's closes may
 * close a local source that a destination displaced).  A vacant home
 * displaces NULL. */
static inline Py_ALWAYS_INLINE void
_PyRop_PublishItems(const _PyRopSpan *d, _PyRopItems *v)
{
    assert(v->count == d->count);
    assert(d->count <= _PY_ROP_PARK || v->hold != NULL);
    PyValue *homes = d->frame->base;
    int i = 0;
    int j = d->first;
    /* The head's fields, the last nhead of its four */
    for (; i < d->count && j < d->nhead; i++, j++) {
        PyValue *home = &homes[_PyIR_SpanElementAt(d->head, d->nhead, d->fixed, j)];
        PyValue old = *home;
        _PyFrame_WriteHome(d->frame, home, PyValue_DUP(PyValue_Borrow(v->items[i])));
        if (_PyValue_DropNoDealloc(old)) {
            _PyRop_PublishItemsRest(d->frame, d->head, d->first, d->count,
                                    d->nhead, d->fixed, v->items, v->hold,
                                    i, old);
            v->hold = NULL;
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
            _PyRop_PublishItemsRest(d->frame, d->head, d->first, d->count,
                                    d->nhead, d->fixed, v->items, v->hold,
                                    i, old);
            v->hold = NULL;
            return;
        }
    }
    _PyObject_XDecRefDraining(v->hold);
    v->hold = NULL;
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
    _PyEval_LoadGlobalValue(frame->f_globals, frame->f_builtins, name, &v);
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
 * Scaled51: an int51 times 2**Py_INT_SHIFT, so a result fits int51 exactly
 * when the scaled operation fits 64 bits.  Python's // rounds towards minus
 * infinity and % takes the sign of the divisor, where C truncates; int51
 * operands do not trap in int64 division.  A shift by a count of 64 or more
 * is Python's, not the hardware's masked count. */

#define _PyRop_SCALE_MASK ((((int64_t)1) << Py_INT_SHIFT) - 1)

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
    *out = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, a, count < 63 ? count : 63) & ~_PyRop_SCALE_MASK;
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
    *out = (int64_t)((uint64_t)quotient << Py_INT_SHIFT);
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
    *out = (int64_t)((uint64_t)remainder << Py_INT_SHIFT);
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
_PyRop_ExtensionApplies(_PyFbBinary *fb, PyValueBorrow a, PyValueBorrow b)
{
    const _PyBinaryOpSpecializationDescr *d =
        _PyBinaryOp_ExtendDescr((PyObject *)fb->descr);
    // The descriptors guard objects: inline operands go to the generic arm
    return d != NULL && _PyRop_IsObject(a) && _PyRop_IsObject(b) &&
           Py_TYPE(PyValue_AsKnownObjectBorrow(a)) == d->lhs_type &&
           Py_TYPE(PyValue_AsKnownObjectBorrow(b)) == d->rhs_type;
}

static inline PyValue
_PyRop_RunExtension(_PyFbBinary *fb, PyValueBorrow a, PyValueBorrow b)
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

/* Binary: the operations other than ordinary addition (numeric.rop).  An
 * arm tests the operand kinds, decodes the operands once, and tests that
 * the operator admits them (`op_admits`); the compute takes the decoded
 * values.  The adaptation macro samples with `applies`, the same two tests,
 * so a site never installs an arm it would miss at once. */

/* b is the scaled right operand: zero or negative exactly when its int is */
static inline bool
_PyRop_IntOpAdmits(uint32_t op, int64_t b)
{
    switch (op) {
        case NB_INPLACE_ADD:
        case NB_MULTIPLY:
        case NB_INPLACE_MULTIPLY:
        case NB_SUBTRACT:
        case NB_INPLACE_SUBTRACT:
        case NB_AND:
        case NB_INPLACE_AND:
        case NB_OR:
        case NB_INPLACE_OR:
        case NB_XOR:
        case NB_INPLACE_XOR:
            return true;
        case NB_FLOOR_DIVIDE:
        case NB_INPLACE_FLOOR_DIVIDE:
        case NB_REMAINDER:
        case NB_INPLACE_REMAINDER:
            return b != 0;
        case NB_LSHIFT:
        case NB_INPLACE_LSHIFT:
        case NB_RSHIFT:
        case NB_INPLACE_RSHIFT:
            return b >= 0;
        default:
            return false;
    }
}

static inline bool
_PyRop_IntBinaryApplies(uint32_t op, PyValueBorrow a, PyValueBorrow b)
{
    return PyValue_BothInlineInt(a, b) && _PyRop_IntOpAdmits(op, _PyValue_IntScaled(b));
}

/* An operator row's dispatch is shared code.  An arm whose operator is a
 * constant (`over(op: ...)`) computes inline, where the switch folds to its
 * one case; an arm that reads the operator from the word (Binary.Generic,
 * the rest member) calls the row's one out-of-line copy in libpython
 * (Python/ceval.c), as V8's generic builtins are shared, so that neither the
 * interpreter's arm nor each compiled copy of it carries the switch and its
 * jump table.  The arm's kind guards stay inline. */
PyAPI_FUNC(PyValue) _PyRop_IntBinaryAny(uint32_t op, int64_t a, int64_t b);
PyAPI_FUNC(double) _PyRop_FloatValueAny(uint32_t op, double x, double y);

/* The result of an admitted pair: inline unless it leaves the int51 range,
 * where it is boxed.  Python's // rounds towards minus infinity and % takes
 * the sign of the divisor, where C truncates; int51 operands do not trap in
 * int64 division. */
static inline Py_ALWAYS_INLINE PyValue
_PyRop_IntBinaryInline(uint32_t op, int64_t a, int64_t b)
{
    assert(_PyRop_IntOpAdmits(op, b));
    int64_t x = _PyValue_UnscaleInt(a);
    int64_t y = _PyValue_UnscaleInt(b);
    switch (op) {
        case NB_INPLACE_ADD: {
            int64_t sum;
            if (__builtin_add_overflow(a, b, &sum)) {
                return _PyValue_BoxInt64(x + y);
            }
            return _PyValue_FromIntScaled(sum);
        }
        case NB_SUBTRACT:
        case NB_INPLACE_SUBTRACT: {
            int64_t difference;
            if (__builtin_sub_overflow(a, b, &difference)) {
                return _PyValue_BoxInt64(x - y);
            }
            return _PyValue_FromIntScaled(difference);
        }
        case NB_MULTIPLY:
        case NB_INPLACE_MULTIPLY: {
            int64_t product;
            if (__builtin_mul_overflow(a, y, &product)) {
                return _PyValue_MultiplyInt64(x, y);
            }
            return _PyValue_FromIntScaled(product);
        }
        case NB_FLOOR_DIVIDE:
        case NB_INPLACE_FLOOR_DIVIDE: {
            int64_t quotient = x / y;
            if (quotient * y != x && (x ^ y) < 0) {
                quotient--;
            }
            return PyValue_FromInt64(quotient);
        }
        case NB_REMAINDER:
        case NB_INPLACE_REMAINDER: {
            int64_t remainder = x % y;
            if (remainder != 0 && (remainder ^ y) < 0) {
                remainder += y;
            }
            return PyValue_FromInlineInt(remainder);
        }
        /* Ints behave as infinite two's complement under &, | and ^, so the
         * result for int51 operands is the int51 result. */
        case NB_AND:
        case NB_INPLACE_AND:
            return PyValue_FromInlineInt(x & y);
        case NB_OR:
        case NB_INPLACE_OR:
            return PyValue_FromInlineInt(x | y);
        case NB_XOR:
        case NB_INPLACE_XOR:
            return PyValue_FromInlineInt(x ^ y);
        case NB_LSHIFT:
        case NB_INPLACE_LSHIFT: {
            /* A shift whose result fits in int64 is made there; a longer
             * shift of anything but 0 makes a long int. */
            int64_t shifted = y < 63 ? (int64_t)((uint64_t)x << y) : 0;
            if (x == 0) {
                return PyValue_FromInlineInt(0);
            }
            if (y < 63 && Py_ARITHMETIC_RIGHT_SHIFT(int64_t, shifted, y) == x) {
                return PyValue_FromInt64(shifted);
            }
            return _PyValue_LshiftInt64(x, y);
        }
        case NB_RSHIFT:
        case NB_INPLACE_RSHIFT:
            /* An int51 shifted by 63 places or more keeps its sign. */
            return PyValue_FromInlineInt(
                Py_ARITHMETIC_RIGHT_SHIFT(int64_t, x, y < 63 ? y : 63));
        default:
            Py_UNREACHABLE();
    }
}

static inline Py_ALWAYS_INLINE PyValue
_PyRop_IntBinary(uint32_t op, int64_t a, int64_t b)
{
    if (__builtin_constant_p(op)) {
        return _PyRop_IntBinaryInline(op, a, b);
    }
    return _PyRop_IntBinaryAny(op, a, b);
}

static inline Py_ALWAYS_INLINE double
_PyRop_FloatValueInline(uint32_t op, double x, double y)
{
    switch (op) {
        case NB_INPLACE_ADD:
            return x + y;
        case NB_MULTIPLY:
        case NB_INPLACE_MULTIPLY:
            return x * y;
        case NB_SUBTRACT:
        case NB_INPLACE_SUBTRACT:
            return x - y;
        case NB_TRUE_DIVIDE:
        case NB_INPLACE_TRUE_DIVIDE:
            return x / y;
        case NB_POWER:
        case NB_INPLACE_POWER:
            return pow(x, y);
        default:
            return 0.0;
    }
}

static inline Py_ALWAYS_INLINE double
_PyRop_FloatValue(uint32_t op, double x, double y)
{
    if (__builtin_constant_p(op)) {
        return _PyRop_FloatValueInline(op, x, y);
    }
    return _PyRop_FloatValueAny(op, x, y);
}

/* float_pow returns pow(x, y) itself for a positive finite base and a finite
 * exponent unless the result overflows (OverflowError) or underflows to a
 * nonzero subnormal, where errno decides; every other case is special-cased
 * there or raises, and is the generic arm's. */
static inline bool
_PyRop_FloatOpAdmits(uint32_t op, double x, double y, double z)
{
    switch (op) {
        case NB_INPLACE_ADD:
        case NB_MULTIPLY:
        case NB_INPLACE_MULTIPLY:
        case NB_SUBTRACT:
        case NB_INPLACE_SUBTRACT:
            return true;
        case NB_TRUE_DIVIDE:
        case NB_INPLACE_TRUE_DIVIDE:
            return y != 0.0;
        case NB_POWER:
        case NB_INPLACE_POWER:
            return x > 0.0 && isfinite(x) && isfinite(y)
                   && (z == 0.0 || isnormal(z));
        default:
            return false;
    }
}

static inline bool
_PyRop_FloatBinaryApplies(uint32_t op, PyValueBorrow a, PyValueBorrow b)
{
    double x, y;
    return PyValue_FloatOperandValues(a, b, &x, &y)
           && _PyRop_FloatOpAdmits(op, x, y, _PyRop_FloatValue(op, x, y));
}

/* The pairs that Binary.Generic computes inline (binary_inline_kind,
 * Python/register_ops/numeric.rop): 0, two inline ints that the operator
 * admits; 1, a float pair whose operator admits it before the result is
 * known (every float operator but power); 2, any other pair */
static inline int
_PyRop_BinaryInlineKind(uint32_t op, PyValueBorrow a, PyValueBorrow b)
{
    if (_PyRop_IntBinaryApplies(op, a, b)) {
        return 0;
    }
    double x, y;
    if (op != NB_POWER && op != NB_INPLACE_POWER &&
        PyValue_FloatOperandValues(a, b, &x, &y) &&
        _PyRop_FloatOpAdmits(op, x, y, 0.0)) {
        return 1;
    }
    return 2;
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

PyAPI_FUNC(PyValue) _PyRop_LoadName(PyThreadState *, _PyInterpreterFrame *, uint32_t);
PyAPI_FUNC(PyValue) _PyRop_LoadBuildClass(PyThreadState *, _PyInterpreterFrame *);
PyAPI_FUNC(_PyStatusValue) _PyRop_LoadFromDict(PyThreadState *, _PyInterpreterFrame *,
                                               PyValueBorrow, uint32_t);
PyAPI_FUNC(PyValue) _PyRop_LoadGlobalOrBuiltin(_PyInterpreterFrame *, uint32_t);
PyAPI_FUNC(int) _PyRop_StoreName(PyThreadState *, _PyInterpreterFrame *,
                                 uint32_t, PyValue);
PyAPI_FUNC(int) _PyRop_DeleteName(PyThreadState *, _PyInterpreterFrame *, uint32_t);
PyAPI_FUNC(int) _PyRop_StoreGlobal(PyThreadState *, _PyInterpreterFrame *,
                                   uint32_t, PyValue);
PyAPI_FUNC(int) _PyRop_DeleteGlobal(PyThreadState *, _PyInterpreterFrame *, uint32_t);
PyAPI_FUNC(int) _PyRop_SetupAnnotations(PyThreadState *, _PyInterpreterFrame *);
PyAPI_FUNC(PyValue) _PyRop_ImportName(PyThreadState *, _PyInterpreterFrame *,
                                      PyObject *, PyValue, PyValue, uint32_t);
PyAPI_FUNC(PyValue) _PyRop_ImportFrom(PyThreadState *, _PyInterpreterFrame *,
                                      PyValue, uint32_t);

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
_PyRop_BranchKeeps(int mode)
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
_PyRop_EqualStrings(int relation, PyValueBorrow a, PyValueBorrow b)
{
    assert(relation == ROP_RELATION_EQ || relation == ROP_RELATION_NE);
    int eq = _PyUnicode_Equal(PyValue_AsKnownObjectBorrow(a),
                              PyValue_AsKnownObjectBorrow(b));
    return (relation == ROP_RELATION_EQ) == (eq != 0);
}

static inline PyValue
_PyRop_RichCompare(int relation, PyValueBorrow a, PyValueBorrow b)
{
    return _PyValue_RichCompare(a, b, relation);
}

/* The comparison as a truth value: the rich result is closed before the
 * conversion's failure is reported */
static inline int
_PyRop_CompareTruth(int relation, PyValueBorrow a, PyValueBorrow b)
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

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_ROP_ROWS_H */
