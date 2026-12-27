#ifndef Py_BUILD_CORE_BUILTIN
#  define Py_BUILD_CORE_MODULE 1
#endif
#define Py_VALUE_CORE 1
#include "Python.h"
#include "pycore_call.h"          // _PyObject_CallNoArgs()
#include "pycore_collections.h"   // _PyCollections_GetDequeAppendInfo()
#include "pycore_dict.h"          // _PyDict_GetItem_KnownHash()
#include "pycore_finalizer_queue.h" // _PyValue_XCloseDraining()
#include "pycore_interp.h"        // PyInterpreterState.imports.modules
#include "pycore_list.h"          // PyList_GET_VALUE()
#include "pycore_long.h"          // _PyLong_GetZero()
#include "pycore_long_value.h"    // _PyValue_IntAsSsize_t()
#include "pycore_moduleobject.h"  // _PyModule_GetState()
#include "pycore_pyatomic_ft_wrappers.h"
#include "pycore_tuple.h"         // _PyTuple_PackValues()
#include "pycore_typeobject.h"    // _PyType_GetModuleState()
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_value_call.h"    // _PyValue_Vectorcall()
#include "pycore_value_slots.h"   // _Py_VALUE_THUNK_ITERNEXT()
#include "pycore_slots.h"         // _Py_value_iternext
#include "pycore_value_iter.h"    // _PyValueIterCursor
#include "pycore_value_ops.h"     // _PyValue_RichCompareBool()
#include "pycore_weakref.h"       // FT_CLEAR_WEAKREFS()

#include <stddef.h>

typedef struct {
    PyTypeObject *deque_type;
    PyTypeObject *defdict_type;
    PyTypeObject *dequeiter_type;
    PyTypeObject *dequereviter_type;
    PyTypeObject *tuplegetter_type;
} collections_state;

static inline collections_state *
get_module_state(PyObject *mod)
{
    void *state = _PyModule_GetState(mod);
    assert(state != NULL);
    return (collections_state *)state;
}

static inline collections_state *
get_module_state_by_cls(PyTypeObject *cls)
{
    void *state = _PyType_GetModuleState(cls);
    assert(state != NULL);
    return (collections_state *)state;
}

static struct PyModuleDef _collectionsmodule;

static inline collections_state *
find_module_state_by_def(PyTypeObject *type)
{
    PyObject *mod = PyType_GetModuleByDef(type, &_collectionsmodule);
    assert(mod != NULL);
    return get_module_state(mod);
}

/*[clinic input]
value_emission
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=eb7b17088bfd7215]*/

/*[clinic input]
module _collections
class _tuplegetter "_tuplegetterobject *" "clinic_state()->tuplegetter_type"
class _collections.deque "dequeobject *" "clinic_state()->deque_type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=a033cc2a8476b3f1]*/

typedef struct dequeobject dequeobject;

/* We can safely assume type to be the defining class,
 * since tuplegetter is not a base type */
#define clinic_state() (get_module_state_by_cls(type))
#include "clinic/_collectionsmodule.c.h"
#undef clinic_state

/*[python input]
class dequeobject_converter(self_converter):
    type = "dequeobject *"
[python start generated code]*/
/*[python end generated code: output=da39a3ee5e6b4b0d input=b6ae4a3ff852be2f]*/

/* collections module implementation of a deque() datatype
   Written and maintained by Raymond D. Hettinger <python@rcn.com>
*/

/* The block length may be set to any number over 1.  Larger numbers
 * reduce the number of calls to the memory allocator, give faster
 * indexing and rotation, and reduce the link to data overhead ratio.
 * Making the block length a power of two speeds-up the modulo
 * and division calculations in deque_item() and deque_ass_item().
 */

#define BLOCKLEN 64
#define CENTER ((BLOCKLEN - 1) / 2)
#define MAXFREEBLOCKS 16

/* Data for deque objects is stored in a doubly-linked list of fixed
 * length blocks.  This assures that appends or pops never move any
 * other data elements besides the one being appended or popped.
 *
 * Another advantage is that it completely avoids use of realloc(),
 * resulting in more predictable performance.
 *
 * Textbook implementations of doubly-linked lists store one datum
 * per link, but that gives them a 200% memory overhead (a prev and
 * next link for each datum) and it costs one malloc() call per data
 * element.  By using fixed-length blocks, the link to data ratio is
 * significantly improved and there are proportionally fewer calls
 * to malloc() and free().  The data blocks of consecutive pointers
 * also improve cache locality.
 *
 * The list of blocks is never empty, so d.leftblock and d.rightblock
 * are never equal to NULL.  The list is not circular.
 *
 * A deque d's first element is at d.leftblock[leftindex]
 * and its last element is at d.rightblock[rightindex].
 *
 * Unlike Python slice indices, these indices are inclusive on both
 * ends.  This makes the algorithms for left and right operations
 * more symmetrical and it simplifies the design.
 *
 * The indices, d.leftindex and d.rightindex are always in the range:
 *     0 <= index < BLOCKLEN
 *
 * And their exact relationship is:
 *     (d.leftindex + d.len - 1) % BLOCKLEN == d.rightindex
 *
 * Whenever d.leftblock == d.rightblock, then:
 *     d.leftindex + d.len - 1 == d.rightindex
 *
 * However, when d.leftblock != d.rightblock, the d.leftindex and
 * d.rightindex become indices into distinct blocks and either may
 * be larger than the other.
 *
 * Empty deques have:
 *     d.len == 0
 *     d.leftblock == d.rightblock
 *     d.leftindex == CENTER + 1
 *     d.rightindex == CENTER
 *
 * Checking for d.len == 0 is the intended way to see whether d is empty.
 */

typedef struct BLOCK {
    struct BLOCK *leftlink;
    PyValue data[BLOCKLEN];     /* required value homes in [left, right] */
    struct BLOCK *rightlink;
} block;

struct dequeobject {
    PyObject_VAR_HEAD
    block *leftblock;
    block *rightblock;
    int leftindex;              /* 0 <= leftindex < BLOCKLEN */
    int rightindex;             /* 0 <= rightindex < BLOCKLEN */
    Py_ssize_t maxlen;          /* maxlen is -1 for unbounded deques */
    size_t state;               /* incremented whenever the indices move */
    Py_ssize_t numfreeblocks;
    block *freeblocks[MAXFREEBLOCKS];
    PyObject *weakreflist;
};

#define dequeobject_CAST(op)    ((dequeobject *)(op))

/* For debug builds, add error checking to track the endpoints
 * in the chain of links.  The goal is to make sure that link
 * assignments only take place at endpoints so that links already
 * in use do not get overwritten.
 *
 * CHECK_END should happen before each assignment to a block's link field.
 * MARK_END should happen whenever a link field becomes a new endpoint.
 * This happens when new blocks are added or whenever an existing
 * block is freed leaving another existing block as the new endpoint.
 */

#ifndef NDEBUG
#define MARK_END(link)  link = NULL;
#define CHECK_END(link) assert(link == NULL);
#define CHECK_NOT_END(link) assert(link != NULL);
#else
#define MARK_END(link)
#define CHECK_END(link)
#define CHECK_NOT_END(link)
#endif

/* A simple freelisting scheme is used to minimize calls to the memory
   allocator.  It accommodates common use cases where new blocks are being
   added at about the same rate as old blocks are being freed.
 */

static inline block *
newblock(dequeobject *deque) {
    block *b;
    if (deque->numfreeblocks) {
        deque->numfreeblocks--;
        return deque->freeblocks[deque->numfreeblocks];
    }
    b = PyMem_Malloc(sizeof(block));
    if (b != NULL) {
        return b;
    }
    PyErr_NoMemory();
    return NULL;
}

static inline void
freeblock(dequeobject *deque, block *b)
{
    if (deque->numfreeblocks < MAXFREEBLOCKS) {
        deque->freeblocks[deque->numfreeblocks] = b;
        deque->numfreeblocks++;
    } else {
        PyMem_Free(b);
    }
}

static PyObject *
deque_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    dequeobject *deque;
    block *b;

    /* create dequeobject structure */
    deque = (dequeobject *)type->tp_alloc(type, 0);
    if (deque == NULL)
        return NULL;

    b = newblock(deque);
    if (b == NULL) {
        Py_DECREF(deque);
        return NULL;
    }
    MARK_END(b->leftlink);
    MARK_END(b->rightlink);

    assert(BLOCKLEN >= 2);
    Py_SET_SIZE(deque, 0);
    deque->leftblock = b;
    deque->rightblock = b;
    deque->leftindex = CENTER + 1;
    deque->rightindex = CENTER;
    deque->state = 0;
    deque->maxlen = -1;
    deque->numfreeblocks = 0;
    deque->weakreflist = NULL;

    return (PyObject *)deque;
}

/* Remove the rightmost or leftmost item and return its owner, or
   PyValue_NULL with IndexError set if the deque is empty. */
static PyValue
deque_pop_value(dequeobject *deque)
{
    PyValue item;
    block *prevblock;

    if (Py_SIZE(deque) == 0) {
        PyErr_SetString(PyExc_IndexError, "pop from an empty deque");
        return PyValue_NULL;
    }
    item = deque->rightblock->data[deque->rightindex];
    deque->rightindex--;
    Py_SET_SIZE(deque, Py_SIZE(deque) - 1);
    deque->state++;

    if (deque->rightindex < 0) {
        if (Py_SIZE(deque)) {
            prevblock = deque->rightblock->leftlink;
            assert(deque->leftblock != deque->rightblock);
            freeblock(deque, deque->rightblock);
            CHECK_NOT_END(prevblock);
            MARK_END(prevblock->rightlink);
            deque->rightblock = prevblock;
            deque->rightindex = BLOCKLEN - 1;
        } else {
            assert(deque->leftblock == deque->rightblock);
            assert(deque->leftindex == deque->rightindex+1);
            /* re-center instead of freeing a block */
            deque->leftindex = CENTER + 1;
            deque->rightindex = CENTER;
        }
    }
    return item;
}

static PyValue
deque_popleft_value(dequeobject *deque)
{
    PyValue item;
    block *prevblock;

    if (Py_SIZE(deque) == 0) {
        PyErr_SetString(PyExc_IndexError, "pop from an empty deque");
        return PyValue_NULL;
    }
    assert(deque->leftblock != NULL);
    item = deque->leftblock->data[deque->leftindex];
    deque->leftindex++;
    Py_SET_SIZE(deque, Py_SIZE(deque) - 1);
    deque->state++;

    if (deque->leftindex == BLOCKLEN) {
        if (Py_SIZE(deque)) {
            assert(deque->leftblock != deque->rightblock);
            prevblock = deque->leftblock->rightlink;
            freeblock(deque, deque->leftblock);
            CHECK_NOT_END(prevblock);
            MARK_END(prevblock->leftlink);
            deque->leftblock = prevblock;
            deque->leftindex = 0;
        } else {
            assert(deque->leftblock == deque->rightblock);
            assert(deque->leftindex == deque->rightindex+1);
            /* re-center instead of freeing a block */
            deque->leftindex = CENTER + 1;
            deque->rightindex = CENTER;
        }
    }
    return item;
}

/*[clinic input]
@critical_section
_collections.deque.pop as deque_pop

    deque: dequeobject

Remove and return the rightmost element.
[clinic start generated code]*/

static PyValue
deque_pop_impl(dequeobject *deque)
/*[clinic end generated code: output=69fdfef3ca11c75e input=55c5b6a8ad51d72f]*/
{
    return deque_pop_value(deque);
}

/*[clinic input]
@critical_section
_collections.deque.popleft as deque_popleft

     deque: dequeobject

Remove and return the leftmost element.
[clinic start generated code]*/

static PyValue
deque_popleft_impl(dequeobject *deque)
/*[clinic end generated code: output=b10cfea5491fbe75 input=1571ce88fe3053de]*/
{
    return deque_popleft_value(deque);
}

/* The deque's size limit is d.maxlen.  The limit can be zero or positive.
 * If there is no limit, then d.maxlen == -1.
 *
 * After an item is added to a deque, we check to see if the size has
 * grown past the limit. If it has, we get the size back down to the limit
 * by popping an item off of the opposite end.  The methods that can
 * trigger this are append(), appendleft(), extend(), and extendleft().
 *
 * The macro to check whether a deque needs to be trimmed uses a single
 * unsigned test that returns true whenever 0 <= maxlen < Py_SIZE(deque).
 */

#define NEEDS_TRIM(deque, maxlen) ((size_t)(maxlen) < (size_t)(Py_SIZE(deque)))

static Py_NO_INLINE _Py_COLD_FUNCTION int
deque_append_newblock_lock_held(dequeobject *deque, PyValue item,
                                Py_ssize_t maxlen)
{
    block *b = newblock(deque);
    if (b == NULL) {
        PyValue_CLOSE(item);
        return -1;
    }
    b->leftlink = deque->rightblock;
    CHECK_END(deque->rightblock->rightlink);
    deque->rightblock->rightlink = b;
    deque->rightblock = b;
    MARK_END(b->rightlink);
    Py_SET_SIZE(deque, Py_SIZE(deque) + 1);
    deque->rightindex = 0;
    _PyValue_CheckHome(item);
    b->data[0] = item;
    if (NEEDS_TRIM(deque, maxlen)) {
        PyValue olditem = deque_popleft_value(deque);
        _PyValue_XCloseDraining(olditem);
    } else {
        deque->state++;
    }
    return 0;
}

static Py_NO_INLINE _Py_COLD_FUNCTION void
deque_append_trim_lock_held(dequeobject *deque)
{
    PyValue olditem = deque_popleft_value(deque);
    _PyValue_XCloseDraining(olditem);
}

static Py_NO_INLINE PyValue
deque_append_newblock_none(dequeobject *deque, PyValue item)
{
    if (deque_append_newblock_lock_held(deque, item, deque->maxlen) < 0) {
        return PyValue_NULL;
    }
    return PyValue_None;
}

static Py_NO_INLINE PyValue
deque_append_trim_none(dequeobject *deque)
{
    deque_append_trim_lock_held(deque);
    return PyValue_None;
}

static inline int
deque_append_lock_held(dequeobject *deque, PyValue item, Py_ssize_t maxlen)
{
    Py_ssize_t ridx = deque->rightindex;
    if (Py_UNLIKELY(ridx == BLOCKLEN - 1)) {
        return deque_append_newblock_lock_held(deque, item, maxlen);
    }
    Py_ssize_t len = Py_SIZE(deque) + 1;
    Py_SET_SIZE(deque, len);
    ridx++;
    deque->rightindex = (int)ridx;
    _PyValue_CheckHome(item);
    deque->rightblock->data[ridx] = item;
    if (Py_UNLIKELY((size_t)maxlen < (size_t)len)) {
        deque_append_trim_lock_held(deque);
    } else {
        deque->state++;
    }
    return 0;
}

/*[clinic input]
@critical_section
_collections.deque.append as deque_append

    deque: dequeobject
    item: object
    /

Add an element to the right side of the deque.
[clinic start generated code]*/

static PyValue
deque_append_impl(dequeobject *deque, PyValueBorrow item)
/*[clinic end generated code: output=28b9dfcb019ebb74 input=b0eeeb09b9f5cf18]*/
{
    Py_ssize_t ridx = deque->rightindex;
    if (Py_UNLIKELY(ridx == BLOCKLEN - 1)) {
        return deque_append_newblock_none(deque, PyValue_DUP(item));
    }
    PyValue owned = PyValue_DUP(item);
    Py_ssize_t len = Py_SIZE(deque) + 1;
    Py_SET_SIZE(deque, len);
    ridx++;
    deque->rightindex = (int)ridx;
    _PyValue_CheckHome(owned);
    deque->rightblock->data[ridx] = owned;
    if (Py_UNLIKELY((size_t)deque->maxlen < (size_t)len)) {
        return deque_append_trim_none(deque);
    }
    deque->state++;
    return PyValue_None;
}

static inline int
deque_appendleft_lock_held(dequeobject *deque, PyValue item,
                           Py_ssize_t maxlen)
{
    if (deque->leftindex == 0) {
        block *b = newblock(deque);
        if (b == NULL) {
            PyValue_CLOSE(item);
            return -1;
        }
        b->rightlink = deque->leftblock;
        CHECK_END(deque->leftblock->leftlink);
        deque->leftblock->leftlink = b;
        deque->leftblock = b;
        MARK_END(b->leftlink);
        deque->leftindex = BLOCKLEN;
    }
    Py_SET_SIZE(deque, Py_SIZE(deque) + 1);
    deque->leftindex--;
    _PyValue_CheckHome(item);
    deque->leftblock->data[deque->leftindex] = item;
    if (NEEDS_TRIM(deque, maxlen)) {
        PyValue olditem = deque_pop_value(deque);
        _PyValue_XCloseDraining(olditem);
    } else {
        deque->state++;
    }
    return 0;
}

/*[clinic input]
@critical_section
_collections.deque.appendleft as deque_appendleft

    deque: dequeobject
    item: object
    /

Add an element to the left side of the deque.
[clinic start generated code]*/

static PyValue
deque_appendleft_impl(dequeobject *deque, PyValueBorrow item)
/*[clinic end generated code: output=5b11a92e17d3d452 input=236c2fbceaf08e14]*/
{
    PyValue owned = PyValue_DUP(item);
    if (deque_appendleft_lock_held(deque, owned, deque->maxlen) < 0)
        return PyValue_NULL;
    return PyValue_None;
}

static PyObject*
finalize_iterator(PyObject *it)
{
    if (PyErr_Occurred()) {
        if (PyErr_ExceptionMatches(PyExc_StopIteration))
            PyErr_Clear();
        else {
            Py_DECREF(it);
            return NULL;
        }
    }
    Py_DECREF(it);
    Py_RETURN_NONE;
}

/* Run an iterator to exhaustion.  Shortcut for
   the extend/extendleft methods when maxlen == 0. */
static PyObject*
consume_iterator(PyObject *it)
{
    _PyValueIterCursor cur;
    _PyValueIterCursor_Init(&cur, it);
    for (;;) {
        _PyStatusValue step = _PyValueIterCursor_Step(&cur);
        if (step.status != PYGEN_NEXT) {
            PyValue_XCLOSE(step.value);
            break;
        }
        PyValue_CLOSE(step.value);
    }
    return finalize_iterator(it);
}

/*[clinic input]
@critical_section
_collections.deque.extend as deque_extend

    deque: dequeobject
    iterable: object
    /

Extend the right side of the deque with elements from the iterable.
[clinic start generated code]*/

static PyValue
deque_extend_impl(dequeobject *deque, PyValueBorrow iterable)
/*[clinic end generated code: output=3e5bc2e11098cba2 input=85861954127c81da]*/
{
    PyObject *it;
    Py_ssize_t maxlen = deque->maxlen;

    /* Handle case where id(deque) == id(iterable) */
    if (PyValue_Is(PyValue_FromObjectBorrow(deque), iterable)) {
        PyValue result;
        PyObject *s = _PyValue_SequenceList(PyValue_FromObjectBorrow((PyObject *)deque));
        if (s == NULL)
            return PyValue_NULL;
        result = deque_extend_impl(deque, PyValue_FromObjectBorrow(s));
        Py_DECREF(s);
        return result;
    }

    it = _PyValue_GetIter(iterable);
    if (it == NULL)
        return PyValue_NULL;

    if (maxlen == 0)
        return _PyValue_FromObjectResult(consume_iterator(it));

    /* Space saving heuristic.  Start filling from the left */
    if (Py_SIZE(deque) == 0) {
        assert(deque->leftblock == deque->rightblock);
        assert(deque->leftindex == deque->rightindex+1);
        deque->leftindex = 1;
        deque->rightindex = 0;
    }

    _PyValueIterCursor cur;
    _PyValueIterCursor_Init(&cur, it);
    for (;;) {
        _PyStatusValue step = _PyValueIterCursor_Step(&cur);
        if (step.status != PYGEN_NEXT) {
            PyValue_XCLOSE(step.value);
            break;
        }
        if (deque_append_lock_held(deque, step.value, maxlen) < 0) {
            Py_DECREF(it);
            return PyValue_NULL;
        }
    }
    return _PyValue_FromObjectResult(finalize_iterator(it));
}

/*[clinic input]
@critical_section
_collections.deque.extendleft as deque_extendleft

    deque: dequeobject
    iterable: object
    /

Extend the left side of the deque with elements from the iterable.
[clinic start generated code]*/

static PyValue
deque_extendleft_impl(dequeobject *deque, PyValueBorrow iterable)
/*[clinic end generated code: output=79f1231dfee29e1e input=640dabd086115689]*/
{
    PyObject *it;
    Py_ssize_t maxlen = deque->maxlen;

    /* Handle case where id(deque) == id(iterable) */
    if (PyValue_Is(PyValue_FromObjectBorrow(deque), iterable)) {
        PyValue result;
        PyObject *s = _PyValue_SequenceList(PyValue_FromObjectBorrow((PyObject *)deque));
        if (s == NULL)
            return PyValue_NULL;
        result = deque_extendleft_impl(deque, PyValue_FromObjectBorrow(s));
        Py_DECREF(s);
        return result;
    }

    it = _PyValue_GetIter(iterable);
    if (it == NULL)
        return PyValue_NULL;

    if (maxlen == 0)
        return _PyValue_FromObjectResult(consume_iterator(it));

    /* Space saving heuristic.  Start filling from the right */
    if (Py_SIZE(deque) == 0) {
        assert(deque->leftblock == deque->rightblock);
        assert(deque->leftindex == deque->rightindex+1);
        deque->leftindex = BLOCKLEN - 1;
        deque->rightindex = BLOCKLEN - 2;
    }

    _PyValueIterCursor cur;
    _PyValueIterCursor_Init(&cur, it);
    for (;;) {
        _PyStatusValue step = _PyValueIterCursor_Step(&cur);
        if (step.status != PYGEN_NEXT) {
            PyValue_XCLOSE(step.value);
            break;
        }
        if (deque_appendleft_lock_held(deque, step.value, maxlen) < 0) {
            Py_DECREF(it);
            return PyValue_NULL;
        }
    }
    return _PyValue_FromObjectResult(finalize_iterator(it));
}

static PyObject *
deque_inplace_concat(PyObject *self, PyObject *other)
{
    dequeobject *deque = dequeobject_CAST(self);
    PyValue result;

    // deque_extend is thread-safe
    Py_BEGIN_CRITICAL_SECTION(deque);
    result = deque_extend_impl(deque, PyValue_FromObjectBorrow(other));
    Py_END_CRITICAL_SECTION();
    if (PyValue_IsNull(result))
        return NULL;
    Py_INCREF(deque);
    PyValue_CLOSE(result);
    return (PyObject *)deque;
}

/*[clinic input]
@critical_section
_collections.deque.copy as deque_copy

    deque: dequeobject

Return a shallow copy of a deque.
[clinic start generated code]*/

static PyValue
deque_copy_impl(dequeobject *deque)
/*[clinic end generated code: output=c0d3f48f394420af input=51d2ed1a23bab5e2]*/
{
    dequeobject *old_deque = deque;
    collections_state *state = find_module_state_by_def(Py_TYPE(deque));
    if (Py_IS_TYPE(deque, state->deque_type)) {
        dequeobject *new_deque;
        Py_ssize_t n = Py_SIZE(deque);

        new_deque = (dequeobject *)deque_new(state->deque_type, NULL, NULL);
        if (new_deque == NULL)
            return PyValue_NULL;
        new_deque->maxlen = old_deque->maxlen;

        /* Copy elements directly by walking the block structure.
         * This is safe because the caller holds the deque lock and
         * the new deque is not yet visible to other threads.
         */
        if (n > 0) {
            block *b = old_deque->leftblock;
            Py_ssize_t index = old_deque->leftindex;

            /* Space saving heuristic.  Start filling from the left */
            assert(new_deque->leftblock == new_deque->rightblock);
            assert(new_deque->leftindex == new_deque->rightindex + 1);
            new_deque->leftindex = 1;
            new_deque->rightindex = 0;

            for (Py_ssize_t i = 0; i < n; i++) {
                PyValue item = PyValue_DUP(b->data[index]);
                if (deque_append_lock_held(new_deque, item,
                                           new_deque->maxlen) < 0) {
                    Py_DECREF(new_deque);
                    return PyValue_NULL;
                }
                index++;
                if (index == BLOCKLEN) {
                    b = b->rightlink;
                    index = 0;
                }
            }
        }
        return _PyValue_FromObjectResult((PyObject *)new_deque);
    }
    if (old_deque->maxlen < 0) {
        PyValue result = _PyValue_CallOneArg(_PyThreadState_GET(),
            PyValue_FromObjectBorrow((PyObject *)Py_TYPE(deque)),
            PyValue_FromObjectBorrow((PyObject *)deque));
        if (!PyValue_IsNull(result) &&
            (!PyValue_IsObject(result) ||
             !PyObject_TypeCheck(PyValue_AsKnownObjectBorrow(result),
                                 state->deque_type))) {
            PyErr_Format(PyExc_TypeError,
                         "%.200s() must return a deque, not %.200s",
                         Py_TYPE(deque)->tp_name,
                         PyValue_TYPE(result)->tp_name);
            PyValue_CLOSE(result);
            return PyValue_NULL;
        }
        return result;
    }
    else {
        PyValue args[2] = {
            PyValue_DUP(PyValue_FromObjectBorrow((PyObject *)deque)),
            PyValue_FromInt64(old_deque->maxlen),
        };
        if (PyValue_IsNull(args[1])) {
            PyValue_CLOSE(args[0]);
            return PyValue_NULL;
        }
        PyValue result = _PyValue_Vectorcall(
            PyValue_FromObjectBorrow((PyObject *)Py_TYPE(deque)), args, 2, NULL);
        PyValue_CLOSE(args[0]);
        PyValue_CLOSE(args[1]);
        if (!PyValue_IsNull(result) &&
            (!PyValue_IsObject(result) ||
             !PyObject_TypeCheck(PyValue_AsKnownObjectBorrow(result),
                                 state->deque_type))) {
            PyErr_Format(PyExc_TypeError,
                         "%.200s() must return a deque, not %.200s",
                         Py_TYPE(deque)->tp_name, PyValue_TYPE(result)->tp_name);
            PyValue_CLOSE(result);
            return PyValue_NULL;
        }
        return result;
    }
}

/*[clinic input]
@critical_section
_collections.deque.__copy__ as deque___copy__ = _collections.deque.copy

Return a shallow copy of a deque.
[clinic start generated code]*/

static PyValue
deque___copy___impl(dequeobject *deque)
/*[clinic end generated code: output=a2cf806c73ae0c95 input=f5464036f9686a55]*/
{
    return deque_copy_impl(deque);
}

/*[clinic input]
@critical_section
_collections.deque.__add__ as deque_concat

    deque: dequeobject
    other: object
    /
[clinic start generated code]*/

static PyObject *
deque_concat_impl(dequeobject *deque, PyObject *other)
/*[clinic end generated code: output=fa6c28f7752f0b28 input=1816c51a4c6c4f05]*/
{
    PyObject *new_deque;
    PyValue copy, result;
    int rv;

    collections_state *state = find_module_state_by_def(Py_TYPE(deque));
    rv = PyObject_IsInstance(other, (PyObject *)state->deque_type);
    if (rv <= 0) {
        if (rv == 0) {
            PyErr_Format(PyExc_TypeError,
                         "can only concatenate deque (not \"%.200s\") to deque",
                         Py_TYPE(other)->tp_name);
        }
        return NULL;
    }

    copy = deque_copy_impl(deque);
    if (PyValue_IsNull(copy))
        return NULL;
    new_deque = PyValue_AsKnownObjectSteal(copy);

    // It's safe to not acquire the per-object lock for new_deque; it's
    // invisible to other threads.
    result = deque_extend_impl((dequeobject *)new_deque,
                               PyValue_FromObjectBorrow(other));
    if (PyValue_IsNull(result)) {
        Py_DECREF(new_deque);
        return NULL;
    }
    PyValue_CLOSE(result);
    return new_deque;
}

static int
deque_clear(PyObject *self)
{
    block *b;
    block *prevblock;
    block *leftblock;
    Py_ssize_t leftindex;
    Py_ssize_t n, m;
    PyValue item;
    PyValue *itemptr, *limit;
    dequeobject *deque = dequeobject_CAST(self);

    if (Py_SIZE(deque) == 0)
        return 0;

    /* During the process of clearing a deque, decrefs can cause the
       deque to mutate.  To avoid fatal confusion, we have to make the
       deque empty before clearing the blocks and never refer to
       anything via deque->ref while clearing.  (This is the same
       technique used for clearing lists, sets, and dicts.)

       Making the deque empty requires allocating a new empty block.  In
       the unlikely event that memory is full, we fall back to an
       alternate method that doesn't require a new block.  Repeating
       pops in a while-loop is slower, possibly re-entrant (and a clever
       adversary could cause it to never terminate).
    */

    if (deque->numfreeblocks) {
        deque->numfreeblocks--;
        b = deque->freeblocks[deque->numfreeblocks];
    }
    else {
        b = PyMem_Malloc(sizeof(block));
    }
    if (b == NULL) {
        goto alternate_method;
    }

    /* Remember the old size, leftblock, and leftindex */
    n = Py_SIZE(deque);
    leftblock = deque->leftblock;
    leftindex = deque->leftindex;

    /* Set the deque to be empty using the newly allocated block */
    MARK_END(b->leftlink);
    MARK_END(b->rightlink);
    Py_SET_SIZE(deque, 0);
    deque->leftblock = b;
    deque->rightblock = b;
    deque->leftindex = CENTER + 1;
    deque->rightindex = CENTER;
    deque->state++;

    /* Now the old size, leftblock, and leftindex are disconnected from
       the empty deque and we can use them to decref the pointers.
    */
    m = (BLOCKLEN - leftindex > n) ? n : BLOCKLEN - leftindex;
    itemptr = &leftblock->data[leftindex];
    limit = itemptr + m;
    n -= m;
    while (1) {
        if (itemptr == limit) {
            if (n == 0)
                break;
            CHECK_NOT_END(leftblock->rightlink);
            prevblock = leftblock;
            leftblock = leftblock->rightlink;
            m = (n > BLOCKLEN) ? BLOCKLEN : n;
            itemptr = leftblock->data;
            limit = itemptr + m;
            n -= m;
            freeblock(deque, prevblock);
        }
        item = *(itemptr++);
        PyValue_CLOSE(item);
    }
    CHECK_END(leftblock->rightlink);
    freeblock(deque, leftblock);
    return 0;

  alternate_method:
    while (Py_SIZE(deque)) {
        item = deque_pop_value(deque);
        assert (!PyValue_IsNull(item));
        PyValue_CLOSE(item);
    }
    return 0;
}

/*[clinic input]
@critical_section
_collections.deque.clear as deque_clearmethod

    deque: dequeobject

Remove all elements from the deque.
[clinic start generated code]*/

static PyValue
deque_clearmethod_impl(dequeobject *deque)
/*[clinic end generated code: output=1d7a93640fa05e7d input=3a22e9605d20c5e9]*/
{
    (void)deque_clear((PyObject *)deque);
    return PyValue_None;
}

/*[clinic input]
@critical_section
_collections.deque.__imul__ as deque_inplace_repeat

    deque: dequeobject
    n: Py_ssize_t
    /
[clinic start generated code]*/

static PyObject *
deque_inplace_repeat_impl(dequeobject *deque, Py_ssize_t n)
/*[clinic end generated code: output=e9052495a8eb46f9 input=0ebbaedad03b8abf]*/
{
    Py_ssize_t i, m, size;
    PyObject *seq;
    PyValue rv;

    size = Py_SIZE(deque);
    if (size == 0 || n == 1) {
        return Py_NewRef(deque);
    }

    if (n <= 0) {
        (void)deque_clear((PyObject *)deque);
        return Py_NewRef(deque);
    }

    if (size == 1) {
        /* common case, repeating a single element */
        PyValue item = deque->leftblock->data[deque->leftindex];

        if (deque->maxlen >= 0 && n > deque->maxlen)
            n = deque->maxlen;

        deque->state++;
        for (i = 0 ; i < n-1 ; ) {
            if (deque->rightindex == BLOCKLEN - 1) {
                block *b = newblock(deque);
                if (b == NULL) {
                    Py_SET_SIZE(deque, Py_SIZE(deque) + i);
                    return NULL;
                }
                b->leftlink = deque->rightblock;
                CHECK_END(deque->rightblock->rightlink);
                deque->rightblock->rightlink = b;
                deque->rightblock = b;
                MARK_END(b->rightlink);
                deque->rightindex = -1;
            }
            m = n - 1 - i;
            if (m > BLOCKLEN - 1 - deque->rightindex)
                m = BLOCKLEN - 1 - deque->rightindex;
            i += m;
            while (m--) {
                deque->rightindex++;
                deque->rightblock->data[deque->rightindex] = PyValue_DUP(item);
            }
        }
        Py_SET_SIZE(deque, Py_SIZE(deque) + i);
        return Py_NewRef(deque);
    }

    if ((size_t)size > PY_SSIZE_T_MAX / (size_t)n) {
        return PyErr_NoMemory();
    }

    seq = _PyValue_SequenceList(PyValue_FromObjectBorrow((PyObject *)deque));
    if (seq == NULL)
        return seq;

    /* Reduce the number of repetitions when maxlen would be exceeded */
    if (deque->maxlen >= 0 && n * size > deque->maxlen)
        n = (deque->maxlen + size - 1) / size;

    for (i = 0 ; i < n-1 ; i++) {
        rv = deque_extend_impl(deque, PyValue_FromObjectBorrow(seq));
        if (PyValue_IsNull(rv)) {
            Py_DECREF(seq);
            return NULL;
        }
        PyValue_CLOSE(rv);
    }
    Py_INCREF(deque);
    Py_DECREF(seq);
    return (PyObject *)deque;
}

static PyObject *
deque_repeat(PyObject *self, Py_ssize_t n)
{
    dequeobject *deque = dequeobject_CAST(self);
    dequeobject *new_deque;
    PyValue copy;
    PyObject *rv;

    Py_BEGIN_CRITICAL_SECTION(deque);
    copy = deque_copy_impl(deque);
    Py_END_CRITICAL_SECTION();
    if (PyValue_IsNull(copy))
        return NULL;
    new_deque = (dequeobject *)PyValue_AsKnownObjectSteal(copy);
    // It's safe to not acquire the per-object lock for new_deque; it's
    // invisible to other threads.
    rv = deque_inplace_repeat_impl(new_deque, n);
    Py_DECREF(new_deque);
    return rv;
}

/* The rotate() method is part of the public API and is used internally
as a primitive for other methods.

Rotation by 1 or -1 is a common case, so any optimizations for high
volume rotations should take care not to penalize the common case.

Conceptually, a rotate by one is equivalent to a pop on one side and an
append on the other.  However, a pop/append pair is unnecessarily slow
because it requires an incref/decref pair for an object located randomly
in memory.  It is better to just move the object pointer from one block
to the next without changing the reference count.

When moving batches of pointers, it is tempting to use memcpy() but that
proved to be slower than a simple loop for a variety of reasons.
Memcpy() cannot know in advance that we're copying pointers instead of
bytes, that the source and destination are pointer aligned and
non-overlapping, that moving just one pointer is a common case, that we
never need to move more than BLOCKLEN pointers, and that at least one
pointer is always moved.

For high volume rotations, newblock() and freeblock() are never called
more than once.  Previously emptied blocks are immediately reused as a
destination block.  If a block is left-over at the end, it is freed.
*/

static int
_deque_rotate(dequeobject *deque, Py_ssize_t n)
{
    block *b = NULL;
    block *leftblock = deque->leftblock;
    block *rightblock = deque->rightblock;
    Py_ssize_t leftindex = deque->leftindex;
    Py_ssize_t rightindex = deque->rightindex;
    Py_ssize_t len=Py_SIZE(deque), halflen=len>>1;
    int rv = -1;

    if (len <= 1)
        return 0;
    if (n > halflen || n < -halflen) {
        n %= len;
        if (n > halflen)
            n -= len;
        else if (n < -halflen)
            n += len;
    }
    assert(len > 1);
    assert(-halflen <= n && n <= halflen);

    deque->state++;
    while (n > 0) {
        if (leftindex == 0) {
            if (b == NULL) {
                b = newblock(deque);
                if (b == NULL)
                    goto done;
            }
            b->rightlink = leftblock;
            CHECK_END(leftblock->leftlink);
            leftblock->leftlink = b;
            leftblock = b;
            MARK_END(b->leftlink);
            leftindex = BLOCKLEN;
            b = NULL;
        }
        assert(leftindex > 0);
        {
            PyValue *src, *dest;
            Py_ssize_t m = n;

            if (m > rightindex + 1)
                m = rightindex + 1;
            if (m > leftindex)
                m = leftindex;
            assert (m > 0 && m <= len);
            rightindex -= m;
            leftindex -= m;
            src = &rightblock->data[rightindex + 1];
            dest = &leftblock->data[leftindex];
            n -= m;
            do {
                *(dest++) = *(src++);
            } while (--m);
        }
        if (rightindex < 0) {
            assert(leftblock != rightblock);
            assert(b == NULL);
            b = rightblock;
            CHECK_NOT_END(rightblock->leftlink);
            rightblock = rightblock->leftlink;
            MARK_END(rightblock->rightlink);
            rightindex = BLOCKLEN - 1;
        }
    }
    while (n < 0) {
        if (rightindex == BLOCKLEN - 1) {
            if (b == NULL) {
                b = newblock(deque);
                if (b == NULL)
                    goto done;
            }
            b->leftlink = rightblock;
            CHECK_END(rightblock->rightlink);
            rightblock->rightlink = b;
            rightblock = b;
            MARK_END(b->rightlink);
            rightindex = -1;
            b = NULL;
        }
        assert (rightindex < BLOCKLEN - 1);
        {
            PyValue *src, *dest;
            Py_ssize_t m = -n;

            if (m > BLOCKLEN - leftindex)
                m = BLOCKLEN - leftindex;
            if (m > BLOCKLEN - 1 - rightindex)
                m = BLOCKLEN - 1 - rightindex;
            assert (m > 0 && m <= len);
            src = &leftblock->data[leftindex];
            dest = &rightblock->data[rightindex + 1];
            leftindex += m;
            rightindex += m;
            n += m;
            do {
                *(dest++) = *(src++);
            } while (--m);
        }
        if (leftindex == BLOCKLEN) {
            assert(leftblock != rightblock);
            assert(b == NULL);
            b = leftblock;
            CHECK_NOT_END(leftblock->rightlink);
            leftblock = leftblock->rightlink;
            MARK_END(leftblock->leftlink);
            leftindex = 0;
        }
    }
    rv = 0;
done:
    if (b != NULL)
        freeblock(deque, b);
    deque->leftblock = leftblock;
    deque->rightblock = rightblock;
    deque->leftindex = leftindex;
    deque->rightindex = rightindex;

    return rv;
}

/*[clinic input]
@permit_long_summary
@critical_section
_collections.deque.rotate as deque_rotate

    deque: dequeobject
    n: Py_ssize_t = 1
    /

Rotate the deque n steps to the right.  If n is negative, rotates left.
[clinic start generated code]*/

static PyValue
deque_rotate_impl(dequeobject *deque, Py_ssize_t n)
/*[clinic end generated code: output=0f072e8001f387c1 input=3543c3b2297de8f1]*/
{
    if (!_deque_rotate(deque, n))
        return PyValue_None;
    return PyValue_NULL;
}

/*[clinic input]
@critical_section
_collections.deque.reverse as deque_reverse

    deque: dequeobject

Reverse *IN PLACE*.
[clinic start generated code]*/

static PyValue
deque_reverse_impl(dequeobject *deque)
/*[clinic end generated code: output=f2438e2fda8a6a36 input=26f4167fd623027f]*/
{
    block *leftblock = deque->leftblock;
    block *rightblock = deque->rightblock;
    Py_ssize_t leftindex = deque->leftindex;
    Py_ssize_t rightindex = deque->rightindex;
    Py_ssize_t n = Py_SIZE(deque) >> 1;
    PyValue tmp;

    while (--n >= 0) {
        /* Validate that pointers haven't met in the middle */
        assert(leftblock != rightblock || leftindex < rightindex);
        CHECK_NOT_END(leftblock);
        CHECK_NOT_END(rightblock);

        /* Swap */
        tmp = leftblock->data[leftindex];
        leftblock->data[leftindex] = rightblock->data[rightindex];
        rightblock->data[rightindex] = tmp;

        /* Advance left block/index pair */
        leftindex++;
        if (leftindex == BLOCKLEN) {
            leftblock = leftblock->rightlink;
            leftindex = 0;
        }

        /* Step backwards with the right block/index pair */
        rightindex--;
        if (rightindex < 0) {
            rightblock = rightblock->leftlink;
            rightindex = BLOCKLEN - 1;
        }
    }
    return PyValue_None;
}

/*[clinic input]
@critical_section
_collections.deque.count as deque_count

    deque: dequeobject
    value as v: object
    /

Return number of occurrences of value.
[clinic start generated code]*/

static PyValue
deque_count_impl(dequeobject *deque, PyValueBorrow v)
/*[clinic end generated code: output=7cbeb230d23b52dc input=4ef67ef2b34dc1fc]*/
{
    block *b = deque->leftblock;
    Py_ssize_t index = deque->leftindex;
    Py_ssize_t n = Py_SIZE(deque);
    Py_ssize_t count = 0;
    size_t start_state = deque->state;
    PyValue item;
    PyValueBorrow query = v;
    int cmp;

    while (--n >= 0) {
        CHECK_NOT_END(b);
        item = PyValue_DUP(b->data[index]);
        cmp = _PyValue_RichCompareBool(item, query, Py_EQ);
        PyValue_CLOSE(item);
        if (cmp < 0)
            return PyValue_NULL;
        count += cmp;

        if (start_state != deque->state) {
            PyErr_SetString(PyExc_RuntimeError,
                            "deque mutated during iteration");
            return PyValue_NULL;
        }

        /* Advance left block/index pair */
        index++;
        if (index == BLOCKLEN) {
            b = b->rightlink;
            index = 0;
        }
    }
    return PyValue_FromInt64(count);
}

/*[clinic input]
@critical_section
_collections.deque.__contains__ as deque_contains
    deque: dequeobject
    v: object
    /
[clinic start generated code]*/

static int
deque_contains_impl(dequeobject *deque, PyObject *v)
/*[clinic end generated code: output=5e7718757d3063bf input=8dd115a2cdaf0f23]*/
{
    block *b = deque->leftblock;
    Py_ssize_t index = deque->leftindex;
    Py_ssize_t n = Py_SIZE(deque);
    size_t start_state = deque->state;
    PyValue item;
    PyValueBorrow query = PyValue_FromObjectBorrow(v);
    int cmp;

    while (--n >= 0) {
        CHECK_NOT_END(b);
        item = PyValue_DUP(b->data[index]);
        cmp = _PyValue_RichCompareBool(item, query, Py_EQ);
        PyValue_CLOSE(item);
        if (cmp) {
            return cmp;
        }
        if (start_state != deque->state) {
            PyErr_SetString(PyExc_RuntimeError,
                            "deque mutated during iteration");
            return -1;
        }
        index++;
        if (index == BLOCKLEN) {
            b = b->rightlink;
            index = 0;
        }
    }
    return 0;
}

static Py_ssize_t
deque_len(PyObject *self)
{
    PyVarObject *deque = _PyVarObject_CAST(self);
    return FT_ATOMIC_LOAD_SSIZE(deque->ob_size);
}

/*[clinic input]
@critical_section
@text_signature "($self, value, [start, [stop]])"
_collections.deque.index as deque_index

    deque: dequeobject
    value as v: object
    start: slice_index(accept={int}) = 0
    stop: slice_index(accept={int}, c_default="PY_SSIZE_T_MAX") = sys.maxsize
    /

Return first index of value.

Raises ValueError if the value is not present.
[clinic start generated code]*/

static PyValue
deque_index_impl(dequeobject *deque, PyValueBorrow v, Py_ssize_t start,
                 Py_ssize_t stop)
/*[clinic end generated code: output=966981167a4cacfd input=0d8a06e09bbd8aa8]*/
{
    Py_ssize_t i, n;
    PyValue item;
    PyValueBorrow query = v;
    block *b = deque->leftblock;
    Py_ssize_t index = deque->leftindex;
    size_t start_state = deque->state;
    int cmp;
    Py_ssize_t size = Py_SIZE(deque);

    if (start < 0) {
        start += size;
        if (start < 0)
            start = 0;
    }
    if (stop < 0) {
        stop += size;
        if (stop < 0)
            stop = 0;
    }
    if (stop > size)
        stop = size;
    if (start > stop)
        start = stop;
    assert(0 <= start && start <= stop && stop <= size);

    for (i=0 ; i < start - BLOCKLEN ; i += BLOCKLEN) {
        b = b->rightlink;
    }
    for ( ; i < start ; i++) {
        index++;
        if (index == BLOCKLEN) {
            b = b->rightlink;
            index = 0;
        }
    }

    n = stop - i;
    while (--n >= 0) {
        CHECK_NOT_END(b);
        item = PyValue_DUP(b->data[index]);
        cmp = _PyValue_RichCompareBool(item, query, Py_EQ);
        PyValue_CLOSE(item);
        if (cmp > 0)
            return PyValue_FromInt64(stop - n - 1);
        if (cmp < 0)
            return PyValue_NULL;
        if (start_state != deque->state) {
            PyErr_SetString(PyExc_RuntimeError,
                            "deque mutated during iteration");
            return PyValue_NULL;
        }
        index++;
        if (index == BLOCKLEN) {
            b = b->rightlink;
            index = 0;
        }
    }
    PyErr_SetString(PyExc_ValueError, "deque.index(x): x not in deque");
    return PyValue_NULL;
}

/* insert(), remove(), and delitem() are implemented in terms of
   rotate() for simplicity and reasonable performance near the end
   points.  If for some reason these methods become popular, it is not
   hard to re-implement this using direct data movement (similar to
   the code used in list slice assignments) and achieve a performance
   boost (by moving each pointer only once instead of twice).
*/

/*[clinic input]
@critical_section
_collections.deque.insert as deque_insert

    deque: dequeobject
    index: Py_ssize_t
    value: object
    /

Insert value before index.
[clinic start generated code]*/

static PyValue
deque_insert_impl(dequeobject *deque, Py_ssize_t index, PyValueBorrow value)
/*[clinic end generated code: output=e2f5085663684dab input=dbee706586cc9cde]*/
{
    Py_ssize_t n = Py_SIZE(deque);
    PyValue rv;

    if (deque->maxlen == Py_SIZE(deque)) {
        PyErr_SetString(PyExc_IndexError, "deque already at its maximum size");
        return PyValue_NULL;
    }
    if (index >= n)
        return deque_append_impl(deque, value);
    if (index <= -n || index == 0)
        return deque_appendleft_impl(deque, value);
    if (_deque_rotate(deque, -index))
        return PyValue_NULL;
    if (index < 0)
        rv = deque_append_impl(deque, value);
    else
        rv = deque_appendleft_impl(deque, value);
    if (PyValue_IsNull(rv))
        return PyValue_NULL;
    PyValue_CLOSE(rv);
    if (_deque_rotate(deque, index))
        return PyValue_NULL;
    return PyValue_None;
}

static int
valid_index(Py_ssize_t i, Py_ssize_t limit)
{
    /* The cast to size_t lets us use just a single comparison
       to check whether i is in the range: 0 <= i < limit */
    return (size_t) i < (size_t) limit;
}

static PyValue
deque_get_value(dequeobject *deque, Py_ssize_t i)
{
    block *b;
    Py_ssize_t n, index=i;

    if (!valid_index(i, Py_SIZE(deque))) {
        PyErr_SetString(PyExc_IndexError, "deque index out of range");
        return PyValue_NULL;
    }

    if (i == 0) {
        i = deque->leftindex;
        b = deque->leftblock;
    } else if (i == Py_SIZE(deque) - 1) {
        i = deque->rightindex;
        b = deque->rightblock;
    } else {
        i += deque->leftindex;
        n = (Py_ssize_t)((size_t) i / BLOCKLEN);
        i = (Py_ssize_t)((size_t) i % BLOCKLEN);
        if (index < (Py_SIZE(deque) >> 1)) {
            b = deque->leftblock;
            while (--n >= 0)
                b = b->rightlink;
        } else {
            n = (Py_ssize_t)(
                    ((size_t)(deque->leftindex + Py_SIZE(deque) - 1))
                    / BLOCKLEN - n);
            b = deque->rightblock;
            while (--n >= 0)
                b = b->leftlink;
        }
    }
    return PyValue_DUP(b->data[i]);
}

/*[clinic input]
@critical_section
_collections.deque.__getitem__ as deque_item
    deque: dequeobject
    i: Py_ssize_t
    /
[clinic start generated code]*/

static PyObject *
deque_item_impl(dequeobject *deque, Py_ssize_t i)
/*[clinic end generated code: output=52e62af1427d61ef input=89f14f06b29122a1]*/
{
    PyValue item_v = deque_get_value(deque, i);
    return PyValue_IsNull(item_v) ? NULL : _PyValue_AsObjectStealAt(item_v, BOX_SITE_FIELD);
}

/* The value sq_item row: the item's owner, or PyValue_NULL with IndexError. */
static PyValue
deque_item_value(PyObject *op, Py_ssize_t i)
{
    PyValue item;
    Py_BEGIN_CRITICAL_SECTION(op);
    item = deque_get_value(dequeobject_CAST(op), i);
    Py_END_CRITICAL_SECTION();
    return item;
}

static int
deque_del_item(dequeobject *deque, Py_ssize_t i)
{
    PyValue item;
    int rv;

    assert (i >= 0 && i < Py_SIZE(deque));
    if (_deque_rotate(deque, -i))
        return -1;
    item = deque_popleft_value(deque);
    rv = _deque_rotate(deque, i);
    assert (!PyValue_IsNull(item));
    PyValue_CLOSE(item);
    return rv;
}

/*[clinic input]
@critical_section
_collections.deque.remove as deque_remove

    deque: dequeobject
    value: object
    /

Remove first occurrence of value.
[clinic start generated code]*/

static PyValue
deque_remove_impl(dequeobject *deque, PyValueBorrow value)
/*[clinic end generated code: output=be20f38fe02242e2 input=60eb3f8aa4de532a]*/
{
    PyValue item;
    PyValueBorrow query = value;
    block *b = deque->leftblock;
    Py_ssize_t i, n = Py_SIZE(deque), index = deque->leftindex;
    size_t start_state = deque->state;
    int cmp, rv;

    for (i = 0 ; i < n; i++) {
        item = PyValue_DUP(b->data[index]);
        cmp = _PyValue_RichCompareBool(item, query, Py_EQ);
        PyValue_CLOSE(item);
        if (cmp < 0) {
            return PyValue_NULL;
        }
        if (start_state != deque->state) {
            PyErr_SetString(PyExc_IndexError,
                            "deque mutated during iteration");
            return PyValue_NULL;
        }
        if (cmp > 0) {
            break;
        }
        index++;
        if (index == BLOCKLEN) {
            b = b->rightlink;
            index = 0;
        }
    }
    if (i == n) {
        PyErr_SetString(PyExc_ValueError, "deque.remove(x): x not in deque");
        return PyValue_NULL;
    }
    rv = deque_del_item(deque, i);
    if (rv == -1) {
        return PyValue_NULL;
    }
    return PyValue_None;
}

/*[clinic input]
@critical_section
_collections.deque.__setitem__ as deque_ass_item

    deque: dequeobject
    i: Py_ssize_t
    v: object
    /
[clinic start generated code]*/

static int
deque_ass_item_impl(dequeobject *deque, Py_ssize_t i, PyObject *v)
/*[clinic end generated code: output=28739a830dc69ab1 input=b767e1a4972fa537]*/
{
    block *b;
    Py_ssize_t n, len=Py_SIZE(deque), halflen=(len+1)>>1, index=i;

    if (!valid_index(i, len)) {
        PyErr_SetString(PyExc_IndexError, "deque index out of range");
        return -1;
    }
    if (v == NULL)
        return deque_del_item(deque, i);

    i += deque->leftindex;
    n = (Py_ssize_t)((size_t) i / BLOCKLEN);
    i = (Py_ssize_t)((size_t) i % BLOCKLEN);
    if (index <= halflen) {
        b = deque->leftblock;
        while (--n >= 0)
            b = b->rightlink;
    } else {
        n = (Py_ssize_t)(
                ((size_t)(deque->leftindex + Py_SIZE(deque) - 1))
                / BLOCKLEN - n);
        b = deque->rightblock;
        while (--n >= 0)
            b = b->leftlink;
    }
    PyValue owned = PyValue_DUP(PyValue_FromObjectBorrow(v));
    _PyValue_CheckHome(owned);
    PyValue old = b->data[i];
    b->data[i] = owned;
    PyValue_CLOSE(old);
    return 0;
}

static void
deque_dealloc(PyObject *self)
{
    dequeobject *deque = dequeobject_CAST(self);
    PyTypeObject *tp = Py_TYPE(deque);
    Py_ssize_t i;

    PyObject_GC_UnTrack(deque);
    FT_CLEAR_WEAKREFS(self, deque->weakreflist);
    if (deque->leftblock != NULL) {
        (void)deque_clear(self);
        assert(deque->leftblock != NULL);
        freeblock(deque, deque->leftblock);
    }
    deque->leftblock = NULL;
    deque->rightblock = NULL;
    for (i=0 ; i < deque->numfreeblocks ; i++) {
        PyMem_Free(deque->freeblocks[i]);
    }
    tp->tp_free(deque);
    Py_DECREF(tp);
}

static int
deque_traverse(PyObject *self, visitproc visit, void *arg)
{
    dequeobject *deque = dequeobject_CAST(self);
    Py_VISIT(Py_TYPE(deque));

    block *b;
    Py_ssize_t index;
    Py_ssize_t indexlo = deque->leftindex;
    Py_ssize_t indexhigh;

    for (b = deque->leftblock; b != deque->rightblock; b = b->rightlink) {
        for (index = indexlo; index < BLOCKLEN ; index++) {
            _Py_VISIT_VALUE(b->data[index]);
        }
        indexlo = 0;
    }
    indexhigh = deque->rightindex;
    for (index = indexlo; index <= indexhigh; index++) {
        _Py_VISIT_VALUE(b->data[index]);
    }
    return 0;
}

/*[clinic input]
_collections.deque.__reduce__ as deque___reduce__

    deque: dequeobject

Return state information for pickling.
[clinic start generated code]*/

static PyValue
deque___reduce___impl(dequeobject *deque)
/*[clinic end generated code: output=d9e1a925be15407e input=991a933a5bc7a526]*/
{
    PyObject *state, *it;

    state = _PyObject_GetState((PyObject *)deque);
    if (state == NULL) {
        return PyValue_NULL;
    }

    it = _PyValue_GetIter(PyValue_FromObjectBorrow((PyObject *)deque));
    if (it == NULL) {
        Py_DECREF(state);
        return PyValue_NULL;
    }

    // It's safe to access deque->maxlen here without holding the per object
    // lock for deque; deque->maxlen is only assigned during construction.
    if (deque->maxlen < 0) {
        return _PyValue_FromObjectResult(Py_BuildValue("O()NN", Py_TYPE(deque), state, it));
    }
    else {
        return _PyValue_FromObjectResult(Py_BuildValue("O(()n)NN", Py_TYPE(deque), deque->maxlen, state, it));
    }
}

PyDoc_STRVAR(reduce_doc, "Return state information for pickling.");

static PyObject *
deque_repr(PyObject *deque)
{
    PyObject *aslist, *result;
    int i;

    i = Py_ReprEnter(deque);
    if (i != 0) {
        if (i < 0)
            return NULL;
        return PyUnicode_FromString("[...]");
    }

    aslist = _PyValue_SequenceList(PyValue_FromObjectBorrow(deque));
    if (aslist == NULL) {
        Py_ReprLeave(deque);
        return NULL;
    }
    Py_ssize_t maxlen = dequeobject_CAST(deque)->maxlen;
    if (maxlen >= 0)
        result = PyUnicode_FromFormat("%s(%R, maxlen=%zd)",
                                      _PyType_Name(Py_TYPE(deque)), aslist,
                                      maxlen);
    else
        result = PyUnicode_FromFormat("%s(%R)",
                                      _PyType_Name(Py_TYPE(deque)), aslist);
    Py_ReprLeave(deque);
    Py_DECREF(aslist);
    return result;
}

static PyValue
deque_richcompare_value(PyValueBorrow v, PyValueBorrow w, int op)
{
    PyObject *it1 = NULL, *it2 = NULL;
    Py_ssize_t vs, ws;
    int cmp = -1;

    if (!PyValue_IsObject(v) || !PyValue_IsObject(w)) {
        return PyValue_NotImplemented;
    }
    PyObject *v_obj = PyValue_AsKnownObjectBorrow(v);
    PyObject *w_obj = PyValue_AsKnownObjectBorrow(w);
    collections_state *state = find_module_state_by_def(Py_TYPE(v_obj));
    if (!PyObject_TypeCheck(v_obj, state->deque_type) ||
        !PyObject_TypeCheck(w_obj, state->deque_type)) {
        return PyValue_NotImplemented;
    }

    /* Shortcuts */
    vs = Py_SIZE(v_obj);
    ws = Py_SIZE(w_obj);
    if (op == Py_EQ) {
        if (v_obj == w_obj)
            return PyValue_True;
        if (vs != ws)
            return PyValue_False;
    }
    if (op == Py_NE) {
        if (v_obj == w_obj)
            return PyValue_False;
        if (vs != ws)
            return PyValue_True;
    }

    /* Search for the first index where items are different */
    it1 = _PyValue_GetIter(v);
    if (it1 == NULL)
        goto done;
    it2 = _PyValue_GetIter(w);
    if (it2 == NULL)
        goto done;
    int x_status;
    int y_status;
    for (;;) {
        _PyStatusValue x = _PyValue_IterNext(it1);
        x_status = x.status;
        if (x.status < 0)
            goto done;
        _PyStatusValue y = _PyValue_IterNext(it2);
        y_status = y.status;
        if (y.status < 0) {
            PyValue_XCLOSE(x.value);
            goto done;
        }
        if (x.status == 0 || y.status == 0) {
            PyValue_XCLOSE(x.value);
            PyValue_XCLOSE(y.value);
            break;
        }
        int b = _PyValue_RichCompareBool(x.value, y.value, Py_EQ);
        if (b == 0) {
            cmp = _PyValue_RichCompareBool(x.value, y.value, op);
            _PyValue_XCloseDraining(x.value);
            _PyValue_XCloseDraining(y.value);
            goto done;
        }
        _PyValue_XCloseDraining(x.value);
        _PyValue_XCloseDraining(y.value);
        if (b < 0)
            goto done;
    }
    /* We reached the end of one deque or both. */
    if (PyErr_Occurred())
        goto done;
    switch (op) {
    case Py_LT: cmp = y_status != 0; break;  /* if w was longer */
    case Py_LE: cmp = x_status == 0; break;  /* if v was not longer */
    case Py_EQ: cmp = x_status == y_status; break;
    case Py_NE: cmp = x_status != y_status; break;
    case Py_GT: cmp = x_status != 0; break;  /* if v was longer */
    case Py_GE: cmp = y_status == 0; break;  /* if w was not longer */
    }

done:
    Py_XDECREF(it1);
    Py_XDECREF(it2);
    if (cmp == 1)
        return PyValue_True;
    if (cmp == 0)
        return PyValue_False;
    return PyValue_NULL;
}

_Py_VALUE_THUNK_RICHCMP(deque_richcompare, deque_richcompare_value)

/*[clinic input]
@critical_section
@text_signature "([iterable[, maxlen]])"
_collections.deque.__init__ as deque_init

    deque: dequeobject
    iterable: object = NULL
    maxlen as maxlenobj: object = NULL

A list-like sequence optimized for data accesses near its endpoints.
[clinic start generated code]*/

static int
deque_init_impl(dequeobject *deque, PyValueBorrow iterable,
                PyValueBorrow maxlenobj)
/*[clinic end generated code: output=fd58e6cddf35d080 input=2b9e37af1fd73143]*/
{
    Py_ssize_t maxlen = -1;
    if (!PyValue_IsNull(maxlenobj) && !PyValue_IsNone(maxlenobj)) {
        PyObject *maxlen_obj = _PyValue_AsObjectAt(maxlenobj, BOX_SITE_PARSER);
        if (maxlen_obj == NULL)
            return -1;
        maxlen = _PyValue_IntAsSsize_t(PyValue_FromObjectBorrow(maxlen_obj));
        Py_DECREF(maxlen_obj);
        if (maxlen == -1 && PyErr_Occurred())
            return -1;
        if (maxlen < 0) {
            PyErr_SetString(PyExc_ValueError, "maxlen must be non-negative");
            return -1;
        }
    }
    deque->maxlen = maxlen;
    if (Py_SIZE(deque) > 0)
        (void)deque_clear((PyObject *)deque);
    if (!PyValue_IsNull(iterable)) {
        PyValue rv = deque_extend_impl(deque, iterable);
        if (PyValue_IsNull(rv))
            return -1;
        PyValue_CLOSE(rv);
    }
    return 0;
}

/*[clinic input]
@critical_section
_collections.deque.__sizeof__ as deque___sizeof__

    deque: dequeobject

Return the size of the deque in memory, in bytes.
[clinic start generated code]*/

static PyValue
deque___sizeof___impl(dequeobject *deque)
/*[clinic end generated code: output=892c612cff606cd8 input=762312f2d4813535]*/
{
    size_t res = _PyObject_SIZE(Py_TYPE(deque));
    size_t blocks;
    blocks = (size_t)(deque->leftindex + Py_SIZE(deque) + BLOCKLEN - 1) / BLOCKLEN;
    assert(((size_t)deque->leftindex + (size_t)Py_SIZE(deque) - 1) ==
           ((blocks - 1) * BLOCKLEN + (size_t)deque->rightindex));
    res += blocks * sizeof(block);
    return _PyValue_FromObjectResult(PyLong_FromSize_t(res));
}

static PyObject *
deque_get_maxlen(PyObject *self, void *Py_UNUSED(closure))
{
    dequeobject *deque = dequeobject_CAST(self);
    if (deque->maxlen < 0)
        Py_RETURN_NONE;
    return PyLong_FromSsize_t(deque->maxlen);
}

static PyObject *deque_reviter(dequeobject *deque);

/*[clinic input]
_collections.deque.__reversed__ as deque___reversed__

    deque: dequeobject

Return a reverse iterator over the deque.
[clinic start generated code]*/

static PyValue
deque___reversed___impl(dequeobject *deque)
/*[clinic end generated code: output=f0c5e7dc3db37c3e input=3d494c25a6fe5c7e]*/
{
    return _PyValue_FromObjectResult(deque_reviter(deque));
}

/* deque object ********************************************************/

static PyGetSetDef deque_getset[] = {
    {"maxlen", deque_get_maxlen, NULL,
     "maximum size of a deque or None if unbounded"},
    {0}
};

static PyObject *deque_iter(PyObject *deque);

static PyMethodDef deque_methods[] = {
    DEQUE_APPEND_METHODDEF
    DEQUE_APPENDLEFT_METHODDEF
    DEQUE_CLEARMETHOD_METHODDEF
    DEQUE___COPY___METHODDEF
    DEQUE_COPY_METHODDEF
    DEQUE_COUNT_METHODDEF
    DEQUE_EXTEND_METHODDEF
    DEQUE_EXTENDLEFT_METHODDEF
    DEQUE_INDEX_METHODDEF
    DEQUE_INSERT_METHODDEF
    DEQUE_POP_METHODDEF
    DEQUE_POPLEFT_METHODDEF
    DEQUE___REDUCE___METHODDEF
    DEQUE_REMOVE_METHODDEF
    DEQUE___REVERSED___METHODDEF
    DEQUE_REVERSE_METHODDEF
    DEQUE_ROTATE_METHODDEF
    DEQUE___SIZEOF___METHODDEF
    {"__class_getitem__",       Py_GenericAlias,
    METH_O|METH_CLASS,          PyDoc_STR("deques are generic over the type of their contents")},
    {NULL,              NULL}   /* sentinel */
};

static PyMemberDef deque_members[] = {
    {"__weaklistoffset__", Py_T_PYSSIZET, offsetof(dequeobject, weakreflist), Py_READONLY},
    {NULL},
};

static PyType_Slot deque_slots[] = {
    {Py_tp_dealloc, deque_dealloc},
    {Py_tp_repr, deque_repr},
    {Py_tp_hash, PyObject_HashNotImplemented},
    {Py_tp_getattro, PyObject_GenericGetAttr},
    {Py_tp_doc, (void *)deque_init__doc__},
    {Py_tp_traverse, deque_traverse},
    {Py_tp_clear, deque_clear},
    {Py_tp_richcompare, deque_richcompare},
    {_Py_value_richcompare, deque_richcompare_value},
    {Py_tp_iter, deque_iter},
    {Py_tp_getset, deque_getset},
    {Py_tp_init, deque_init},
    {Py_tp_alloc, PyType_GenericAlloc},
    {Py_tp_new, deque_new},
    {Py_tp_free, PyObject_GC_Del},
    {Py_tp_methods, deque_methods},
    {Py_tp_members, deque_members},

    // Sequence protocol
    {Py_sq_length, deque_len},
    {Py_sq_concat, deque_concat},
    {Py_sq_repeat, deque_repeat},
    {Py_sq_item, deque_item},
    {_Py_value_item, deque_item_value},
    {Py_sq_ass_item, deque_ass_item},
    {Py_sq_contains, deque_contains},
    {Py_sq_inplace_concat, deque_inplace_concat},
    {Py_sq_inplace_repeat, deque_inplace_repeat},
    {0, NULL},
};

static PyType_Spec deque_spec = {
    .name = "collections.deque",
    .basicsize = sizeof(dequeobject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_SEQUENCE |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = deque_slots,
};

/*********************** Deque Iterator **************************/

typedef struct {
    PyObject_HEAD
    block *b;
    Py_ssize_t index;
    dequeobject *deque;
    size_t state;          /* state when the iterator is created */
    Py_ssize_t counter;    /* number of items remaining for iteration */
} dequeiterobject;

#define dequeiterobject_CAST(op)    ((dequeiterobject *)(op))

static PyObject *
deque_iter(PyObject *self)
{
    dequeiterobject *it;
    dequeobject *deque = dequeobject_CAST(self);

    collections_state *state = find_module_state_by_def(Py_TYPE(deque));
    it = PyObject_GC_New(dequeiterobject, state->dequeiter_type);
    if (it == NULL)
        return NULL;
    Py_BEGIN_CRITICAL_SECTION(deque);
    it->b = deque->leftblock;
    it->index = deque->leftindex;
    it->deque = (dequeobject*)Py_NewRef(deque);
    it->state = deque->state;
    it->counter = Py_SIZE(deque);
    Py_END_CRITICAL_SECTION();
    PyObject_GC_Track(it);
    return (PyObject *)it;
}

static int
dequeiter_traverse(PyObject *op, visitproc visit, void *arg)
{
    dequeiterobject *dio = dequeiterobject_CAST(op);
    Py_VISIT(Py_TYPE(dio));
    Py_VISIT(dio->deque);
    return 0;
}

static int
dequeiter_clear(PyObject *op)
{
    dequeiterobject *dio = dequeiterobject_CAST(op);
    Py_CLEAR(dio->deque);
    return 0;
}

static void
dequeiter_dealloc(PyObject *dio)
{
    /* bpo-31095: UnTrack is needed before calling any callbacks */
    PyTypeObject *tp = Py_TYPE(dio);
    PyObject_GC_UnTrack(dio);
    (void)dequeiter_clear(dio);
    PyObject_GC_Del(dio);
    Py_DECREF(tp);
}

static _PyStatusValue
dequeiter_next_lock_held(dequeiterobject *it, dequeobject *deque)
{
    if (deque->state != it->state) {
        it->counter = 0;
        PyErr_SetString(PyExc_RuntimeError,
                        "deque mutated during iteration");
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }
    Py_ssize_t counter = it->counter;
    if (counter == 0) {
        return (_PyStatusValue){PYGEN_RETURN, PyValue_NULL};
    }
    Py_ssize_t idx = it->index;
    block *b = it->b;
    assert (!(b == deque->rightblock && idx > deque->rightindex));

    PyValue item = b->data[idx];
    idx++;
    counter--;
    it->counter = counter;
    if (Py_UNLIKELY(idx == BLOCKLEN) && counter > 0) {
        CHECK_NOT_END(b->rightlink);
        it->b = b->rightlink;
        idx = 0;
    }
    it->index = idx;
    return (_PyStatusValue){PYGEN_NEXT, PyValue_DUP(item)};
}

static _PyStatusValue
dequeiter_next_value(PyObject *op)
{
    _PyStatusValue result;
    dequeiterobject *it = dequeiterobject_CAST(op);
    // It's safe to access it->deque without holding the per-object lock for it
    // here; it->deque is only assigned during construction of it.
    dequeobject *deque = it->deque;
    Py_BEGIN_CRITICAL_SECTION2(it, deque);
    result = dequeiter_next_lock_held(it, deque);
    Py_END_CRITICAL_SECTION2();
    return result;
}

/* A failed box consumes the element. */
_Py_VALUE_THUNK_ITERNEXT(dequeiter_next, dequeiter_next_value)

static PyObject *
dequeiter_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    Py_ssize_t i, index=0;
    PyObject *deque;
    dequeiterobject *it;
    collections_state *state = get_module_state_by_cls(type);
    if (!PyArg_ParseTuple(args, "O!|n", state->deque_type, &deque, &index))
        return NULL;
    assert(type == state->dequeiter_type);

    it = (dequeiterobject*)deque_iter(deque);
    if (!it)
        return NULL;
    /* consume items from the queue */
    for(i=0; i<index; i++) {
        _PyStatusValue r = dequeiter_next_value((PyObject *)it);
        if (r.status == PYGEN_NEXT) {
            PyValue_CLOSE(r.value);
        } else {
            /*
             * It's safe to read directly from it without acquiring the
             * per-object lock; the iterator isn't visible to any other threads
             * yet.
             */
            if (it->counter) {
                Py_DECREF(it);
                return NULL;
            } else
                break;
        }
    }
    return (PyObject*)it;
}

static PyObject *
dequeiter_len(PyObject *op, PyObject *Py_UNUSED(dummy))
{
    dequeiterobject *it = dequeiterobject_CAST(op);
    Py_ssize_t len = FT_ATOMIC_LOAD_SSIZE(it->counter);
    return PyLong_FromSsize_t(len);
}

PyDoc_STRVAR(length_hint_doc, "Private method returning an estimate of len(list(it)).");

static PyObject *
dequeiter_reduce(PyObject *op, PyObject *Py_UNUSED(dummy))
{
    dequeiterobject *it = dequeiterobject_CAST(op);
    PyTypeObject *ty = Py_TYPE(it);
    // It's safe to access it->deque without holding the per-object lock for it
    // here; it->deque is only assigned during construction of it.
    dequeobject *deque = it->deque;
    Py_ssize_t size, counter;
    Py_BEGIN_CRITICAL_SECTION2(it, deque);
    size = Py_SIZE(deque);
    counter = it->counter;
    Py_END_CRITICAL_SECTION2();
    return Py_BuildValue("O(On)", ty, deque, size - counter);
}

static PyMethodDef dequeiter_methods[] = {
    {"__length_hint__", dequeiter_len, METH_NOARGS, length_hint_doc},
    {"__reduce__", dequeiter_reduce, METH_NOARGS, reduce_doc},
    {NULL,              NULL}           /* sentinel */
};

static PyType_Slot dequeiter_slots[] = {
    {Py_tp_dealloc, dequeiter_dealloc},
    {Py_tp_getattro, PyObject_GenericGetAttr},
    {Py_tp_traverse, dequeiter_traverse},
    {Py_tp_clear, dequeiter_clear},
    {Py_tp_iter, PyObject_SelfIter},
    {Py_tp_iternext, dequeiter_next},
    {_Py_value_iternext, dequeiter_next_value},
    {Py_tp_methods, dequeiter_methods},
    {Py_tp_new, dequeiter_new},
    {0, NULL},
};

static PyType_Spec dequeiter_spec = {
    .name = "collections._deque_iterator",
    .basicsize = sizeof(dequeiterobject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = dequeiter_slots,
};

/*********************** Deque Reverse Iterator **************************/

static PyObject *
deque_reviter(dequeobject *deque)
{
    dequeiterobject *it;
    collections_state *state = find_module_state_by_def(Py_TYPE(deque));

    it = PyObject_GC_New(dequeiterobject, state->dequereviter_type);
    if (it == NULL)
        return NULL;
    Py_BEGIN_CRITICAL_SECTION(deque);
    it->b = deque->rightblock;
    it->index = deque->rightindex;
    it->deque = (dequeobject*)Py_NewRef(deque);
    it->state = deque->state;
    it->counter = Py_SIZE(deque);
    Py_END_CRITICAL_SECTION();
    PyObject_GC_Track(it);
    return (PyObject *)it;
}

static _PyStatusValue
dequereviter_next_lock_held(dequeiterobject *it, dequeobject *deque)
{
    PyValue item;
    if (it->counter == 0)
        return (_PyStatusValue){PYGEN_RETURN, PyValue_NULL};

    if (it->deque->state != it->state) {
        it->counter = 0;
        PyErr_SetString(PyExc_RuntimeError,
                        "deque mutated during iteration");
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }
    assert (!(it->b == it->deque->leftblock &&
              it->index < it->deque->leftindex));

    item = it->b->data[it->index];
    it->index--;
    it->counter--;
    if (it->index < 0 && it->counter > 0) {
        CHECK_NOT_END(it->b->leftlink);
        it->b = it->b->leftlink;
        it->index = BLOCKLEN - 1;
    }
    return (_PyStatusValue){PYGEN_NEXT, PyValue_DUP(item)};
}

static _PyStatusValue
dequereviter_next_value(PyObject *self)
{
    _PyStatusValue result;
    dequeiterobject *it = dequeiterobject_CAST(self);
    // It's safe to access it->deque without holding the per-object lock for it
    // here; it->deque is only assigned during construction of it.
    dequeobject *deque = it->deque;
    Py_BEGIN_CRITICAL_SECTION2(it, deque);
    result = dequereviter_next_lock_held(it, deque);
    Py_END_CRITICAL_SECTION2();
    return result;
}

/* A failed box consumes the element. */
_Py_VALUE_THUNK_ITERNEXT(dequereviter_next, dequereviter_next_value)

static PyObject *
dequereviter_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    Py_ssize_t i, index=0;
    PyObject *deque;
    dequeiterobject *it;
    collections_state *state = get_module_state_by_cls(type);
    if (!PyArg_ParseTuple(args, "O!|n", state->deque_type, &deque, &index))
        return NULL;
    assert(type == state->dequereviter_type);

    it = (dequeiterobject *)deque_reviter((dequeobject *)deque);
    if (!it)
        return NULL;
    /* consume items from the queue */
    for(i=0; i<index; i++) {
        _PyStatusValue r = dequereviter_next_value((PyObject *)it);
        if (r.status == PYGEN_NEXT) {
            PyValue_CLOSE(r.value);
        } else {
            /*
             * It's safe to read directly from it without acquiring the
             * per-object lock; the iterator isn't visible to any other threads
             * yet.
             */
            if (it->counter) {
                Py_DECREF(it);
                return NULL;
            } else
                break;
        }
    }
    return (PyObject*)it;
}

static PyType_Slot dequereviter_slots[] = {
    {Py_tp_dealloc, dequeiter_dealloc},
    {Py_tp_getattro, PyObject_GenericGetAttr},
    {Py_tp_traverse, dequeiter_traverse},
    {Py_tp_clear, dequeiter_clear},
    {Py_tp_iter, PyObject_SelfIter},
    {Py_tp_iternext, dequereviter_next},
    {_Py_value_iternext, dequereviter_next_value},
    {Py_tp_methods, dequeiter_methods},
    {Py_tp_new, dequereviter_new},
    {0, NULL},
};

static PyType_Spec dequereviter_spec = {
    .name = "collections._deque_reverse_iterator",
    .basicsize = sizeof(dequeiterobject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = dequereviter_slots,
};

/* defaultdict type *********************************************************/

typedef struct {
    PyDictObject dict;
    PyObject *default_factory;
} defdictobject;

#define defdictobject_CAST(op)  ((defdictobject *)(op))

static PyType_Spec defdict_spec;

PyDoc_STRVAR(defdict_missing_doc,
"__missing__(key) # Called by __getitem__ for missing key; pseudo-code:\n\
  if self.default_factory is None: raise KeyError((key,))\n\
  self[key] = value = self.default_factory()\n\
  return value\n\
");

static PyObject *
defdict_missing(PyObject *op, PyObject *key)
{
    defdictobject *dd = defdictobject_CAST(op);
    PyObject *factory = dd->default_factory;
    PyObject *value;
    if (factory == NULL || factory == Py_None) {
        /* XXX Call dict.__missing__(key) */
        PyObject *tup;
        tup = _PyTuple_PackValues(1, (PyValueBorrow[]){PyValue_FromObjectBorrow(key)});
        if (!tup) return NULL;
        PyErr_SetObject(PyExc_KeyError, tup);
        Py_DECREF(tup);
        return NULL;
    }
    value = _PyObject_CallNoArgs(factory);
    if (value == NULL)
        return value;
    PyValueBorrow value_v = PyValue_FromObjectBorrow(value);
    PyValue result = PyValue_NULL;
    (void)_PyDict_SetDefaultValue(op, PyValue_FromObjectBorrow(key),
                                  value_v, &result);
    // 'result' is NULL, or an owner of 'value' or 'op[key]'
    if (PyValue_IsNull(result)) {
        Py_DECREF(value);
        return NULL;
    }
    if (PyValue_Is(result, value_v)) {
        PyValue_CLOSE(result);
        return value;
    }
    Py_DECREF(value);
    return _PyValue_AsObjectStealAt(result, BOX_SITE_DICT);
}

static inline PyObject*
new_defdict(PyObject *op, PyObject *arg)
{
    defdictobject *dd = defdictobject_CAST(op);
    return PyObject_CallFunctionObjArgs((PyObject*)Py_TYPE(dd),
        dd->default_factory ? dd->default_factory : Py_None, arg, NULL);
}

PyDoc_STRVAR(defdict_copy_doc, "D.copy() -> a shallow copy of D.");

static PyObject *
defdict_copy(PyObject *op, PyObject *Py_UNUSED(dummy))
{
    /* This calls the object's class.  That only works for subclasses
       whose class constructor has the same signature.  Subclasses that
       define a different constructor signature must override copy().
    */
    return new_defdict(op, op);
}

static PyObject *
defdict_reduce(PyObject *op, PyObject *Py_UNUSED(dummy))
{
    /* __reduce__ must return a 5-tuple as follows:

       - factory function
       - tuple of args for the factory function
       - additional state (here None)
       - sequence iterator (here None)
       - dictionary iterator (yielding successive (key, value) pairs

       This API is used by pickle.py and copy.py.

       For this to be useful with pickle.py, the default_factory
       must be picklable; e.g., None, a built-in, or a global
       function in a module or package.

       Both shallow and deep copying are supported, but for deep
       copying, the default_factory must be deep-copyable; e.g. None,
       or a built-in (functions are not copyable at this time).

       This only works for subclasses as long as their constructor
       signature is compatible; the first argument must be the
       optional default_factory, defaulting to None.
    */
    PyObject *args;
    PyObject *items;
    PyObject *iter;
    PyObject *result;
    defdictobject *dd = defdictobject_CAST(op);

    if (dd->default_factory == NULL || dd->default_factory == Py_None)
        args = PyTuple_New(0);
    else
        args = _PyTuple_PackValues(1, (PyValueBorrow[]){PyValue_FromObjectBorrow(dd->default_factory)});
    if (args == NULL)
        return NULL;
    items = PyObject_CallMethodNoArgs(op, &_Py_ID(items));
    if (items == NULL) {
        Py_DECREF(args);
        return NULL;
    }
    iter = _PyValue_GetIter(PyValue_FromObjectBorrow(items));
    if (iter == NULL) {
        Py_DECREF(items);
        Py_DECREF(args);
        return NULL;
    }
    result = _PyTuple_PackValues(5, (PyValueBorrow[]){_PyValue_FromObjectKnown(_PyObject_CAST(Py_TYPE(dd))), PyValue_FromObjectBorrow(args), _PyValue_FromObjectKnown(Py_None), _PyValue_FromObjectKnown(Py_None), PyValue_FromObjectBorrow(iter)});
    Py_DECREF(iter);
    Py_DECREF(items);
    Py_DECREF(args);
    return result;
}


PyDoc_STRVAR(defdict_class_getitem_doc,
"defaultdicts are generic over two types, signifying (respectively) the types \
of the dictionary's keys and values");


static PyMethodDef defdict_methods[] = {
    {"__missing__", defdict_missing, METH_O,
     defdict_missing_doc},
    {"copy", defdict_copy, METH_NOARGS,
     defdict_copy_doc},
    {"__copy__", defdict_copy, METH_NOARGS,
     defdict_copy_doc},
    {"__reduce__", defdict_reduce, METH_NOARGS,
     reduce_doc},
    {"__class_getitem__", Py_GenericAlias, METH_O|METH_CLASS,
     defdict_class_getitem_doc},
    {NULL}
};

static PyMemberDef defdict_members[] = {
    {"default_factory", _Py_T_OBJECT,
     offsetof(defdictobject, default_factory), 0,
     PyDoc_STR("Factory for default value called by __missing__().")},
    {NULL}
};

static void
defdict_dealloc(PyObject *op)
{
    defdictobject *dd = defdictobject_CAST(op);
    /* bpo-31095: UnTrack is needed before calling any callbacks */
    PyTypeObject *tp = Py_TYPE(dd);
    PyObject_GC_UnTrack(dd);
    Py_CLEAR(dd->default_factory);
    PyDict_Type.tp_dealloc(op);
    Py_DECREF(tp);
}

static PyObject *
defdict_repr(PyObject *op)
{
    defdictobject *dd = defdictobject_CAST(op);
    PyObject *baserepr;
    PyObject *defrepr;
    PyObject *result;
    baserepr = _PyValue_CallRepr(&PyDict_Type, PyDict_Type.tp_repr,
                                _Py_VALUE_SLOT_INDEX_repr,
                                PyValue_FromObjectBorrow(op));
    if (baserepr == NULL)
        return NULL;
    if (dd->default_factory == NULL)
        defrepr = PyUnicode_FromString("None");
    else
    {
        int status = Py_ReprEnter(dd->default_factory);
        if (status != 0) {
            if (status < 0) {
                Py_DECREF(baserepr);
                return NULL;
            }
            defrepr = PyUnicode_FromString("...");
        }
        else {
            defrepr = _PyValue_Repr(PyValue_FromObjectBorrow(dd->default_factory));
            Py_ReprLeave(dd->default_factory);
        }
    }
    if (defrepr == NULL) {
        Py_DECREF(baserepr);
        return NULL;
    }
    result = PyUnicode_FromFormat("%s(%U, %U)",
                                  _PyType_Name(Py_TYPE(dd)),
                                  defrepr, baserepr);
    Py_DECREF(defrepr);
    Py_DECREF(baserepr);
    return result;
}

static PyObject*
defdict_or(PyObject* left, PyObject* right)
{
    PyObject *self, *other;

    int ret = PyType_GetBaseByToken(Py_TYPE(left), &defdict_spec, NULL);
    if (ret < 0) {
        return NULL;
    }
    if (ret) {
        self = left;
        other = right;
    }
    else {
        assert(PyType_GetBaseByToken(Py_TYPE(right), &defdict_spec, NULL) == 1);
        self = right;
        other = left;
    }
    if (!PyAnyDict_Check(other)) {
        Py_RETURN_NOTIMPLEMENTED;
    }
    // Like copy(), this calls the object's class.
    // Override __or__/__ror__ for subclasses with different constructors.
    PyObject *new = new_defdict(self, left);
    if (!new) {
        return NULL;
    }
    if (PyDict_Update(new, right)) {
        Py_DECREF(new);
        return NULL;
    }
    return new;
}

static int
defdict_traverse(PyObject *op, visitproc visit, void *arg)
{
    defdictobject *self = defdictobject_CAST(op);
    Py_VISIT(Py_TYPE(self));
    Py_VISIT(self->default_factory);
    return PyDict_Type.tp_traverse(op, visit, arg);
}

static int
defdict_tp_clear(PyObject *op)
{
    defdictobject *dd = defdictobject_CAST(op);
    Py_CLEAR(dd->default_factory);
    return PyDict_Type.tp_clear(op);
}

static int
defdict_init(PyObject *self, PyObject *args, PyObject *kwds)
{
    defdictobject *dd = defdictobject_CAST(self);
    PyObject *olddefault = dd->default_factory;
    PyObject *newdefault = NULL;
    PyObject *newargs;
    int result;
    if (args == NULL || !PyTuple_Check(args))
        newargs = PyTuple_New(0);
    else {
        Py_ssize_t n = PyTuple_GET_SIZE(args);
        if (n > 0) {
            PyValue first = PyTuple_GetValue(args, 0);
            if (PyValue_IsNull(first)) {
                return -1;
            }
            newdefault = _PyValue_AsObjectAt(first, BOX_SITE_FIELD);
            PyValue_CLOSE(first);
            if (newdefault == NULL) {
                return -1;
            }
            if (!PyCallable_Check(newdefault) && newdefault != Py_None) {
                PyErr_SetString(PyExc_TypeError,
                    "first argument must be callable or None");
                Py_DECREF(newdefault);
                return -1;
            }
        }
        newargs = PyTuple_GetSlice(args, 1, n);
    }
    if (newargs == NULL) {
        Py_XDECREF(newdefault);
        return -1;
    }
    dd->default_factory = newdefault;
    result = PyDict_Type.tp_init(self, newargs, kwds);
    Py_DECREF(newargs);
    Py_XDECREF(olddefault);
    return result;
}

PyDoc_STRVAR(defdict_doc,
"defaultdict(default_factory=None, /, [...]) --> dict with default factory\n\
\n\
The default factory is called without arguments to produce\n\
a new value when a key is not present, in __getitem__ only.\n\
A defaultdict compares equal to a dict with the same items.\n\
All remaining arguments are treated the same as if they were\n\
passed to the dict constructor, including keyword arguments.\n\
");

/* See comment in xxsubtype.c */
#define DEFERRED_ADDRESS(ADDR) 0

static PyType_Slot defdict_slots[] = {
    {Py_tp_token, Py_TP_USE_SPEC},
    {Py_tp_dealloc, defdict_dealloc},
    {Py_tp_repr, defdict_repr},
    {Py_nb_or, defdict_or},
    {Py_tp_getattro, PyObject_GenericGetAttr},
    {Py_tp_doc, (void *)defdict_doc},
    {Py_tp_traverse, defdict_traverse},
    {Py_tp_clear, defdict_tp_clear},
    {Py_tp_methods, defdict_methods},
    {Py_tp_members, defdict_members},
    {Py_tp_init, defdict_init},
    {Py_tp_alloc, PyType_GenericAlloc},
    {Py_tp_free, PyObject_GC_Del},
    {0, NULL},
};

static PyType_Spec defdict_spec = {
    .name = "collections.defaultdict",
    .basicsize = sizeof(defdictobject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_GC |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = defdict_slots,
};

/* helper function for Counter  *********************************************/

/*[clinic input]
_collections._count_elements

    mapping: object
    iterable: object
    /

Count elements in the iterable, updating the mapping
[clinic start generated code]*/

static inline int
count_elements_update_dict(PyDictObject *mp, PyValueBorrow key, Py_hash_t hash)
{
    if (mp->ma_values == NULL &&
        (mp->_ma_watcher_tag & DICT_WATCHER_MASK) == 0)
    {
        if (DK_IS_UNICODE(mp->ma_keys) &&
            PyValue_IsObject(key) &&
            PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(key)))
        {
            PyValueBorrow oldv;
            Py_ssize_t ix = _Py_dict_lookup(mp, key, hash, &oldv);
            assert(ix != DKIX_ERROR);
            if (ix >= 0) {
                if (PyValue_IsInlineInt(oldv)) {
                    int64_t next_c = PyValue_InlineInt64(oldv) + 1;
                    if (_PyValue_IntFitsInline(next_c)) {
                        DK_UNICODE_ENTRIES(mp->ma_keys)[ix].me_value =
                            PyValue_FromInlineInt(next_c);
                        return 0;
                    }
                }
            }
            else {
                return _PyDict_SetValue_KnownHash(
                    mp, key, PyValue_FromInlineInt(1), hash);
            }
        }
        else if (!DK_IS_UNICODE(mp->ma_keys) && PyValue_IsInlineInt(key)) {
            PyDictKeysObject *dk_before = mp->ma_keys;
            PyValueBorrow oldv;
            Py_ssize_t ix = _Py_dict_lookup(mp, key, hash, &oldv);
            if (ix == DKIX_ERROR) {
                return -1;
            }
            if (ix >= 0) {
                if (mp->ma_keys == dk_before &&
                    mp->ma_values == NULL &&
                    (mp->_ma_watcher_tag & DICT_WATCHER_MASK) == 0 &&
                    ix < dk_before->dk_nentries &&
                    _PyValue_IsSameWord(DK_ENTRIES(dk_before)[ix].me_value, oldv) &&
                    PyValue_IsInlineInt(oldv))
                {
                    int64_t next_c = PyValue_InlineInt64(oldv) + 1;
                    if (_PyValue_IntFitsInline(next_c)) {
                        DK_ENTRIES(dk_before)[ix].me_value =
                            PyValue_FromInlineInt(next_c);
                        return 0;
                    }
                }
            }
            else {
                return _PyDict_SetValue_KnownHash(
                    mp, key, PyValue_FromInlineInt(1), hash);
            }
        }
    }

    PyValue oldv;
    int found = _PyDict_GetValue_KnownHash(mp, key, hash, &oldv);
    if (found < 0) {
        return -1;
    }
    if (found == 0) {
        return _PyDict_SetValue_KnownHash(
            mp, key, PyValue_FromInlineInt(1), hash);
    }
    PyValue newv;
    if (PyValue_IsInlineInt(oldv)) {
        int64_t next_c = PyValue_InlineInt64(oldv) + 1;
        if (_PyValue_IntFitsInline(next_c)) {
            newv = PyValue_FromInlineInt(next_c);
        }
        else {
            newv = _PyValue_Add(oldv, PyValue_FromInlineInt(1));
        }
    }
    else {
        newv = _PyValue_Add(oldv, PyValue_FromInlineInt(1));
    }
    PyValue_CLOSE(oldv);
    if (PyValue_IsNull(newv)) {
        return -1;
    }
    int set_res = _PyDict_SetValue_KnownHash(mp, key, newv, hash);
    PyValue_CLOSE(newv);
    return set_res;
}

/* Only take the fast path when get() and __setitem__() have not been
 * overridden on mapping. */
static bool
mapping_has_fast_dict_ops(PyValueBorrow mapping)
{
    if (!PyValue_IsObject(mapping) ||
        !PyDict_Check(PyValue_AsKnownObjectBorrow(mapping)))
    {
        return false;
    }
    _PyStatusValue mapping_get = _PyType_LookupValue(
        PyValue_TYPE(mapping), &_Py_ID(get));
    _PyStatusValue dict_get = _PyType_LookupValue(
        &PyDict_Type, &_Py_ID(get));
    _PyStatusValue mapping_setitem = _PyType_LookupValue(
        PyValue_TYPE(mapping), &_Py_ID(__setitem__));
    _PyStatusValue dict_setitem = _PyType_LookupValue(
        &PyDict_Type, &_Py_ID(__setitem__));
    bool fast = mapping_get.status == 1 && dict_get.status == 1 &&
        mapping_setitem.status == 1 && dict_setitem.status == 1 &&
        PyValue_Is(mapping_get.value, dict_get.value) &&
        PyValue_Is(mapping_setitem.value, dict_setitem.value);
    PyValue_XCLOSE(mapping_get.value);
    PyValue_XCLOSE(dict_get.value);
    PyValue_XCLOSE(mapping_setitem.value);
    PyValue_XCLOSE(dict_setitem.value);
    return fast;
}

static PyValue
_collections__count_elements_impl(PyObject *module, PyValueBorrow mapping,
                                  PyValueBorrow iterable)
/*[clinic end generated code: output=c439da44c6cd8bea input=e79fad04534a0b45]*/
{
    if (PyValue_IsObject(iterable)) {
        PyObject *seq = PyValue_AsKnownObjectBorrow(iterable);
        bool is_list = PyList_CheckExact(seq);
        if ((is_list || PyTuple_CheckExact(seq)) &&
            mapping_has_fast_dict_ops(mapping))
        {
            PyDictObject *mp = (PyDictObject *)PyValue_AsKnownObjectBorrow(mapping);
            for (Py_ssize_t i = 0;
                 i < (is_list ? PyList_GET_SIZE(seq) : PyTuple_GET_SIZE(seq));
                 i++)
            {
                PyValueBorrow raw = is_list
                    ? PyList_GET_VALUE(seq, i)
                    : PyTuple_GET_VALUE(seq, i);
                if (DK_IS_UNICODE(mp->ma_keys) &&
                    mp->ma_values == NULL &&
                    (mp->_ma_watcher_tag & DICT_WATCHER_MASK) == 0 &&
                    PyValue_IsObject(raw) &&
                    PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(raw)))
                {
                    PyObject *kobj = PyValue_AsKnownObjectBorrow(raw);
                    Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(kobj);
                    if (hash == -1) {
                        hash = _PyValue_Hash(raw);
                        if (hash == -1) {
                            return PyValue_NULL;
                        }
                    }
                    PyValueBorrow oldv;
                    Py_ssize_t ix = _Py_dict_lookup(mp, raw, hash, &oldv);
                    assert(ix != DKIX_ERROR);
                    if (ix >= 0 && PyValue_IsInlineInt(oldv)) {
                        int64_t next_c = PyValue_InlineInt64(oldv) + 1;
                        if (_PyValue_IntFitsInline(next_c)) {
                            DK_UNICODE_ENTRIES(mp->ma_keys)[ix].me_value =
                                PyValue_FromInlineInt(next_c);
                            continue;
                        }
                    }
                }
                PyValue key = PyValue_DUP(raw);
                Py_hash_t hash = -1;
                if (PyValue_IsObject(key)) {
                    PyObject *key_obj = PyValue_AsKnownObjectBorrow(key);
                    if (PyUnicode_CheckExact(key_obj)) {
                        hash = PyUnstable_Unicode_GET_CACHED_HASH(key_obj);
                    }
                }
                if (hash == -1) {
                    hash = _PyValue_Hash(key);
                }
                if (hash == -1) {
                    PyValue_CLOSE(key);
                    return PyValue_NULL;
                }
                int rc = count_elements_update_dict(mp, PyValue_Borrow(key), hash);
                _PyValue_XCloseDraining(key);
                if (rc < 0) {
                    return PyValue_NULL;
                }
            }
            return PyValue_None;
        }
    }

    PyObject *it = _PyValue_GetIter(iterable);
    if (it == NULL)
        return PyValue_NULL;

    bool fast = mapping_has_fast_dict_ops(mapping);

    PyValue bound_get = PyValue_NULL;
    PyValue err_key = PyValue_NULL;
    PyValue err_newval = PyValue_NULL;
    if (fast) {
        PyDictObject *mp = (PyDictObject *)PyValue_AsKnownObjectBorrow(mapping);
        while (1) {
            _PyStatusValue next = _PyValue_IterNext(it);
            PyValue key = next.value;
            if (next.status != PYGEN_NEXT) {
                _PyValue_XCloseDraining(key);
                if (next.status < 0)
                    goto error;
                break;
            }

            Py_hash_t hash = -1;
            if (PyValue_IsObject(key)) {
                PyObject *key_obj = PyValue_AsKnownObjectBorrow(key);
                if (PyUnicode_CheckExact(key_obj)) {
                    hash = PyUnstable_Unicode_GET_CACHED_HASH(key_obj);
                }
            }
            if (hash == -1) {
                hash = _PyValue_Hash(key);
            }
            if (hash == -1) {
                err_key = key;
                goto error;
            }

            if (count_elements_update_dict(mp, PyValue_Borrow(key), hash) < 0) {
                err_key = key;
                goto error;
            }
            _PyValue_XCloseDraining(key);
        }
    }
    else {
        bound_get = _PyValue_GetAttr(mapping, &_Py_ID(get));
        if (PyValue_IsNull(bound_get))
            goto error;
        PyValue zero = PyValue_DUP(PyValue_FromObjectBorrow(_PyLong_GetZero()));
        PyValue one = PyValue_DUP(PyValue_FromObjectBorrow(_PyLong_GetOne()));
        while (1) {
            _PyStatusValue next = _PyValue_IterNext(it);
            PyValue key = next.value;
            if (next.status != PYGEN_NEXT) {
                _PyValue_XCloseDraining(key);
                if (next.status < 0) {
                    PyValue_CLOSE(zero);
                    PyValue_CLOSE(one);
                    goto error;
                }
                break;
            }
            PyValue args[2] = { key, zero };
            PyValue oldval = _PyValue_Vectorcall(bound_get, args, 2, NULL);
            if (PyValue_IsNull(oldval)) {
                err_key = key;
                PyValue_CLOSE(zero);
                PyValue_CLOSE(one);
                goto error;
            }
            /* Inline zero boxes to the cached zero object at the old API
               boundary, so preserve the default-argument identity test. */
            bool is_default = PyValue_Is(oldval, zero);
            PyValue newval = is_default
                ? PyValue_DUP(one) : _PyValue_Add(oldval, one);
            _PyValue_XCloseDraining(oldval);
            if (PyValue_IsNull(newval)) {
                err_key = key;
                PyValue_CLOSE(zero);
                PyValue_CLOSE(one);
                goto error;
            }
            int set_result = _PyValue_SetItem(mapping, key, newval);
            if (set_result < 0) {
                err_key = key;
                err_newval = newval;
                PyValue_CLOSE(zero);
                PyValue_CLOSE(one);
                goto error;
            }
            _PyValue_XCloseDraining(newval);
            _PyValue_XCloseDraining(key);
        }
        PyValue_CLOSE(zero);
        PyValue_CLOSE(one);
    }

    _PyObject_DecRefDraining(it);
    _PyValue_XCloseDraining(bound_get);
    return PyValue_None;

error:
    _PyObject_DecRefDraining(it);
    _PyValue_XCloseDraining(err_key);
    _PyValue_XCloseDraining(err_newval);
    _PyValue_XCloseDraining(bound_get);
    return PyValue_NULL;
}

/* Helper function for namedtuple() ************************************/

typedef struct {
    PyObject_HEAD
    Py_ssize_t index;
    PyObject* doc;
} _tuplegetterobject;

#define tuplegetterobject_CAST(op)  ((_tuplegetterobject *)(op))

/*[clinic input]
@classmethod
_tuplegetter.__new__ as tuplegetter_new

    index: Py_ssize_t
    doc: object
    /
[clinic start generated code]*/

static PyValue
tuplegetter_new_impl(PyTypeObject *type, Py_ssize_t index, PyValueBorrow doc)
/*[clinic end generated code: output=31e061093b1d8b19 input=87c576a5bdbc0bbb]*/
{
    _tuplegetterobject* self;
    PyObject *doc_obj = _PyValue_AsObjectAt(doc, BOX_SITE_FIELD);
    if (doc_obj == NULL) {
        return PyValue_NULL;
    }
    self = (_tuplegetterobject *)type->tp_alloc(type, 0);
    if (self == NULL) {
        Py_DECREF(doc_obj);
        return PyValue_NULL;
    }
    self->index = index;
    self->doc = doc_obj;
    return _PyValue_FromObjectResult((PyObject *)self);
}

static PyValue
tuplegetter_descr_get_value(PyObject *self, PyValueBorrow obj, PyObject *type)
{
    Py_ssize_t index = tuplegetterobject_CAST(self)->index;

    if (PyValue_IsNull(obj) || PyValue_IsNone(obj)) {
        return PyValue_DUP(PyValue_FromObjectBorrow(self));
    }
    if (!PyValue_IsObject(obj) ||
        !PyTuple_Check(PyValue_AsKnownObjectBorrow(obj)))
    {
        PyErr_Format(PyExc_TypeError,
                     "descriptor for index '%zd' for tuple subclasses "
                     "doesn't apply to '%s' object",
                     index,
                     PyValue_TYPE(obj)->tp_name);
        return PyValue_NULL;
    }

    PyObject *tuple = PyValue_AsKnownObjectBorrow(obj);
    if (!valid_index(index, PyTuple_GET_SIZE(tuple))) {
        PyErr_SetString(PyExc_IndexError, "tuple index out of range");
        return PyValue_NULL;
    }

    return PyTuple_GetValue(tuple, index);
}

_Py_VALUE_THUNK_DESCRGET(tuplegetter_descr_get, tuplegetter_descr_get_value)

static int
tuplegetter_descr_set(PyObject *self, PyObject *obj, PyObject *value)
{
    if (value == NULL) {
        PyErr_SetString(PyExc_AttributeError, "can't delete attribute");
    } else {
        PyErr_SetString(PyExc_AttributeError, "can't set attribute");
    }
    return -1;
}

static int
tuplegetter_traverse(PyObject *self, visitproc visit, void *arg)
{
    _tuplegetterobject *tuplegetter = tuplegetterobject_CAST(self);
    Py_VISIT(Py_TYPE(tuplegetter));
    Py_VISIT(tuplegetter->doc);
    return 0;
}

static int
tuplegetter_clear(PyObject *self)
{
    _tuplegetterobject *tuplegetter = tuplegetterobject_CAST(self);
    Py_CLEAR(tuplegetter->doc);
    return 0;
}

static void
tuplegetter_dealloc(PyObject *self)
{
    PyTypeObject *tp = Py_TYPE(self);
    PyObject_GC_UnTrack(self);
    (void)tuplegetter_clear(self);
    tp->tp_free(self);
    Py_DECREF(tp);
}

static PyObject*
tuplegetter_reduce(PyObject *op, PyObject *Py_UNUSED(dummy))
{
    _tuplegetterobject *self = tuplegetterobject_CAST(op);
    return Py_BuildValue("(O(nO))", (PyObject *)Py_TYPE(self),
                         self->index, self->doc);
}

static PyObject*
tuplegetter_repr(PyObject *op)
{
    _tuplegetterobject *self = tuplegetterobject_CAST(op);
    return PyUnicode_FromFormat("%s(%zd, %R)",
                                _PyType_Name(Py_TYPE(self)),
                                self->index, self->doc);
}


static PyMemberDef tuplegetter_members[] = {
    {"__doc__",  _Py_T_OBJECT, offsetof(_tuplegetterobject, doc), 0},
    {0}
};

static PyMethodDef tuplegetter_methods[] = {
    {"__reduce__", tuplegetter_reduce, METH_NOARGS, NULL},
    {NULL},
};

static PyType_Slot tuplegetter_slots[] = {
    {Py_tp_dealloc, tuplegetter_dealloc},
    {Py_tp_repr, tuplegetter_repr},
    {Py_tp_traverse, tuplegetter_traverse},
    {Py_tp_clear, tuplegetter_clear},
    {Py_tp_methods, tuplegetter_methods},
    {Py_tp_members, tuplegetter_members},
    {Py_tp_descr_get, tuplegetter_descr_get},
    {_Py_value_descr_get, tuplegetter_descr_get_value},
    {Py_tp_descr_set, tuplegetter_descr_set},
    {Py_tp_new, tuplegetter_new},
    {0, NULL},
};

static PyType_Spec tuplegetter_spec = {
    .name = "collections._tuplegetter",
    .basicsize = sizeof(_tuplegetterobject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = tuplegetter_slots,
};


/* module level code ********************************************************/

static int
collections_traverse(PyObject *mod, visitproc visit, void *arg)
{
    collections_state *state = get_module_state(mod);
    Py_VISIT(state->deque_type);
    Py_VISIT(state->defdict_type);
    Py_VISIT(state->dequeiter_type);
    Py_VISIT(state->dequereviter_type);
    Py_VISIT(state->tuplegetter_type);
    return 0;
}

static int
collections_clear(PyObject *mod)
{
    collections_state *state = get_module_state(mod);
    Py_CLEAR(state->deque_type);
    Py_CLEAR(state->defdict_type);
    Py_CLEAR(state->dequeiter_type);
    Py_CLEAR(state->dequereviter_type);
    Py_CLEAR(state->tuplegetter_type);
    return 0;
}

static void
collections_free(void *module)
{
    (void)collections_clear((PyObject *)module);
}

PyDoc_STRVAR(collections_doc,
"High performance data structures.\n\
- deque:        ordered collection accessible from endpoints only\n\
- defaultdict:  dict subclass with a default value factory\n\
");

static struct PyMethodDef collections_methods[] = {
    _COLLECTIONS__COUNT_ELEMENTS_METHODDEF
    {NULL,       NULL}          /* sentinel */
};

#define ADD_TYPE(MOD, SPEC, TYPE, BASE) do {                        \
    TYPE = (PyTypeObject *)PyType_FromMetaclass(NULL, MOD, SPEC,    \
                                                (PyObject *)BASE);  \
    if (TYPE == NULL) {                                             \
        return -1;                                                  \
    }                                                               \
    if (PyModule_AddType(MOD, TYPE) < 0) {                          \
        return -1;                                                  \
    }                                                               \
} while (0)

extern int (*_PyUnicode_JoinDequeFast)(PyObject *, PyObject *, PyObject **);

static inline void
deque_join_copy_ascii(unsigned char *dst, const unsigned char *src, Py_ssize_t len)
{
    if (len <= 16) {
        if (len >= 8) {
            memcpy(dst, src, 8);
            memcpy(dst + len - 8, src + len - 8, 8);
        }
        else if (len >= 4) {
            memcpy(dst, src, 4);
            memcpy(dst + len - 4, src + len - 4, 4);
        }
        else if (len >= 2) {
            memcpy(dst, src, 2);
            dst[len - 1] = src[len - 1];
        }
        else if (len == 1) {
            dst[0] = src[0];
        }
        return;
    }
    memcpy(dst, src, (size_t)len);
}

/* Direct 2-pass exact-ASCII join over collections.deque blocks, bypassing
 * PySequence_Fast's list materialization, dequeiter_next_value, and per-item
 * INCREF/DECREF. Works across subinterpreters via tp_iter + tp_base identity. */
static int
deque_join_ascii_fast(PyObject *separator, PyObject *seq, PyObject **out_res)
{
    if (Py_UNLIKELY(separator != NULL && !PyUnicode_Check(separator))) {
        return 0;
    }
    PyTypeObject *tp = Py_TYPE(seq);
    if (tp->tp_iter != deque_iter || tp->tp_base != &PyBaseObject_Type) {
        return 0;
    }
    dequeobject *deque = (dequeobject *)seq;
    int handled = 0;
    Py_BEGIN_CRITICAL_SECTION(deque);
    Py_ssize_t seqlen = Py_SIZE(deque);
    if (seqlen == 0) {
        *out_res = PyUnicode_New(0, 0);
        handled = 1;
        goto done;
    }
    if (seqlen == 1) {
        PyValue v0 = deque->leftblock->data[deque->leftindex];
        if (PyValue_IsObject(v0)) {
            PyObject *item0 = PyValue_AsKnownObjectBorrow(v0);
            if (PyUnicode_CheckExact(item0)) {
                *out_res = Py_NewRef(item0);
                handled = 1;
            }
        }
        goto done;
    }

    const unsigned char *sep_data;
    Py_ssize_t seplen;
    if (separator == NULL) {
        sep_data = (const unsigned char *)" ";
        seplen = 1;
    }
    else {
        if (Py_UNLIKELY(!PyUnicode_CheckExact(separator) ||
                        !PyUnicode_IS_COMPACT_ASCII(separator))) {
            goto done;
        }
        seplen = PyUnicode_GET_LENGTH(separator);
        sep_data = (const unsigned char *)(((const PyASCIIObject *)separator) + 1);
    }

    /* Pass 1: verify all items are exact compact ASCII str and sum lengths.
     * Unsigned accumulation detects Py_ssize_t overflow with a single sign-bit
     * check ((Py_ssize_t)usz < 0) without per-iteration 64-bit constant loads. */
    size_t usz = 0;
    PyTypeObject *const str_type = &PyUnicode_Type;
    block *b = deque->leftblock;
    Py_ssize_t idx = deque->leftindex;
    Py_ssize_t rem = seqlen;
    while (rem > 0) {
        Py_ssize_t chunk = BLOCKLEN - idx;
        if (chunk > rem) {
            chunk = rem;
        }
        const PyValue *vals = b->data + idx;
        for (Py_ssize_t i = 0; i < chunk; i++) {
            if (i + 4 < chunk && PyValue_IsObject(vals[i + 4])) {
                __builtin_prefetch(_PyValue_AsKnownObjectBorrowPointer(vals[i + 4]), 0, 3);
            }
            PyValue v = vals[i];
            if (Py_UNLIKELY(!PyValue_IsObject(v))) {
                goto done;
            }
            PyObject *item = _PyValue_AsKnownObjectBorrowPointer(v);
            if (Py_UNLIKELY(Py_TYPE(item) != str_type ||
                            !PyUnicode_IS_COMPACT_ASCII(item))) {
                goto done;
            }
            usz += (size_t)PyUnicode_GET_LENGTH(item);
            if (Py_UNLIKELY((Py_ssize_t)usz < 0)) {
                goto done;
            }
        }
        rem -= chunk;
        b = b->rightlink;
        idx = 0;
    }
    Py_ssize_t sz = (Py_ssize_t)usz;
    if (seplen != 0) {
        Py_ssize_t nseps = seqlen - 1;
        if (Py_UNLIKELY(seplen > (PY_SSIZE_T_MAX - sz) / nseps)) {
            goto done;
        }
        sz += nseps * seplen;
    }
    if (sz == 0) {
        *out_res = PyUnicode_New(0, 0);
        handled = 1;
        goto done;
    }

    /* Pass 2: allocate output ASCII str and copy directly from deque blocks. */
#ifdef Py_GIL_DISABLED
    size_t saved_state = deque->state;
#endif
    PyObject *res = PyUnicode_New(sz, 127);
    if (Py_UNLIKELY(res == NULL)) {
        *out_res = NULL;
        handled = 1;
        goto done;
    }
#ifdef Py_GIL_DISABLED
    if (Py_UNLIKELY(deque->state != saved_state)) {
        Py_DECREF(res);
        goto done;
    }
#endif
    unsigned char *dst = (unsigned char *)(((PyASCIIObject *)res) + 1);
    b = deque->leftblock;
    idx = deque->leftindex;
    rem = seqlen;
    if (seplen == 0) {
        while (rem > 0) {
            Py_ssize_t chunk = BLOCKLEN - idx;
            if (chunk > rem) {
                chunk = rem;
            }
            const PyValue *vals = b->data + idx;
            for (Py_ssize_t i = 0; i < chunk; i++) {
                if (i + 4 < chunk) {
                    __builtin_prefetch(
                        _PyValue_AsKnownObjectBorrowPointer(vals[i + 4]), 0, 3);
                }
                const PyASCIIObject *item =
                    (const PyASCIIObject *)_PyValue_AsKnownObjectBorrowPointer(vals[i]);
                Py_ssize_t itemlen = item->length;
                if (itemlen != 0) {
                    deque_join_copy_ascii(
                        dst, (const unsigned char *)(item + 1), itemlen);
                    dst += itemlen;
                }
            }
            rem -= chunk;
            b = b->rightlink;
            idx = 0;
        }
    }
    else if (seplen == 1) {
        unsigned char sep_ch = sep_data[0];
        int first = 1;
        while (rem > 0) {
            Py_ssize_t chunk = BLOCKLEN - idx;
            if (chunk > rem) {
                chunk = rem;
            }
            const PyValue *vals = b->data + idx;
            for (Py_ssize_t i = 0; i < chunk; i++) {
                if (i + 4 < chunk) {
                    __builtin_prefetch(
                        _PyValue_AsKnownObjectBorrowPointer(vals[i + 4]), 0, 3);
                }
                if (!first) {
                    *dst++ = sep_ch;
                }
                first = 0;
                const PyASCIIObject *item =
                    (const PyASCIIObject *)_PyValue_AsKnownObjectBorrowPointer(vals[i]);
                Py_ssize_t itemlen = item->length;
                if (itemlen != 0) {
                    deque_join_copy_ascii(
                        dst, (const unsigned char *)(item + 1), itemlen);
                    dst += itemlen;
                }
            }
            rem -= chunk;
            b = b->rightlink;
            idx = 0;
        }
    }
    else {
        int first = 1;
        while (rem > 0) {
            Py_ssize_t chunk = BLOCKLEN - idx;
            if (chunk > rem) {
                chunk = rem;
            }
            const PyValue *vals = b->data + idx;
            for (Py_ssize_t i = 0; i < chunk; i++) {
                if (i + 4 < chunk) {
                    __builtin_prefetch(
                        _PyValue_AsKnownObjectBorrowPointer(vals[i + 4]), 0, 3);
                }
                if (!first) {
                    deque_join_copy_ascii(dst, sep_data, seplen);
                    dst += seplen;
                }
                first = 0;
                const PyASCIIObject *item =
                    (const PyASCIIObject *)_PyValue_AsKnownObjectBorrowPointer(vals[i]);
                Py_ssize_t itemlen = item->length;
                if (itemlen != 0) {
                    deque_join_copy_ascii(
                        dst, (const unsigned char *)(item + 1), itemlen);
                    dst += itemlen;
                }
            }
            rem -= chunk;
            b = b->rightlink;
            idx = 0;
        }
    }
    assert(dst == (unsigned char *)(((PyASCIIObject *)res) + 1) + sz);
    *out_res = res;
    handled = 1;
done:
    (void)0;
    Py_END_CRITICAL_SECTION();
    return handled;
}

static int
collections_exec(PyObject *module) {
    collections_state *state = get_module_state(module);
    ADD_TYPE(module, &deque_spec, state->deque_type, NULL);
    ADD_TYPE(module, &defdict_spec, state->defdict_type, &PyDict_Type);
    ADD_TYPE(module, &dequeiter_spec, state->dequeiter_type, NULL);
    ADD_TYPE(module, &dequereviter_spec, state->dequereviter_type, NULL);
    ADD_TYPE(module, &tuplegetter_spec, state->tuplegetter_type, NULL);

    if (PyModule_AddType(module, &PyODict_Type) < 0) {
        return -1;
    }

    _Py_atomic_store_ptr_relaxed(&_PyUnicode_JoinDequeFast,
                                 (void *)deque_join_ascii_fast);

    return 0;
}

#undef ADD_TYPE

static struct PyModuleDef_Slot collections_slots[] = {
    _Py_ABI_SLOT,
    {Py_mod_exec, collections_exec},
    {Py_mod_multiple_interpreters, Py_MOD_PER_INTERPRETER_GIL_SUPPORTED},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, NULL}
};

static struct PyModuleDef _collectionsmodule = {
    .m_base = PyModuleDef_HEAD_INIT,
    .m_name = "_collections",
    .m_doc = collections_doc,
    .m_size = sizeof(collections_state),
    .m_methods = collections_methods,
    .m_slots = collections_slots,
    .m_traverse = collections_traverse,
    .m_clear = collections_clear,
    .m_free = collections_free,
};

/* Reserve a fresh rightblock for an unbounded deque whose rightblock is full
 * (rightindex == BLOCKLEN - 1), setting rightindex = -1 so the caller's
 * inline ridx + 1 writes into b->data[0].  Returns 0 on success, -1 on OOM
 * with MemoryError cleared and the deque unchanged. */
static int
deque_reserve_right_unlocked(PyObject *obj)
{
    dequeobject *deque = (dequeobject *)obj;
    assert(deque->maxlen < 0);
    assert(deque->rightindex == BLOCKLEN - 1);
    block *b = newblock(deque);
    if (b == NULL) {
        PyErr_Clear();
        return -1;
    }
    b->leftlink = deque->rightblock;
    CHECK_END(deque->rightblock->rightlink);
    deque->rightblock->rightlink = b;
    deque->rightblock = b;
    MARK_END(b->rightlink);
    deque->rightindex = -1;
    return 0;
}

static uintptr_t
deque_lookup_method_descr(PyObject *tp_dict, const char *name,
                          PyCFunction expected_meth,
                          const PyMethodDef **out_ml)
{
    uintptr_t descr_word = 0;
    PyValue dv = PyValue_NULL;
    int drc = PyDict_GetValueString(tp_dict, name, &dv);
    if (drc < 0) {
        PyErr_Clear();
    }
    else if (drc > 0 && !PyValue_IsNull(dv)) {
        PyValueBorrow db = PyValue_Borrow(dv);
        if (PyValue_IsObject(db)) {
            PyObject *dobj = PyValue_AsKnownObjectBorrow(db);
            if (Py_IS_TYPE(dobj, &PyMethodDescr_Type) &&
                ((PyMethodDescrObject *)dobj)->d_method != NULL &&
                ((PyMethodDescrObject *)dobj)->d_method->ml_meth == expected_meth)
            {
                descr_word = (uintptr_t)_PyValue_Word(db);
                if (out_ml != NULL) {
                    *out_ml = ((PyMethodDescrObject *)dobj)->d_method;
                }
            }
        }
        PyValue_CLOSE(dv);
    }
    return descr_word;
}

int
_PyCollections_GetDequeAppendInfo(PyInterpreterState *interp,
                                  _PyCollectionsDequeAppendInfo *out)
{
    if (interp == NULL || out == NULL) {
        return 0;
    }
    PyObject *modules = interp->imports.modules;
    if (modules == NULL || !PyDict_CheckExact(modules)) {
        return 0;
    }
    PyValue mod_v = PyValue_NULL;
    int rc = PyDict_GetValueString(modules, "_collections", &mod_v);
    if (rc <= 0 || PyValue_IsNull(mod_v)) {
        if (rc < 0) {
            PyErr_Clear();
        }
        return 0;
    }
    PyTypeObject *dq_tp = NULL;
    PyValueBorrow mod_b = PyValue_Borrow(mod_v);
    if (PyValue_IsObject(mod_b)) {
        PyObject *mod = PyValue_AsKnownObjectBorrow(mod_b);
        if (PyModule_Check(mod) && PyModule_GetDef(mod) == &_collectionsmodule) {
            collections_state *state = (collections_state *)_PyModule_GetState(mod);
            if (state != NULL) {
                dq_tp = state->deque_type;
            }
        }
    }
    if (dq_tp == NULL || dq_tp->tp_basicsize != (Py_ssize_t)sizeof(dequeobject)) {
        PyValue_CLOSE(mod_v);
        return 0;
    }
    unsigned int ver = _PyType_GetVersionForCurrentState(interp, dq_tp);
    if (ver == 0) {
        PyValue_CLOSE(mod_v);
        return 0;
    }
    uintptr_t descr_word = 0;
    uintptr_t popleft_descr_word = 0;
    uintptr_t pop_descr_word = 0;
    const PyMethodDef *append_ml = NULL;
    PyObject *tp_dict = _PyType_GetDict(dq_tp);
    if (tp_dict != NULL && PyDict_CheckExact(tp_dict)) {
        descr_word = deque_lookup_method_descr(
            tp_dict, "append", _PyCFunction_CAST(deque_append), &append_ml);
        popleft_descr_word = deque_lookup_method_descr(
            tp_dict, "popleft", _PyCFunction_CAST(deque_popleft), NULL);
        pop_descr_word = deque_lookup_method_descr(
            tp_dict, "pop", _PyCFunction_CAST(deque_pop), NULL);
    }
    PyValue_CLOSE(mod_v);

#if SIZEOF_VOID_P > 4
    static_assert(sizeof(((dequeobject *)0)->rightindex) == 4,
                  "deque fast append assumes 32-bit rightindex");
    static_assert(sizeof(((dequeobject *)0)->maxlen) == 8,
                  "deque fast append assumes 64-bit maxlen");
    static_assert(sizeof(((dequeobject *)0)->state) == 8,
                  "deque fast append assumes 64-bit state");
    static_assert(sizeof(((dequeobject *)0)->rightblock) == 8,
                  "deque fast append assumes 64-bit rightblock pointer");
    static_assert(sizeof(PyValue) == 8,
                  "deque fast append assumes 8-byte PyValue elements");
#endif
    out->deque_type_version = (uint32_t)ver;
    out->append_meth = _PyCFunction_CAST(deque_append);
    out->append_ml = append_ml;
    out->append_descr_word = descr_word;
    out->popleft_descr_word = popleft_descr_word;
    out->pop_descr_word = pop_descr_word;
    out->reserve_right = deque_reserve_right_unlocked;
    out->blocklen = BLOCKLEN;
    out->off_rightblock = (int32_t)offsetof(dequeobject, rightblock);
    out->off_rightindex = (int32_t)offsetof(dequeobject, rightindex);
    out->off_maxlen = (int32_t)offsetof(dequeobject, maxlen);
    out->off_state = (int32_t)offsetof(dequeobject, state);
    out->off_block_data = (int32_t)offsetof(block, data);
    return 1;
}

PyMODINIT_FUNC
PyInit__collections(void)
{
    return PyModuleDef_Init(&_collectionsmodule);
}
