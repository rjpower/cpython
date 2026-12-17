/* The borrow stack: see Include/internal/pycore_borrow.h and
   pyjit/design/native-boundary.md.

   The stack is a chain of chunks.  A run of entries never straddles two
   chunks, so a tuple run is one contiguous array.  A mark is the stack top
   when a scope opened; release pops entries down to it, retiring chunks it
   empties on the way.  Chunks come from the raw allocator, so a thread state
   can be freed from any thread. */

#include "Python.h"
#include "pycore_borrow.h"
#include "pycore_ceval.h"         // _Py_set_eval_breaker_bit()
#include "pycore_pyerrors.h"      // _Py_FatalErrorFormat()
#include "pycore_pystate.h"       // _PyThreadState_GET()
#include "pycore_traceback.h"     // _Py_DumpStack()
#include "pycore_tuple.h"         // PyTuple_GET_VALUE()
#include "pycore_value.h"         // PyValue_AsObject()
#include "pycore_value_api.h"     // _PyValue_THUNK_AT()

#define BORROW_CHUNK_SLOTS 1024

/* The run returned for an empty tuple.  It is never read. */
static PyObject *const empty_run[1] = {NULL};

/* Tagged non-object markers on the borrow stack (PyObject * is >= 8-byte aligned):
 *   low bits 01: BORROW_SKIP(n) — step over `n` unowned vector slots below
 *   low bits 11: BORROW_CELL_TAG — below are [cell_ptr, owned_box_or_NULL]
 */
#define BORROW_SKIP(n) ((PyObject *)(((uintptr_t)(n) << 2) | 1))
#define BORROW_IS_SKIP(o) (((uintptr_t)(o) & 3) == 1)
#define BORROW_SKIP_COUNT(o) ((Py_ssize_t)((uintptr_t)(o) >> 2))
#define BORROW_CELL_TAG ((PyObject *)(uintptr_t)3)
#define BORROW_IS_CELL(o) ((o) == BORROW_CELL_TAG)

static inline _PyBorrowStack *
borrow_stack(PyThreadState *tstate)
{
    return &((_PyThreadStateImpl *)tstate)->borrow;
}

void
_PyBorrowStack_Init(_PyBorrowStack *s)
{
    _PyBorrowChunk *base = &s->base.chunk;
    base->previous = NULL;
    base->previous_top = NULL;
    base->end = s->base.base_slots + _PY_BORROW_BASE_SLOTS;
    base->base_depth = 0;
    assert(_PyBorrowChunk_Slots(base) == s->base.base_slots);
    s->chunk = base;
    s->top = _PyBorrowChunk_Slots(base);
    s->end = base->end;
    s->eval_floor = NULL;
    s->in_call = 0;
    s->spare = NULL;
}

#ifdef Py_DEBUG
/* Number of entries below p, or -1 if p is not a position on the stack at or
   below the top. */
static Py_ssize_t
borrow_depth(const _PyBorrowStack *s, PyObject **p)
{
    PyObject **limit = s->top;
    for (const _PyBorrowChunk *c = s->chunk; c != NULL; c = c->previous) {
        if (_PyBorrowChunk_Slots(c) <= p && p <= limit) {
            return c->base_depth + (p - _PyBorrowChunk_Slots(c));
        }
        limit = c->previous_top;
    }
    return -1;
}
#endif

#if defined(Py_DEBUG) || !defined(NDEBUG)
static Py_ssize_t
borrow_raw_depth(const _PyBorrowStack *s)
{
    return s->chunk->base_depth + (s->top - _PyBorrowChunk_Slots(s->chunk));
}
#endif

Py_ssize_t
_PyBorrow_Depth(PyThreadState *tstate)
{
    _PyBorrowStack *s = borrow_stack(tstate);
    Py_ssize_t count = 0;
    PyObject **top = s->top;
    for (const _PyBorrowChunk *c = s->chunk; c != NULL; c = c->previous) {
        PyObject **slots = _PyBorrowChunk_Slots(c);
        for (PyObject **q = top; q > slots;) {
            PyObject *o = *--q;
            if (BORROW_IS_SKIP(o)) {
                Py_ssize_t skip = BORROW_SKIP_COUNT(o);
                count += skip + 1;
                q -= skip;
                continue;
            }
            if (BORROW_IS_CELL(o)) {
                count += 1;
                q -= 2;
                continue;
            }
            count += 1;
        }
        top = c->previous_top;
    }
    return count;
}

static void borrow_release(_PyBorrowStack *s, _PyBorrowMark mark);

/* A thread that still has a frame is a daemon thread that stopped while
   taking the GIL in mid-evaluation; its C frames may still hold borrows. */
static int
borrow_thread_has_frame(PyThreadState *tstate)
{
    return tstate->current_frame != tstate->base_frame;
}

void
_PyBorrowStack_ReleaseAll(PyThreadState *tstate)
{
    if (!borrow_thread_has_frame(tstate)) {
        _PyBorrowStack *s = borrow_stack(tstate);
        borrow_release(s, _PyBorrowChunk_Slots(&s->base.chunk));
    }
}

void
_PyBorrowStack_Fini(PyThreadState *tstate)
{
    _PyBorrowStack *s = borrow_stack(tstate);
    /* A thread state that failed allocation before init is zero-filled. */
    _PyBorrowChunk *chunk = s->chunk;
    /* The entries were released while the thread state could still run
       code: by PyThreadState_Clear(), and for the finalizing thread by
       interpreter_clear().  A thread stopped in mid-evaluation keeps its
       entries, as it keeps its frames, and they are not released here. */
    assert(chunk == NULL || borrow_thread_has_frame(tstate) ||
           borrow_raw_depth(s) == 0);
    while (chunk != NULL && chunk != &s->base.chunk) {
        _PyBorrowChunk *previous = chunk->previous;
        PyMem_RawFree(chunk);
        chunk = previous;
    }
    PyMem_RawFree(s->spare);
    _PyBorrowStack_Init(s);
}

int
_PyBorrowStack_Visit(PyThreadState *tstate, visitproc visit, void *arg)
{
    _PyBorrowStack *s = borrow_stack(tstate);
    PyObject **top = s->top;
    for (const _PyBorrowChunk *c = s->chunk; c != NULL; c = c->previous) {
        /* Downward, as release walks, to find each vector's skip entry
           before its slots. */
        for (PyObject **q = top; q > _PyBorrowChunk_Slots(c);) {
            PyObject *o = *--q;
            if (BORROW_IS_SKIP(o)) {
                q -= BORROW_SKIP_COUNT(o);
                continue;
            }
            if (BORROW_IS_CELL(o)) {
                q--;
                o = *--q;
                Py_VISIT(o);
                continue;
            }
            Py_VISIT(o);
        }
        top = c->previous_top;
    }
    return 0;
}

void
_PyBorrow_RequestRelease(PyThreadState *tstate)
{
    _PyBorrowStack *s = borrow_stack(tstate);
    if (s->eval_floor != NULL && !s->in_call) {
        _Py_set_eval_breaker_bit(tstate, _PY_BORROW_RELEASE_BIT);
    }
}

/* Open a chunk with room for n entries on top of the current one. */
static int
borrow_grow(_PyBorrowStack *s, Py_ssize_t n)
{
    _PyBorrowChunk *chunk = s->spare;
    if (chunk != NULL && chunk->end - _PyBorrowChunk_Slots(chunk) >= n) {
        s->spare = NULL;
    }
    else {
        Py_ssize_t size = Py_MAX(n, BORROW_CHUNK_SLOTS);
        if ((size_t)size > (PY_SSIZE_T_MAX - sizeof(_PyBorrowChunk))
                           / sizeof(PyObject *)) {
            PyErr_NoMemory();
            return -1;
        }
        chunk = PyMem_RawMalloc(sizeof(_PyBorrowChunk)
                                + (size_t)size * sizeof(PyObject *));
        if (chunk == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        chunk->end = _PyBorrowChunk_Slots(chunk) + size;
    }
    chunk->previous = s->chunk;
    chunk->previous_top = s->top;
    chunk->base_depth = s->chunk->base_depth
                        + (s->top - _PyBorrowChunk_Slots(s->chunk));
    s->chunk = chunk;
    s->top = _PyBorrowChunk_Slots(chunk);
    s->end = chunk->end;
    return 0;
}

/* Keep one emptied chunk of the standard size for the next growth; an
   oversized chunk for a long tuple is not kept for the thread's lifetime. */
static void
borrow_chunk_retire(_PyBorrowStack *s, _PyBorrowChunk *chunk)
{
    if (s->spare == NULL
        && chunk->end - _PyBorrowChunk_Slots(chunk) == BORROW_CHUNK_SLOTS) {
        s->spare = chunk;
    }
    else {
        PyMem_RawFree(chunk);
    }
}

static void
borrow_release(_PyBorrowStack *s, _PyBorrowMark mark)
{
    /* Re-read the stack on every iteration: a deallocator may push or pop. */
    while (s->top != mark) {
        if (s->top == _PyBorrowChunk_Slots(s->chunk)) {
            /* The chunk is empty: pop it. */
            _PyBorrowChunk *done = s->chunk;
            assert(done != &s->base.chunk);
            s->chunk = done->previous;
            s->top = done->previous_top;
            s->end = s->chunk->end;
            borrow_chunk_retire(s, done);
            continue;
        }
        PyObject *o = *--s->top;
        if (BORROW_IS_SKIP(o)) {
            /* A vector lies wholly in one chunk and holds no mark: stepping
               over it never passes a mark in this chunk. */
            PyObject **vector = s->top - BORROW_SKIP_COUNT(o);
            assert(vector >= _PyBorrowChunk_Slots(s->chunk));
            assert(!(_PyBorrowChunk_Slots(s->chunk) <= mark && mark <= s->top) ||
                   vector >= mark);
            s->top = vector;
            continue;
        }
        if (BORROW_IS_CELL(o)) {
            assert(s->top - _PyBorrowChunk_Slots(s->chunk) >= 2);
            s->top--;
            o = *--s->top;
            assert(!(_PyBorrowChunk_Slots(s->chunk) <= mark && mark <= s->top + 2) ||
                   s->top >= mark);
            Py_XDECREF(o);
            continue;
        }
        Py_XDECREF(o);
    }
}

void
_PyBorrowScope_Release(PyThreadState *tstate, _PyBorrowMark mark)
{
    _PyBorrowStack *s = borrow_stack(tstate);
#ifdef Py_DEBUG
    /* A scope's Exit runs on the thread state that its Enter used. */
    assert(tstate == _PyThreadState_GET());
    if (borrow_depth(s, mark) < 0) {
        /* Releasing would pop live entries of outer scopes and then run off
           the bottom of the stack. */
        _Py_FatalErrorFormat(__func__,
            "borrow scope mark %p is not on the borrow stack of thread "
            "state %p at or below its top %p (depth %zd): a scope exited "
            "out of LIFO order, or an eval floor released entries that a "
            "live scope owned", (void *)mark, (void *)tstate,
            (void *)s->top, _PyBorrow_Depth(tstate));
    }
#endif
    borrow_release(s, mark);
}

#ifdef Py_DEBUG
/* The measured limit of rule L (pyjit/design/native-boundary.md, section 5):
   warn once per push site when the entries above the innermost eval floor
   exceed this count.  A parse in a loop whose trip count depends on the input
   needs its own scope (Py_BEGIN_BORROW_SCOPE). */
#define BORROW_SCOPE_WARN_SIZE 10000
#define BORROW_WARN_SITES 32

static void
borrow_check_size(PyThreadState *tstate, _PyBorrowStack *s, void *site)
{
    Py_ssize_t depth = borrow_raw_depth(s);
    if (depth <= BORROW_SCOPE_WARN_SIZE) {
        return;
    }
    if (s->eval_floor != NULL) {
        depth -= borrow_depth(s, s->eval_floor);
        if (depth <= BORROW_SCOPE_WARN_SIZE) {
            return;
        }
    }
    static void *warned[BORROW_WARN_SITES];
    static int nwarned;
    for (int i = 0; i < nwarned; i++) {
        if (warned[i] == site) {
            return;
        }
    }
    if (nwarned == BORROW_WARN_SITES) {
        return;
    }
    warned[nwarned++] = site;
    fprintf(stderr,
            "Warning: a borrow scope holds %zd entries (limit %d); the push "
            "at %p is in an unbounded loop without its own scope:\n",
            depth, BORROW_SCOPE_WARN_SIZE, site);
    _Py_DumpStack(fileno(stderr));
}

#  if defined(__GNUC__) || defined(__clang__)
#    define BORROW_PUSH_SITE() __builtin_return_address(0)
#  else
#    define BORROW_PUSH_SITE() NULL
#  endif
#  define BORROW_CHECK_SIZE(tstate, s) \
       borrow_check_size((tstate), (s), BORROW_PUSH_SITE())
#else
#  define BORROW_CHECK_SIZE(tstate, s) ((void)0)
#endif

PyObject *
_PyBorrow_Keep(PyObject *owned)
{
    assert(owned != NULL);
    PyThreadState *tstate = _PyThreadState_GET();
    _PyBorrowStack *s = borrow_stack(tstate);
    if (s->top == s->end && borrow_grow(s, 1) < 0) {
        Py_DECREF(owned);
        return NULL;
    }
    *s->top++ = owned;
    _PyBorrow_RequestRelease(tstate);
    BORROW_CHECK_SIZE(tstate, s);
    return owned;
}

PyObject *
_PyBorrow_KeepForCell(PyObject *cell, PyObject *owned)
{
    assert(cell != NULL);
    assert(owned != NULL);
    PyThreadState *tstate = _PyThreadState_GET();
    _PyBorrowStack *s = borrow_stack(tstate);
    if (s->end - s->top < 3 && borrow_grow(s, 3) < 0) {
        Py_DECREF(owned);
        return NULL;
    }
    s->top[0] = owned;
    s->top[1] = cell;
    s->top[2] = BORROW_CELL_TAG;
    s->top += 3;
    _PyBorrow_RequestRelease(tstate);
    BORROW_CHECK_SIZE(tstate, s);
    return owned;
}

static int
borrow_box_matches_inline(PyObject *box, PyValue old)
{
    if (PyValue_IsInlineInt(old)) {
        if (!PyLong_CheckExact(box)) {
            return 0;
        }
        return PyValue_FromObjectBorrow(box).bits == old.bits;
    }
    assert(PyValue_IsInlineFloat(old));
    if (!PyFloat_CheckExact(box)) {
        return 0;
    }
    double a = PyFloat_AS_DOUBLE(box);
    double b = PyValue_InlineFloat(old);
    return memcmp(&a, &b, sizeof(double)) == 0;
}

void
_PyBorrow_DetachCellBox(PyObject *cell, PyValue old)
{
    PyThreadState *tstate = _PyThreadState_GET();
    _PyBorrowStack *s = borrow_stack(tstate);
    PyObject **floor = s->eval_floor;
    PyObject **top = s->top;
    for (_PyBorrowChunk *c = s->chunk; c != NULL; c = c->previous) {
        PyObject **slots = _PyBorrowChunk_Slots(c);
        PyObject **stop = (floor != NULL && slots <= floor && floor <= top)
            ? floor : slots;
        for (PyObject **q = top; q > stop;) {
            PyObject *o = *--q;
            if (BORROW_IS_SKIP(o)) {
                q -= BORROW_SKIP_COUNT(o);
                continue;
            }
            if (BORROW_IS_CELL(o)) {
                PyObject *tag_cell = *--q;
                PyObject **box_slot = --q;
                if (tag_cell == cell && *box_slot != NULL &&
                    borrow_box_matches_inline(*box_slot, old))
                {
                    *box_slot = NULL;
                    return;
                }
                continue;
            }
        }
        if (stop == floor && floor != NULL) {
            break;
        }
        top = c->previous_top;
    }
}

/* The two borrow entries box for their caller (pyjit/design/proposals/
   value-api-g.md, section 1.2). In stats builds each entry states the box
   argument of its own caller and shares its body, a static function that
   takes the argument, with its For form; elsewhere the body is the entry. */
#ifdef Py_STATS
#  define BORROW_STATIC static
#  define BORROW_BODY(NAME) NAME##_body
#else
#  define BORROW_STATIC
#  define BORROW_BODY(NAME) NAME
#endif
#define borrow_box(V0) _PyValue_AsObjectFor((V0), at)

BORROW_STATIC PyObject **
BORROW_BODY(_PyBorrow_ValueVector)(const PyValue *values, Py_ssize_t n
                                   _PyBox_AT_PARAM)
{
    assert(n >= 0);
    assert(!PyErr_Occurred());
    PyThreadState *tstate = _PyThreadState_GET();
    _PyBorrowStack *s = borrow_stack(tstate);
    /* The OFFSET slot, the vector and its skip entry share one chunk with the
       boxes, so filling them cannot fail on growth.  A vector of objects is
       filled in one pass; the first inline word counts the boxes, and when
       the chunk has no room for them the vector is filled again in a chunk
       that has. */
    Py_ssize_t size = n + 2;
    if (s->end - s->top < size && borrow_grow(s, size) < 0) {
        return NULL;
    }
    PyObject **vector;
    Py_ssize_t boxes;
    for (;;) {
        vector = s->top + 1;
        boxes = 0;
        for (Py_ssize_t i = 0; i < n; i++) {
            assert(PyValue_IsLanguageValue(values[i]));
            _PyValue_RecheckHome(values[i]);
            if (PyValue_IsInline(values[i])) {
                vector[i] = NULL;
                boxes++;
            }
            else {
                vector[i] = PyValue_AsKnownObjectBorrow(values[i]);
            }
        }
        size = n + 2 + boxes;
        if (s->end - s->top >= size) {
            break;
        }
        if (borrow_grow(s, size) < 0) {
            return NULL;
        }
    }
    /* Every caller exits its own scope after the call, so a release request
       would only cost an atomic OR now and a pending-call check later. */
    vector[-1] = NULL;
    vector[n] = BORROW_SKIP(n + 1);
    s->top = vector + n + 1;
    if (boxes == 0) {
        BORROW_CHECK_SIZE(tstate, s);
        return vector;
    }
    /* Boxing allocates, and an object allocator hook (PyMem_SetAllocator)
       may run any code, including Python code.  What that code calls exits
       its own scope or activation, so the top comes back and the reserved
       room is still there.  The hook must not push outside a scope. */
    for (Py_ssize_t i = 0; i < n; i++) {
        if (PyValue_IsInline(values[i])) {
            PyObject *box = borrow_box(values[i]);
            if (box == NULL) {
                return NULL;
            }
            assert(s->top < s->end);
            *s->top++ = box;
            vector[i] = box;
        }
    }
    BORROW_CHECK_SIZE(tstate, s);
    return vector;
}

/* The items of a tuple are a vector of values that the tuple keeps alive, as
 * the arguments of a call are: the vector form borrows them and steps over
 * them when the scope exits, where a count for each item would be taken and
 * released again.  The caller holds the tuple until the scope exits. */
BORROW_STATIC PyObject *const *
BORROW_BODY(_PyBorrow_TupleItems)(PyObject *tuple, Py_ssize_t n
                                  _PyBox_AT_PARAM)
{
    assert(PyTuple_Check(tuple));
    assert(0 <= n && n <= PyTuple_GET_SIZE(tuple));
    if (n == 0) {
        return empty_run;
    }
    /* The callers of a parser hold no scope of their own: the eval loop
       releases at its next instruction boundary. */
    _PyBorrow_RequestRelease(_PyThreadState_GET());
    return BORROW_BODY(_PyBorrow_ValueVector)(_PyTuple_ITEMS(tuple), n
                                              _PyBox_AT_ARG(at));
}

#ifdef Py_STATS
/* A Clinic or parser tuple view boxes for the function that parses: kind
   THUNK, owned by the caller. */
PyObject *const *
_PyBorrow_TupleItems(PyObject *tuple, Py_ssize_t n)
{
    return _PyBorrow_TupleItems_body(
        tuple, n, _PyValue_THUNK_AT(BOX_SITE_CALL_ADAPTER));
}

PyObject *const *
_PyBorrow_TupleItemsFor(PyObject *tuple, Py_ssize_t n, _PyBoxAt at)
{
    return _PyBorrow_TupleItems_body(tuple, n, at);
}

// A vector whose caller does not name the callee: owned by the caller.
PyObject **
_PyBorrow_ValueVector(const PyValue *values, Py_ssize_t n)
{
    return _PyBorrow_ValueVector_body(
        values, n, _PyBox_AT(BOX_SITE_CALL_ADAPTER, BOX_KIND_CALL_ADAPTER,
                             _Py_BOX_CALLER()));
}
#endif


void
PyBorrowScope_Enter(PyBorrowScope *scope)
{
    scope->_mark = _PyBorrowScope_Enter(_PyThreadState_GET());
}

void
PyBorrowScope_Exit(PyBorrowScope *scope)
{
    _PyBorrowScope_Exit(_PyThreadState_GET(), (_PyBorrowMark)scope->_mark);
}
