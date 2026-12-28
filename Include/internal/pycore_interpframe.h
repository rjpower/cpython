#ifndef Py_INTERNAL_INTERP_FRAME_H
#define Py_INTERNAL_INTERP_FRAME_H

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_code.h"          // _PyCode_CODE()
#include "pycore_finalizer_queue.h" // _PyValue_XCloseDraining()
#include "pycore_interpframe_structs.h" // _PyInterpreterFrame
#include "pycore_ir.h"            // _PyCodeExec
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_LOAD_PTR_ACQUIRE()
#include "pycore_value.h"      // PyValue_AsKnownObjectBorrow()
#include "pycore_stats.h"         // CALL_STAT_INC()
#include "pycore_tuple.h"         // PyTuple_GET_VALUE()

#ifdef __cplusplus
extern "C" {
#endif

static inline PyCodeObject *_PyFrame_GetCode(_PyInterpreterFrame *f) {
    assert(f->f_executable != NULL);
    assert(PyCode_Check(f->f_executable));
    return f->f_executable;
}

/* The executing copy of the code of f, which f->instr_ptr points into.  Its
 * words follow it in memory (make_exec()), so it is found
 * from the frame's own pointer to them, without the code: an unstarted
 * frame, at its Start word, has no code yet (_PyRop_frame_InitImage). */
static inline _PyCodeExec *
_PyFrame_Exec(_PyInterpreterFrame *f)
{
    _PyCodeExec *exec = (_PyCodeExec *)f->ir_words - 1;
    assert(exec->words == f->ir_words);
    assert(_PyIR_IsStartWord(*f->instr_ptr) ||
           exec == _PyFrame_GetCode(f)->_co_exec);
    return exec;
}

/* The entries that frame switches to f go through (Python/jit.c,
 * publish()), or NULL.  Every copy has a header, the entry frame's too,
 * whose entries are NULL, so the frame's own pointer finds it for any frame
 * that control switches to. */
static inline const void *const *
_PyFrame_JitEntries(_PyInterpreterFrame *f)
{
    return ((_PyCodeExec *)f->ir_words - 1)->jit_entries;
}

/* What monitoring observes at the word at instr of f's executing copy
 * (_PyIR_OBSERVE_*).  Every copy has a header, the entry frame's too, so
 * the frame's own pointer finds it. */
static inline uint8_t
_PyFrame_Observed(_PyInterpreterFrame *f, const _PyIRWord *instr)
{
    const uint8_t *observe = ((_PyCodeExec *)f->ir_words - 1)->observe;
    return observe == NULL ? 0 : observe[instr - f->ir_words];
}

/* The word index of the instruction at instr, which is f_lasti for
 * frame->instr_ptr.  The word before the first, which the unwinding of a
 * frame that has not finished an instruction reads, is at -1. */
static inline int
_PyFrame_InstrOffset(_PyInterpreterFrame *f, const _PyIRWord *instr)
{
    return (int)(instr - f->ir_words);
}

/* The word of the instruction at a word index. */
static inline _PyIRWord *
_PyFrame_InstrAt(_PyInterpreterFrame *f, int offset)
{
    return f->ir_words + offset;
}

/* Start a frame of code, whose executing copy exists: _PyCode_GetExec()
 * has succeeded for it, which the call paths ensure.  Returns the copy. */
static inline void
_PyFrame_InitIRInstrPtrExec(_PyInterpreterFrame *frame, const _PyCodeExec *exec)
{
    frame->instr_ptr = exec->words;
    frame->ir_words = exec->words;
#ifdef Py_GIL_DISABLED
    frame->tlbc_index = 0;
#endif
}

static inline const _PyCodeExec *
_PyFrame_InitIRInstrPtr(_PyInterpreterFrame *frame, PyCodeObject *code)
{
    _PyCodeExec *exec = (_PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec);
    assert(exec != NULL);
    frame->instr_ptr = exec->words;
    frame->ir_words = exec->words;
#ifdef Py_GIL_DISABLED
    frame->tlbc_index = 0;
#endif
    return exec;
}

// Similar to _PyFrame_GetCode(), but return NULL if the frame is invalid or
// freed. Used by dump_frame() in Python/traceback.c. The function uses
// heuristics to detect freed memory, it's not 100% reliable.
static inline PyCodeObject* _Py_NO_SANITIZE_THREAD
_PyFrame_SafeGetCode(_PyInterpreterFrame *f)
{
    // The function may be NULL on a legit sentinel frame, but it's
    // more likely that it's a sign of an invalid frame.
    if (f->f_funcobj == NULL) {
        return NULL;
    }

    if (f->f_executable == NULL) {
        return NULL;
    }
    PyCodeObject *ptr = f->f_executable;
    if (_PyMem_IsPtrFreed(ptr)) {
        return NULL;
    }
    PyObject *executable = (PyObject *)f->f_executable;
    if (_PyObject_IsFreed(executable)) {
        return NULL;
    }
    if (!PyCode_Check(executable)) {
        return NULL;
    }
    return (PyCodeObject *)executable;
}


// Similar to PyUnstable_InterpreterFrame_GetLasti(), but return NULL if the
// frame is invalid or freed. Used by dump_frame() in Python/traceback.c. The
// function uses heuristics to detect freed memory, it's not 100% reliable.
static inline int _Py_NO_SANITIZE_THREAD
_PyFrame_SafeGetLasti(struct _PyInterpreterFrame *f)
{
    // Code based on _PyFrame_GetBytecode() but replace _PyFrame_GetCode()
    // with _PyFrame_SafeGetCode().
    PyCodeObject *co = _PyFrame_SafeGetCode(f);
    if (co == NULL) {
        return -1;
    }

    _PyCodeExec *exec = co->_co_exec;
    if (exec == NULL || co->_co_ir == NULL || f->instr_ptr < exec->words
        || f->instr_ptr >= exec->words + exec->nwords) {
        return -1;
    }
    return _PyCode_WordOffset(co, (int)(f->instr_ptr - exec->words));
}

static inline PyFunctionObject *_PyFrame_GetFunction(_PyInterpreterFrame *f) {
    assert(f->f_funcobj != NULL);
    assert(PyFunction_Check(f->f_funcobj));
    return f->f_funcobj;
}

/* Every running thread frame of func (in any thread of interp) that borrows
 * its code takes a reference of its own, and becomes cold: func's code is
 * being replaced.  When suspended activations hide frames from the walk,
 * retains old_code on interp until every activation is visible again.
 * The world is stopped, or the caller holds the GIL. */
extern void _PyFrame_OwnCodeOfFunction(PyInterpreterState *interp,
                                       PyFunctionObject *func,
                                       PyCodeObject *old_code);

/* Once no suspended activations remain on interp, promote any visible
 * borrowing thread frame whose function no longer holds f_executable and
 * release the deferred code references. */
extern void _PyFrame_DrainSuspendedCodes(PyInterpreterState *interp);

/* Unconditionally release deferred suspended-code references at interpreter
 * finalization. */
extern void _PyFrame_FiniSuspendedCodes(PyInterpreterState *interp);

/* The depth of the thread's frame: its Python frames, the recursion count */
static inline int _PyThreadState_FrameDepth(PyThreadState *tstate) {
    return tstate->current_frame == NULL ? 0 : tstate->current_frame->depth;
}

/* Frame flags accessors (_PyFRAME_F_COLD, _PyFRAME_F_OWNS_CODE,
 * _PyFRAME_F_BORROWED_FUNC, _PyFRAME_F_HAS_LAZY_TB). */
#ifndef Py_GIL_DISABLED
#define _PyFRAME_F_HAS_LAZY_TB    (1u << 7)

static inline bool
_PyFrame_HasLazyTB(const _PyInterpreterFrame *f)
{
    return (f->flags & _PyFRAME_F_HAS_LAZY_TB) != 0;
}

extern void _PyFrame_MaterializeLazyTB(_PyInterpreterFrame *frame);
#endif
static inline bool
_PyFrame_HasBorrowedFunc(const _PyInterpreterFrame *f)
{
    return (f->flags & _PyFRAME_F_BORROWED_FUNC) != 0;
}

static inline void
_PyFrame_PromoteBorrowedFunc(_PyInterpreterFrame *f)
{
    if (_PyFrame_HasBorrowedFunc(f)) {
        assert(f->owner == FRAME_OWNED_BY_THREAD);
        assert(f->f_funcobj != NULL);
        Py_INCREF(f->f_funcobj);
        f->flags &= (uint8_t)~_PyFRAME_F_BORROWED_FUNC;
    }
}

/* Promote any _PyFRAME_F_BORROWED_FUNC thread frames from the thread's top
 * frame down through target (inclusive) so that mutating target's locals or
 * exposing a PyFrameObject cannot leave a descendant frame with a dangling
 * borrowed f_funcobj.  Set walk_other_threads only when HEAD_LOCK is not held
 * (e.g. locals-proxy writes, never inside _PyFrame_MakeAndSetFrameObject). */
extern void _PyFrame_PromoteBorrowedAbove(PyThreadState *tstate,
                                          _PyInterpreterFrame *target,
                                          bool walk_other_threads);

static inline bool
_PyFrame_IsCold(const _PyInterpreterFrame *f)
{
    return (f->flags & _PyFRAME_F_COLD) != 0;
}

static inline void
_PyFrame_SetCold(_PyInterpreterFrame *f)
{
    _PyFrame_PromoteBorrowedFunc(f);
    f->flags |= _PyFRAME_F_COLD;
}

static inline bool
_PyFrame_OwnsCode(const _PyInterpreterFrame *f)
{
    return (f->flags & _PyFRAME_F_OWNS_CODE) != 0;
}

static inline void
_PyFrame_SetOwnsCode(_PyInterpreterFrame *f)
{
    _PyFrame_PromoteBorrowedFunc(f);
    f->flags |= _PyFRAME_F_OWNS_CODE | _PyFRAME_F_COLD;
}

/* Relinquish temporary code ownership on a newly published thread frame when
 * its function still holds the same code object, allowing fast-path return. */
static inline void
_PyFrame_RelinquishCodeIfUnchanged(_PyInterpreterFrame *frame)
{
    if (frame->owner == FRAME_OWNED_BY_THREAD &&
        _PyFrame_OwnsCode(frame) &&
        frame->f_funcobj != NULL)
    {
        PyCodeObject *code = frame->f_executable;
        PyObject *cur_code = FT_ATOMIC_LOAD_PTR_ACQUIRE(
            frame->f_funcobj->func_code);
        if (cur_code == (PyObject *)code) {
            frame->flags &= (uint8_t)~_PyFRAME_F_OWNS_CODE;
            if (frame->frame_obj == NULL
#ifndef Py_GIL_DISABLED
                && !_PyFrame_HasLazyTB(frame)
#endif
            ) {
                frame->flags &= (uint8_t)~_PyFRAME_F_COLD;
            }
            Py_DECREF(code);
        }
    }
}

/* A thread frame's code, at its retirement: closed if the frame owns it */
static inline void _PyFrame_ReleaseThreadCode(_PyInterpreterFrame *f) {
    if (_PyFrame_OwnsCode(f)) {
        f->flags &= (uint8_t)~_PyFRAME_F_OWNS_CODE;
        Py_DECREF(f->f_executable);
    }
}

/* The builtins of a frame that runs code: its function's, which never
 * change (every such frame has a function) */
static inline PyObject *_PyFrame_GetBuiltins(_PyInterpreterFrame *f) {
    return _PyFrame_GetFunction(f)->func_builtins;
}

/* The globals of a frame: its function's (NULL only for sentinel or cleared
 * frames whose f_funcobj is NULL). */
static inline PyObject *_PyFrame_GetGlobals(const _PyInterpreterFrame *f) {
    return f->f_funcobj != NULL ? f->f_funcobj->func_globals : NULL;
}

/* The locals mapping for a non-optimized frame (stored on PyFrameObject),
 * or NULL when none is attached. */
PyAPI_FUNC(PyObject *) _PyFrame_GetLocalsObj(const _PyInterpreterFrame *frame);
PyAPI_FUNC(int) _PyFrame_SetLocalsSlow(_PyInterpreterFrame *frame, PyObject *locals);

static inline int
_PyFrame_SetLocals(_PyInterpreterFrame *frame, PyObject *locals)
{
    if (locals == NULL) {
        return 0;
    }
    return _PyFrame_SetLocalsSlow(frame, locals);
}

static inline bool
_PyFrame_HasPendingKwargs(const _PyInterpreterFrame *f)
{
    return (f->flags & _PyFRAME_F_PENDING_KWARGS) != 0;
}

static inline uint16_t
_PyFrame_PendingKwargsSlot(const _PyInterpreterFrame *f)
{
    PyCodeObject *co = _PyFrame_GetCode((_PyInterpreterFrame *)f);
    return (uint16_t)(co->co_argcount + co->co_kwonlyargcount +
                      ((co->co_flags & CO_VARARGS) != 0));
}

static inline void
_PyFrame_SetPendingKwargs(_PyInterpreterFrame *f)
{
    f->flags |= _PyFRAME_F_PENDING_KWARGS;
}

static inline void
_PyFrame_ClearPendingKwargs(_PyInterpreterFrame *f)
{
    f->flags &= (uint8_t)~_PyFRAME_F_PENDING_KWARGS;
}

#ifdef Py_DEBUG
static inline bool
_PyFrame_HasLLTrace(const _PyInterpreterFrame *f)
{
    return (f->flags & _PyFRAME_F_LLTRACE) != 0;
}

static inline bool
_PyFrame_HasLLTraceFull(const _PyInterpreterFrame *f)
{
    return (f->flags & _PyFRAME_F_LLTRACE_FULL) != 0;
}

static inline void
_PyFrame_SetLLTrace(_PyInterpreterFrame *f, int lltrace)
{
    uint8_t bits = 0;
    if (lltrace > 0) {
        bits |= _PyFRAME_F_LLTRACE;
        if (lltrace >= 5) {
            bits |= _PyFRAME_F_LLTRACE_FULL;
        }
    }
    f->flags = (uint8_t)((f->flags & (uint8_t)~(_PyFRAME_F_LLTRACE |
                                                _PyFRAME_F_LLTRACE_FULL)) | bits);
}
#endif

static inline PyValue *_PyFrame_Stackbase(_PyInterpreterFrame *f) {
    return f->slots + _PyFrame_Exec(f)->nfixed;
}

#define FRAME_SPECIALS_SIZE ((int)(offsetof(_PyInterpreterFrame, slots) / sizeof(PyObject *)))

static_assert(offsetof(_PyInterpreterFrame, slots) % sizeof(PyObject *) == 0,
              "frame slots must be word-aligned");
static_assert(sizeof(PyValue) == sizeof(PyObject *),
              "frame slots are pointer-sized words");

static inline int
_PyFrame_NumSlotsForCodeObject(PyCodeObject *code)
{
    /* co_framesize is set when the code is lowered (_PyCode_GetExec()) */
    assert(code->co_framesize >= FRAME_SPECIALS_SIZE);
    return code->co_framesize - FRAME_SPECIALS_SIZE;
}

/* The slots of f, which the IR's fields index */
static inline PyValue *
_PyFrame_Slots(_PyInterpreterFrame *f)
{
    return f->slots;
}

/* The number of slots of f: the fixed slots and the temporaries */
static inline int
_PyFrame_NumSlots(_PyInterpreterFrame *f)
{
    return _PyFrame_NumSlotsForCodeObject(_PyFrame_GetCode(f));
}

/* The slot that a result nothing reads goes to: the hidden local after the
 * constant slots, the last below the temporaries.  It holds the last
 * discarded result until the next discard or the end of the frame, and
 * f_locals never shows it. */
static inline int
_PyFrame_DiscardSlotForCodeObject(PyCodeObject *co)
{
    return (int)co->_co_exec->nfixed - 1;
}

static inline int
_PyFrame_DiscardSlot(_PyInterpreterFrame *f)
{
    return _PyFrame_DiscardSlotForCodeObject(_PyFrame_GetCode(f));
}

/* A checked physical home capability, shared with the bitmap placement. */
static inline void
_PyFrame_WriteHome(_PyInterpreterFrame *frame, PyValue *home, PyValue value)
{
    assert(frame != NULL && home >= frame->slots);
    // The entry frame has no code: its one value slot follows the frame
    assert(frame->owner == FRAME_OWNED_BY_INTERPRETER ||
           home < frame->slots + _PyFrame_NumSlots(frame));
    *home = value;
}

static inline PyValue
_PyFrame_TakeHome(_PyInterpreterFrame *frame, PyValue *home)
{
    PyValue value = *home;
    _PyFrame_WriteHome(frame, home, PyValue_NULL);
    return value;
}

/* The owner of V, the view of a temporary whose slot the same expression
 * clears: the count moves from the slot to the C local.  The one
 * count-free conversion from a borrow to an owner, shared by known-home
 * removal and the checked native interpreter exit. */
static inline PyValue
_PyIR_AdoptTemp(PyValueBorrow view)
{
    PyValue owner = {view.bits};
    return owner;
}

/* These commits retain facts supplied by the actual physical transport.
 * Logical stack absence alone does not establish a vacant recipient. */
static inline void
_PyFrame_PublishVacantHome(_PyInterpreterFrame *frame, PyValue *home,
                          PyValue value)
{
    _PyFrame_WriteHome(frame, home, value);
}

static inline void
_PyFrame_ReplaceKnownHome(_PyInterpreterFrame *frame, PyValue *home,
                        PyValueBorrow old, PyValue value)
{
    assert(PyValue_Is(*home, old));
    (void)old;
    _PyFrame_WriteHome(frame, home, value);
}

static inline PyValue
_PyFrame_TakeKnownHome(_PyInterpreterFrame *frame, PyValue *home,
                      PyValueBorrow value)
{
    assert(PyValue_Is(*home, value));
    PyValue owner = _PyIR_AdoptTemp(value);
    _PyFrame_WriteHome(frame, home, PyValue_NULL);
    return owner;
}

/* Only a checked owning frame-array operand supplies this interval. Detach
 * before each close so reentrant collection sees the remaining owners. */
static inline void
_PyFrame_CloseHomeRange(_PyInterpreterFrame *frame, PyValue *homes, int count)
{
    assert(frame->owner != FRAME_OWNED_BY_INTERPRETER);
    assert(count >= 0 && homes >= frame->slots);
    assert(homes + count <= frame->slots + _PyFrame_NumSlots(frame));
    while (count > 0) {
        PyValue owner = _PyFrame_TakeHome(frame, homes + --count);
        PyValue_CLOSE(owner);
    }
}

/* Hand v to f, which a call returns to or a send resumes: it goes to the
 * slot that f named, a temporary, a local or the discard slot.  The write
 * releases the slot's old value after it, as STORE_FAST does.  A frame that
 * the interpreter entry made receives once, into an empty slot. */
static inline void
_PyFrame_PublishReturnSlot(_PyInterpreterFrame *f, PyValue v)
{
    assert(f->owner == FRAME_OWNED_BY_INTERPRETER ||
           f->return_slot < _PyFrame_NumSlots(f));
    PyValue old = f->slots[f->return_slot];
    f->slots[f->return_slot] = v;
    _PyValue_CheckHome(v);
    PyValue_XCLOSE(old);
}

/* V goes to the slot that f named; the caller goes on from f's return_pc. */
static inline void
_PyFrame_SetReturnValue(_PyInterpreterFrame *f, PyValue v)
{
    _PyFrame_PublishReturnSlot(f, v);
}

/* Materialize a compiler-proven virtual empty kwargs binding before a read
 * or before publishing a frame object to observers. */
int _PyFrame_MaterializeKwargs(_PyInterpreterFrame *frame);

/* Release the temporaries of f from slot first on and leave them NULL.
 * The slot rules of register-ir.md §1.5.4 (regcfg.c:_PyRegCfg_Compact)
 * make slot order the stack order: a temporary takes the lowest slot above
 * every slot held at its definition, a canonical temporary takes the slot
 * of its stack position, window outputs stay in their window, and a folded
 * load's reserved slot holds NULL. So clearing from the highest slot down
 * releases the latest value first, as upstream pops its stack: the inputs
 * a raising handler left go before the temporaries beneath them. */
static inline void
_PyFrame_ClearTemporaries(_PyInterpreterFrame *f, int first)
{
    for (int i = _PyFrame_NumSlots(f); i-- > first;) {
        PyValue ref = f->slots[i];  // a move: cleared below
        if (!PyValue_IsNull(ref)) {
            f->slots[i] = PyValue_NULL;
            PyValue_CLOSE(ref);
        }
    }
}

/* Bindings stay dynamic. Scratch ranges are clipped before touching homes. */
static inline bool
_PyFrame_NextHomeRange(const _PyIRHomeView *view, uint32_t *cursor,
                       int *begin, int *end)
{
    if (*cursor == 0) {
        *cursor = 1;
        if (view->nbindings != 0) {
            *begin = 0;
            *end = view->nbindings;
            return true;
        }
    }
    while (*cursor - 1 < view->nranges) {
        const _PyIRPhaseRange *range = &view->ranges[(*cursor)++ - 1];
        if (range->begin >= view->scratch_limit) {
            return false;
        }
        *begin = view->nbindings + range->begin;
        *end = view->nbindings + Py_MIN(range->end, view->scratch_limit);
        if (*begin < *end) {
            return true;
        }
    }
    return false;
}

/* Initialize cursor to UINT32_MAX. Each interval is returned once, from
 * selected scratch down to bindings; callers may clip it by a live cursor. */
static inline bool
_PyFrame_PreviousHomeRange(const _PyIRHomeView *view, uint32_t *cursor,
                           int *begin, int *end)
{
    if (*cursor == UINT32_MAX) {
        assert(view->nranges < UINT32_MAX);
        *cursor = view->nranges + 1;
    }
    while (*cursor > 1) {
        const _PyIRPhaseRange *range = &view->ranges[--*cursor - 1];
        *begin = view->nbindings + range->begin;
        *end = view->nbindings + Py_MIN(range->end, view->scratch_limit);
        if (*begin < *end) {
            return true;
        }
    }
    if (*cursor == 1) {
        *cursor = 0;
        *begin = 0;
        *end = view->nbindings;
        return *end != 0;
    }
    return false;
}

static inline void
_PyFrame_CopyHeader(_PyInterpreterFrame *src, _PyInterpreterFrame *dest)
{
    dest->f_executable = src->f_executable;
    // Don't leave a dangling pointer to the old frame when creating generators
    // and coroutines:
    dest->previous = NULL;
    dest->f_funcobj = src->f_funcobj;
    dest->frame_obj = src->frame_obj;
    dest->instr_ptr = src->instr_ptr;
    dest->ir_words = src->ir_words;
#ifdef Py_GIL_DISABLED
    dest->tlbc_index = src->tlbc_index;
#endif
    dest->return_slot = src->return_slot;
    dest->return_pc = src->return_pc;
    /* The copy has not run in a unit; dest's owner counts its code.
     * Preserve pending_kwargs, disturbed, and debug lltrace bits. */
    uint8_t keep = _PyFRAME_F_PENDING_KWARGS | _PyFRAME_F_DISTURBED;
#ifdef Py_DEBUG
    keep |= _PyFRAME_F_LLTRACE | _PyFRAME_F_LLTRACE_FULL;
#endif
    dest->flags = (uint8_t)(src->flags & keep);
}

/* Move the slots of src, the frame that departs, to dest. */
static inline void
_PyFrame_Copy(_PyInterpreterFrame *src, _PyInterpreterFrame *dest)
{
    int nslots = _PyFrame_NumSlots(src);
    _PyFrame_CopyHeader(src, dest);
    for (int i = 0; i < nslots; i++) {
        dest->slots[i] = src->slots[i];
        src->slots[i] = PyValue_NULL;
    }
}


/* The pairs of a constant block beyond the eighth entry (n is the whole
 * count, dst the start of the block).  Exported for the frames that
 * _testinternalcapi pushes. */
PyAPI_FUNC(void) _PyFrame_CopyConstSlotsMore(PyValue *dst, const PyValueBorrow *src,
                                             int n);
PyAPI_FUNC(void) _PyFrame_ZeroConstSlotsMore(PyValue *dst, int n);

/* Copy the image of the constant slots of an exec to dst, the
 * first of them in a new frame: n >= 1 of them, two slots at a time.  The
 * constants are not owned (the frame borrows them from co_consts through the
 * code that it holds), so the copy takes no count and the exit closes
 * nothing.  The image holds an even number of entries: for an odd n the last
 * pair also writes the slot after the last constant, the discard slot, which
 * is NULL in a new frame, from the NULL that pads the image.  Each test takes
 * the next pair only when there are constants for it, and the pairs beyond
 * IR_CONST_IMAGE_MAX are a call. */
static inline void
_PyFrame_CopyConstSlots(PyValue *dst, const PyValueBorrow *src, int n)
{
    static_assert(IR_CONST_IMAGE_MAX == 8, "the copy has four pairs");
    memcpy(dst, src, 2 * sizeof(PyValue));
    if (n > 2) {
        memcpy(dst + 2, src + 2, 2 * sizeof(PyValue));
        if (n > 4) {
            memcpy(dst + 4, src + 4, 2 * sizeof(PyValue));
            if (n > 6) {
                memcpy(dst + 6, src + 6, 2 * sizeof(PyValue));
                if (n > IR_CONST_IMAGE_MAX) {
                    _PyFrame_CopyConstSlotsMore(dst, src, n);
                }
            }
        }
    }
}

/* The exit's counterpart of _PyFrame_CopyConstSlots(): NULL the n constant
 * slots in the same pairs.  They own no count, so there is nothing to close,
 * but a popped frame's slots must be NULL for the next frame, of any code.
 * For an odd n the last pair also writes the discard slot, which the caller
 * has already closed. */
static inline void
_PyFrame_ZeroConstSlots(PyValue *dst, int n)
{
    static_assert(IR_CONST_IMAGE_MAX == 8, "the zeroing has four pairs");
    memset(dst, 0, 2 * sizeof(PyValue));
    if (n > 2) {
        memset(dst + 2, 0, 2 * sizeof(PyValue));
        if (n > 4) {
            memset(dst + 4, 0, 2 * sizeof(PyValue));
            if (n > 6) {
                memset(dst + 6, 0, 2 * sizeof(PyValue));
                if (n > IR_CONST_IMAGE_MAX) {
                    _PyFrame_ZeroConstSlotsMore(dst, n);
                }
            }
        }
    }
}

/* The header fields of a frame that follow from its code, with the constant
 * image: what a pushed frame's Start word writes (_PyRop_frame_InitImage), and
 * _PyFrame_InitializeExec with the rest.  The return head is the frame's
 * word, which the push or the initializer set.  The code and the ownership
 * bits are the push's: the frame is current before it starts, and code that
 * runs then (a release's finalizer) may walk it or assign __code__, which
 * makes the unstarted frame own its code (_PyFrame_OwnCodeOfFunction). */
static inline Py_ALWAYS_INLINE void
_PyFrame_InitImage(_PyInterpreterFrame *frame, PyCodeObject *code,
                   const _PyCodeExec *exec)
{
    assert(frame->f_executable == code);
    (void)code;
    frame->return_pc = frame->instr_ptr;
    frame->return_slot = 0;
    frame->flags &= (uint8_t)~_PyFRAME_F_DISTURBED;

    // The constant slots, which are NULL: copy the image
    if (exec->nconst) {
        _PyFrame_CopyConstSlots(frame->slots + exec->const_first, exec->const_image,
                                exec->nconst);
    }
}

/* The header fields that a push writes besides the links and the function:
 * the globals, the code, the owner and the ownership bits (the frame is
 * current, and may be walked, before it starts), the frame's words with the
 * frame at word 0, unstarted, and the fields that a binder may write before
 * the start (pending_kwargs) or that the frame's first dispatch sets
 * (lltrace) */
static inline Py_ALWAYS_INLINE void
_PyFrame_InitPushHead(_PyInterpreterFrame *frame, PyFunctionObject *func,
                      const _PyCodeExec *exec)
{
    (void)func;
    // Borrowed from the function unless the frame comes to own it: an owner
    // other than the thread counts it
    frame->f_executable = exec->code;
    frame->owner = FRAME_OWNED_BY_THREAD;
    _PyFrame_InitIRInstrPtrExec(frame, exec);
    frame->flags = 0;
}

/* The header of a frame of exec's code that the push writes: the links, the
 * function (func, moved in), no frame object, and the push's
 * head (_PyFrame_InitPushHead).  The frame is unstarted, at its Start word,
 * which writes the rest (frame.InitImage) when an arm enters it (py.Start).
 * previous is NULL for a frame that the evaluator's entry links, which
 * writes its depth then. */
static inline Py_ALWAYS_INLINE void
_PyFrame_InitPushed(_PyInterpreterFrame *frame, _PyInterpreterFrame *previous,
                    PyValue func, const _PyCodeExec *exec)
{
    PyFunctionObject *func_obj = _PyValue_FunctionOwnerSteal(func);
    frame->previous = previous;
    frame->depth = previous == NULL ? 0 : previous->depth + 1;
    frame->f_funcobj = func_obj;
    frame->frame_obj = NULL;
    _PyFrame_InitPushHead(frame, func_obj, exec);
}

/* _PyFrame_Initialize() given exec, code's executing copy: the whole
 * header, with the frame past its Start word (_PyIR_StartWords) */
static inline Py_ALWAYS_INLINE int
_PyFrame_InitializeExec(
    PyThreadState *tstate, _PyInterpreterFrame *frame, PyValue func,
    PyObject *locals, PyCodeObject *code, const _PyCodeExec *exec,
    _PyInterpreterFrame *previous)
{
    assert(exec == code->_co_exec);
    (void)tstate;
    _PyFrame_InitPushed(frame, previous, func, exec);
    frame->instr_ptr = exec->words + _PyIR_StartWords(exec->words);
    _PyFrame_InitImage(frame, code, exec);
    return _PyFrame_SetLocals(frame, locals);
}

/* Consumes func and locals. The caller supplies initialized value storage. */
static inline Py_ALWAYS_INLINE int
_PyFrame_Initialize(
    PyThreadState *tstate, _PyInterpreterFrame *frame, PyValue func,
    PyObject *locals, PyCodeObject *code,
    _PyInterpreterFrame *previous)
{
    const _PyCodeExec *exec =
        (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec);
    assert(exec != NULL);
    return _PyFrame_InitializeExec(tstate, frame, func, locals, code, exec,
                                   previous);
}

/* The free variables of a frame that is about to run: a new owner of each of
 * the function's closure cells in the last co_nfreevars slots, where
 * LOAD_DEREF reads them.  Entry does this, not a word of the code, so the
 * cells are there before the first word, in a generator's frame and in a
 * frame that is inspected before it runs.  It cannot fail or run Python.
 * A frame that never runs (PyFrame_New) has no closure and is not given them. */
static inline Py_ALWAYS_INLINE void
_PyFrame_CopyFreeVars(_PyInterpreterFrame *frame, PyCodeObject *code)
{
    int nfree = code->co_nfreevars;
    if (nfree == 0) {
        return;
    }
    PyObject *closure = _PyFrame_GetFunction(frame)->func_closure;
    assert(closure != NULL && PyTuple_GET_SIZE(closure) == nfree);
    PyValue *free = frame->slots + code->co_nlocalsplus - nfree;
    for (int i = 0; i < nfree; i++) {
        free[i] = PyValue_XDUP(PyTuple_GET_VALUE(closure, i));
    }
}

/* Gets the pointer to the locals array of this frame.
 */
static inline PyValue*
_PyFrame_GetLocalsArray(_PyInterpreterFrame *frame)
{
    return frame->slots;
}

/* Whether a write through f_locals changed a home since the bit was last
 * taken; the bit is cleared.  Code that rereads the homes takes it. */
static inline bool
_PyFrame_TakeDisturbed(_PyInterpreterFrame *frame)
{
    if ((_Py_atomic_load_uint8_relaxed(&frame->flags) & _PyFRAME_F_DISTURBED) == 0) {
        return false;
    }
    return (_Py_atomic_and_uint8(&frame->flags, (uint8_t)~_PyFRAME_F_DISTURBED)
            & _PyFRAME_F_DISTURBED) != 0;
}

/* Determine whether a frame is incomplete.
 * A frame is incomplete if it is part way through
 * creating cell objects or a generator or coroutine.
 *
 * Frames on the frame stack are incomplete until the
 * first RESUME instruction.
 * Frames owned by a generator are always complete.
 *
 * NOTE: We allow racy accesses to the instruction pointer
 * from other threads for sys._current_frames() and similar APIs.
 */
static inline bool _Py_NO_SANITIZE_THREAD
_PyFrame_IsIncomplete(_PyInterpreterFrame *frame)
{
    if (frame->owner >= FRAME_OWNED_BY_INTERPRETER) {
        return true;
    }
    return frame->owner != FRAME_OWNED_BY_GENERATOR &&
           _PyFrame_InstrOffset(frame, frame->instr_ptr) <
               (int)_PyFrame_Exec(frame)->first_traceable;
}

static inline _PyInterpreterFrame *
_PyFrame_GetFirstComplete(_PyInterpreterFrame *frame)
{
    while (frame && _PyFrame_IsIncomplete(frame)) {
        frame = frame->previous;
    }
    return frame;
}

static inline _PyInterpreterFrame *
_PyThreadState_GetFrame(PyThreadState *tstate)
{
    return _PyFrame_GetFirstComplete(tstate->current_frame);
}

// Update last_profiled_frame for remote profiler frame caching.
// Only update if we're removing the exact frame that was last profiled.
// This avoids corrupting the cache when transient frames (called and returned
// between profiler samples) update last_profiled_frame to addresses the
// profiler never saw.
// The sequence distinguishes this anchor from a later frame that reuses the
// same _PyInterpreterFrame address.
static inline void
_PyThreadState_UpdateLastProfiledFrame(PyThreadState *tstate,
                                       _PyInterpreterFrame *frame,
                                       _PyInterpreterFrame *previous)
{
    if (tstate->last_profiled_frame == frame) {
        tstate->last_profiled_frame = previous;
        tstate->last_profiled_frame_seq++;
    }
}

/* For use by _PyFrame_GetFrameObject
  Do not call directly. */
PyAPI_FUNC(PyFrameObject *)
_PyFrame_MakeAndSetFrameObject(_PyInterpreterFrame *frame);

/* Gets the PyFrameObject for this frame, lazily
 * creating it if necessary.
 * Returns a borrowed reference */
static inline PyFrameObject *
_PyFrame_GetFrameObject(_PyInterpreterFrame *frame)
{

    assert(!_PyFrame_IsIncomplete(frame));
    PyFrameObject *res = (PyFrameObject*)FT_ATOMIC_LOAD_PTR_ACQUIRE(frame->frame_obj);
    if (res != NULL) {
        return res;
    }
    return _PyFrame_MakeAndSetFrameObject(frame);
}

// Exported for external JIT support
PyAPI_FUNC(void)
_PyFrame_ClearLocals(_PyInterpreterFrame *frame);

#ifdef Py_DEBUG
// Abort if a live slot of the frame holds a malformed value.
// Exported for lltrace in _testinternalcapi, which includes ceval.h.
PyAPI_FUNC(void) _PyValue_CheckFrame(_PyInterpreterFrame *frame);
// The same for the first extent slots.
PyAPI_FUNC(void) _PyValue_CheckFrameExtent(_PyInterpreterFrame *frame,
                                           int extent);
#endif

/* A refcount test only proves a close callback-free while holding the GIL. */
static inline bool
_PyFrame_ObjectMayReenter(PyObject *object)
{
    if (object == NULL) {
        return false;
    }
#ifdef Py_GIL_DISABLED
    return !_Py_IsImmortal(object);
#else
    return Py_REFCNT(object) == 1;
#endif
}

/* Release the slot at sp and leave it NULL, without draining queued
 * finalizers (for tp_dealloc / GC tp_clear paths where Python must not run).
 * An inline or immortal value is only NULLed, after one test; a NULL slot is
 * left as it is. */
static inline void
_PyFrame_ClearSlotNoDrain(PyValue *sp)
{
    PyValue ref = *sp;
    if (PyValue_IsNull(ref)) {
        return;
    }
    if (!PyValue_RefcountOnObject(ref)) {
        // an inline value or an immortal one: nothing to close
        *sp = PyValue_NULL;
        return;
    }
    // a move: cleared before the close, which queues finalizers without draining
    *sp = PyValue_NULL;
    PyValue_CLOSE(ref);
}

/* Release the slots [begin, end), from the top, without draining. */
static inline void
_PyFrame_ClearRangeNoDrain(PyValue *begin, PyValue *end)
{
    while (end > begin) {
        _PyFrame_ClearSlotNoDrain(--end);
    }
}

/* Non-draining variant of _PyFrame_ClearUpper() for tp_dealloc / GC tp_clear. */
extern void _PyFrame_ClearUpperNoDrain(PyValue *begin, PyValue *end);

/* Non-draining variant of _PyFrame_ClearSlots() for tp_dealloc / GC tp_clear. */
static inline void
_PyFrame_ClearSlotsNoDrain(_PyInterpreterFrame *frame, int n)
{
#ifdef Py_DEBUG
    _PyValue_CheckFrameExtent(frame, n);
#endif
    PyValue *locals = frame->slots;
    const _PyCodeExec *exec = _PyFrame_Exec(frame);
    assert(n >= (int)exec->nfixed);
    PyValue *consts = locals + exec->const_first;
    PyValue *discard = consts + exec->nconst;
    assert(discard == locals + _PyFrame_DiscardSlot(frame));
    if (locals + n > discard + 1) {
        _PyFrame_ClearUpperNoDrain(discard + 1, locals + n);
    }
    // The zeroing writes the discard slot for an odd count: close it first
    _PyFrame_ClearSlotNoDrain(discard);
    if (exec->nconst) {
        _PyFrame_ZeroConstSlots(consts, exec->nconst);
    }
    _PyFrame_ClearRangeNoDrain(locals, consts);
}

/* Release the slot at sp and leave it NULL, draining any finalizers queued
 * by deallocating the slot's owner.  An inline or immortal value is only
 * NULLed, after one test; a NULL slot is left as it is. */
static inline void
_PyFrame_ClearSlot(PyValue *sp)
{
    PyValue ref = *sp;
    if (PyValue_IsNull(ref)) {
        return;
    }
    if (!PyValue_RefcountOnObject(ref)) {
        // an inline value or an immortal one: nothing to close
        *sp = PyValue_NULL;
        return;
    }
    // a move: cleared before the close, which can run a finalizer
    *sp = PyValue_NULL;
    _PyValue_XCloseDraining(ref);
}

/* Release the slots [begin, end), from the top. */
static inline void
_PyFrame_ClearRange(PyValue *begin, PyValue *end)
{
    while (end > begin) {
        _PyFrame_ClearSlot(--end);
    }
}

/* The same for the slots above the discard slot: the free variables, which a
 * closure's frame owns, and any scratch.  Out of line, as most frames have
 * neither. */
extern void _PyFrame_ClearUpper(PyValue *begin, PyValue *end);

/* Release the first n slots of frame, from the top, so that a finalizer
 * that looks at the frame finds the slots that it has not reached yet intact
 * and the rest NULL.  The n cover the locals, which include the discard slot
 * and the free variables.
 * The slots of the frame by owner:
 *   [0, const_first)         arguments, locals, cells: owners;
 *   [const_first, +nconst)   the constants, which own nothing and which
 *                            nothing writes while the frame runs: NULLed
 *                            without a test;
 *   the discard slot, the free variables and the scratch above: owners. */
/* Same as _PyFrame_ClearSlots(), taking pre-captured layout fields so the
 * caller can safely drain finalizers (which may replace fn.__code__ and free
 * a departed frame's borrowed f_executable / _PyCodeExec) without reading
 * _PyFrame_Exec(frame) after any draining close. */
static inline void
_PyFrame_ClearSlotsWithLayout(_PyInterpreterFrame *frame, int n,
                              uint16_t const_first, uint16_t nconst)
{
    PyValue *locals = frame->slots;
    PyValue *consts = locals + const_first;
    PyValue *discard = consts + nconst;
    if (locals + n > discard + 1) {
        _PyFrame_ClearUpper(discard + 1, locals + n);
    }
    // The zeroing writes the discard slot for an odd count: close it first
    _PyFrame_ClearSlot(discard);
    if (nconst) {
        _PyFrame_ZeroConstSlots(consts, nconst);
    }
    _PyFrame_ClearRange(locals, consts);
}

static inline void
_PyFrame_ClearSlots(_PyInterpreterFrame *frame, int n)
{
#ifdef Py_DEBUG
    _PyValue_CheckFrameExtent(frame, n);
#endif
    const _PyCodeExec *exec = _PyFrame_Exec(frame);
    assert(n >= (int)exec->nfixed);
    uint16_t const_first = exec->const_first;
    uint16_t nconst = exec->nconst;
    assert(frame->slots + const_first + nconst == frame->slots + _PyFrame_DiscardSlot(frame));
    _PyFrame_ClearSlotsWithLayout(frame, n, const_first, nconst);
}

/* Retire the owners of an unlinked frame as upstream's
 * _PyFrame_ClearExceptCode() does: detach the frame object, then NULL and
 * close each of the first extent slots from the top, then close the locals
 * mapping and the function. The frame must not be current. A finalizer that
 * runs sees the slots not yet reached intact and the others NULL; whatever
 * the caller holds in C (a result) is an external reference. The caller
 * closes the code. */
PyAPI_FUNC(void) _PyFrame_ClearExceptCode(_PyInterpreterFrame *frame, int extent);

/* Retire a generator's frame and exception state, whose state is already
 * CLEARED: the frame as _PyFrame_ClearExceptCode() does for the first extent
 * slots (every slot, or for the return that leaves the scratch empty,
 * RETURN_VALUE_EMPTY, only the locals; or only the bindings, when the error
 * processor already drained the scratch), and the exception state.  The code
 * remains owned by the generator.  Whatever the caller holds in C (a result)
 * is an external reference. */
PyAPI_FUNC(void) _PyFrame_ClearGenerator(PyGenObject *gen, int extent);
/* Non-draining variant of _PyFrame_ClearGenerator() for non-reentrant
 * error/recursion-overflow cleanup paths (e.g. frame.EnterGenerator). */
PyAPI_FUNC(void) _PyFrame_ClearGeneratorNoDrain(PyGenObject *gen, int extent);

int
_PyFrame_Traverse(_PyInterpreterFrame *frame, visitproc visit, void *arg);

bool
_PyFrame_HasHiddenLocals(_PyInterpreterFrame *frame);

PyObject *
_PyFrame_GetLocals(_PyInterpreterFrame *frame);

/* The data stack is untyped memory in pointer-sized units, which the public
 * PyThreadState and _PyStackChunk declare as PyObject *: frames grow upward
 * as contiguous [header | slots[]] records from &chunk->data[0] up to
 * datastack_top, bounded by datastack_limit (the end of the chunk).  These
 * convert between its addresses and slot addresses; they are the only casts
 * between a PyValue * and another pointer type outside the value headers
 * (Tools/build/check_value_api.py, raw-bits). */
static inline PyValue *
_PyDataStack_Slots(PyObject **address)
{
    return (PyValue *)address;
}

static inline PyObject **
_PyDataStack_Address(PyValue *slots)
{
    return (PyObject **)slots;
}

static inline bool
_PyThreadState_HasStackSpace(PyThreadState *tstate, int size)
{
    assert(
        (tstate->datastack_top == NULL && tstate->datastack_limit == NULL)
        ||
        (tstate->datastack_top != NULL && tstate->datastack_limit != NULL)
    );
    // A thread without a stack has top == limit == NULL: no room, by one test.
    // Strict '<' preserves datastack_top < datastack_limit even for a 0-slot
    // frame (keeping its full sizeof(_PyInterpreterFrame) inside the chunk).
    return (size_t)size * sizeof(PyObject *) <
        (uintptr_t)tstate->datastack_limit - (uintptr_t)tstate->datastack_top;
}

#if (defined(__GNUC__) || defined(__clang__)) && SIZEOF_VOID_P == 8
typedef uint64_t _PyFrameZeroVec16
    __attribute__((__vector_size__(16), __aligned__(8), __may_alias__));
#endif

/* Zero slots[first..nslots-1] of a newly pushed frame.  Because frames share a
 * single-ended stack, a popped child's header words may sit where the next
 * frame's slots[] land; zeroing on push guarantees every slot that the caller
 * does not immediately overwrite starts NULL without tracking an initialized
 * high-water mark or touching datastack_chunk. */
static inline Py_ALWAYS_INLINE void
_PyFrame_ZeroSlotsFrom(PyValue *slots, int first, int nslots)
{
    assert(first >= 0 && first <= nslots);
    static_assert(sizeof(PyValue) == sizeof(uint64_t),
                  "_PyFrame_ZeroSlotsFrom assumes 8-byte zero PyValue_NULL");
    int n = nslots - first;
    if (n <= 0) {
        return;
    }
    PyValue *p = slots + first;
#if (defined(__GNUC__) || defined(__clang__)) && SIZEOF_VOID_P == 8
    const _PyFrameZeroVec16 zero = {0, 0};
    PyValue *end = slots + nslots;
    if (n >= 4) {
        PyValue *limit = end - 4;
        while (p < limit) {
            *(_PyFrameZeroVec16 *)p = zero;
            *(_PyFrameZeroVec16 *)(p + 2) = zero;
            /* Prevent GCC/Clang from turning the loop into a call to memset()
             * inside preserve_none tail-call handlers and JIT stencils,
             * without clobbering unrelated memory. */
            __asm__ volatile("" : "+m"(*(_PyFrameZeroVec16 *)p),
                                  "+m"(*(_PyFrameZeroVec16 *)(p + 2)));
            p += 4;
        }
        *(_PyFrameZeroVec16 *)(end - 4) = zero;
        *(_PyFrameZeroVec16 *)(end - 2) = zero;
        return;
    }
    if (n >= 2) {
        *(_PyFrameZeroVec16 *)p = zero;
        *(_PyFrameZeroVec16 *)(end - 2) = zero;
        return;
    }
    p[0] = PyValue_NULL;
#else
    for (int i = 0; i < n; i++) {
        p[i] = PyValue_NULL;
    }
#endif
}

/* Zero all nslots words of a newly pushed frame's slots[]. */
static inline Py_ALWAYS_INLINE void
_PyFrame_ZeroSlots(PyValue *slots, int nslots)
{
    _PyFrame_ZeroSlotsFrom(slots, 0, nslots);
}

/* Whether the current datastack chunk has room for a frame with nslots slots
 * (header plus slots).  Use this before _PyThreadState_PushFrameUnchecked(tstate, nslots)
 * so callers never manually combine slot counts with FRAME_SPECIALS_SIZE. */
static inline bool
_PyThreadState_HasFrameSpace(PyThreadState *tstate, int nslots)
{
    return _PyThreadState_HasStackSpace(tstate, nslots + FRAME_SPECIALS_SIZE);
}

/* Push a contiguous [header | slots[0..nslots-1]] frame onto the thread's
 * frame stack and zero slots[first..nslots-1].  The caller must immediately
 * write every slot in [0, first) before any possible error, GC, or exit.
 * Must be guarded by _PyThreadState_HasFrameSpace(tstate, nslots). */
static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyThreadState_PushFrameUncheckedFrom(PyThreadState *tstate, int nslots, int first)
{
    _PyInterpreterFrame *frame = (_PyInterpreterFrame *)tstate->datastack_top;
    tstate->datastack_top = _PyDataStack_Address(frame->slots + nslots);
    assert(tstate->datastack_top < tstate->datastack_limit);
    _PyFrame_ZeroSlotsFrom(frame->slots, first, nslots);
    return frame;
}

/* Push a contiguous [header | slots[0..nslots-1]] frame onto the thread's
 * frame stack and zero all its slots.  Must be guarded by
 * _PyThreadState_HasFrameSpace(tstate, nslots). */
PYJIT_EXTERN(_PyInterpreterFrame *)
_PyThreadState_PushFrameUnchecked(PyThreadState *tstate, int nslots);
static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyThreadState_PushFrameUnchecked_inline(PyThreadState *tstate, int nslots)
{
    return _PyThreadState_PushFrameUncheckedFrom(tstate, nslots, 0);
}
#define _PyThreadState_PushFrameUnchecked(...) _PyThreadState_PushFrameUnchecked_inline(__VA_ARGS__)

/* Push a frame of size words, a header and size - FRAME_SPECIALS_SIZE
 * slots, on a new chunk if there is no room.
 * Exported for external JIT support */
PyAPI_FUNC(_PyInterpreterFrame *)
_PyThreadState_PushFrame(PyThreadState *tstate, size_t size);

/* Pop frame, the first frame of the current chunk, and the chunk */
PyAPI_FUNC(void) _PyThreadState_PopChunk(PyThreadState *tstate, _PyInterpreterFrame *frame);

/* Pop frame, the last frame pushed, from the thread's frame stack */
static inline void
_PyThreadState_PopFrame(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    _PyStackChunk *chunk = tstate->datastack_chunk;
    assert(chunk);
    assert((PyObject **)frame >= &chunk->data[0]
           && (PyObject **)frame < tstate->datastack_top);
    assert(tstate->datastack_top < tstate->datastack_limit);
#ifndef NDEBUG
    /* The code owner may already be cleared. Check the departing slots. */
    for (PyValue *p = frame->slots;
         p < _PyDataStack_Slots(tstate->datastack_top); p++)
    {
        assert(PyValue_IsNull(*p));
    }
#endif
    // Only the frame that a chunk was allocated for sits at &chunk->data[0].
    // The root chunk stays, for the next frame.
    if ((PyObject **)frame == &chunk->data[0] && chunk->previous != NULL) {
        _PyThreadState_PopChunk(tstate, frame);
        return;
    }
    tstate->datastack_top = (PyObject **)frame;
}

/* Pushes a frame without checking for space, at the top of the value stack,
 * zeroing slots[first..nslots-1].  The caller must immediately write every
 * slot in [0, first) before any possible error, GC, or exit.
 * Must be guarded by _PyThreadState_HasStackSpace() / _PyThreadState_HasFrameSpace().
 * Consumes reference to func. */
static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyFrame_PushUncheckedFrom(PyThreadState *tstate, PyValue func,
                           _PyInterpreterFrame *previous, int first)
{
    CALL_STAT_INC(frames_pushed);
    /* The callers' guards have shown that func is a function. */
    PyFunctionObject *func_obj =
        (PyFunctionObject *)_PyValue_AsKnownObjectBorrowPointer(func);
    PyCodeObject *code = (PyCodeObject *)func_obj->func_code;
    _PyInterpreterFrame *new_frame = _PyThreadState_PushFrameUncheckedFrom(
        tstate, _PyFrame_NumSlotsForCodeObject(code), first);
    const _PyCodeExec *exec =
        (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec);
    assert(exec != NULL);
    assert(previous != NULL);
    _PyFrame_InitPushed(new_frame, previous, func, exec);
    return new_frame;
}

/* Pushes a frame without checking for space, at the top of the value stack:
 * the child of a call never shares the slots of its caller.  The frame is
 * unstarted (_PyFrame_InitPushed).
 * Must be guarded by _PyThreadState_HasStackSpace()
 * Consumes reference to func. */
static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyFrame_PushUnchecked(PyThreadState *tstate, PyValue func, _PyInterpreterFrame *previous)
{
    return _PyFrame_PushUncheckedFrom(tstate, func, previous, 0);
}

/* The header of a frame at its Start word that follows from its code: the
 * return fields, the constant image and the free variables (frame.InitImage).
 * The start of every tier writes it, as do materialization and the C entry,
 * after the push's part (_PyFrame_InitPushed).  The exec is the frame's
 * words'. */
PYJIT_EXTERN(void)
_PyRop_frame_InitImage(_PyInterpreterFrame *frame);
static inline Py_ALWAYS_INLINE void
_PyRop_frame_InitImage_inline(_PyInterpreterFrame *frame)
{
    // The exec precedes its words
    const _PyCodeExec *exec = (const _PyCodeExec *)frame->ir_words - 1;
    PyCodeObject *code = exec->code;
    // A __code__ assignment since the push left the frame owning its code
    assert(_PyFrame_OwnsCode(frame) ||
           code == (PyCodeObject *)_PyFrame_GetFunction(frame)->func_code);
    _PyFrame_InitImage(frame, code, exec);
    _PyFrame_CopyFreeVars(frame, code);
}
#define _PyRop_frame_InitImage(...) _PyRop_frame_InitImage_inline(__VA_ARGS__)

/* A frame of exec's code that C pushed under previous and enters past its
 * Start word (the C entry and the binders), whole: the push's part, the
 * locals (moved in) and the image.  Optimized code never reads a locals
 * namespace (exec() of a function's code may pass one), so its frame keeps
 * none, which its return's fixed retire relies on (_PyRop_RetireFixed).
 * The evaluator's entry compares its depth with the recursion limit
 * (IR_START_FRAME). */
static inline Py_ALWAYS_INLINE int
_PyFrame_InitEntry(_PyInterpreterFrame *frame, _PyInterpreterFrame *previous,
                   PyValue func, PyObject *locals, const _PyCodeExec *exec)
{
    if (locals != NULL && (exec->code->co_flags & CO_OPTIMIZED)) {
        Py_DECREF(locals);
        locals = NULL;
    }
    _PyFrame_InitPushed(frame, previous, func, exec);
    frame->instr_ptr = exec->words + _PyIR_StartWords(exec->words);
    _PyRop_frame_InitImage(frame);
    return _PyFrame_SetLocals(frame, locals);
}

/* Variant of _PyFrame_InitEntry for unpublished frames whose argument binding
 * or cleanup may execute arbitrary Python before the frame is linked onto
 * tstate->current_frame.  Taking a strong reference to exec->code up front
 * keeps both the code object and its execution image alive if __code__ is
 * replaced while the frame is invisible to _PyFrame_OwnCodeOfFunction(). */
static inline Py_ALWAYS_INLINE int
_PyFrame_InitEntryOwningCode(_PyInterpreterFrame *frame,
                             _PyInterpreterFrame *previous,
                             PyValue func, PyObject *locals,
                             const _PyCodeExec *exec)
{
    if (locals != NULL && (exec->code->co_flags & CO_OPTIMIZED)) {
        Py_DECREF(locals);
        locals = NULL;
    }
    _PyFrame_InitPushed(frame, previous, func, exec);
    Py_INCREF(exec->code);
    _PyFrame_SetOwnsCode(frame);
    frame->instr_ptr = exec->words + _PyIR_StartWords(exec->words);
    _PyRop_frame_InitImage(frame);
    return _PyFrame_SetLocals(frame, locals);
}

/* Push and build a frame of exec's code under prev, as the caller's push and
 * the start would, without polling, checking a limit or allocating: the
 * caller has proved the room (a trace's entry guards).  func, a function of
 * exec's code, is moved in.  The frame is at its Start word and not current:
 * the caller sets its instr_ptr and links it. */
static inline _PyInterpreterFrame *
_PyFrame_Materialize(PyThreadState *tstate, _PyInterpreterFrame *prev,
                     PyValue func, const _PyCodeExec *exec)
{
    CALL_STAT_INC(frames_pushed);
    int nslots = _PyFrame_NumSlotsForCodeObject(exec->code);
    int first = (exec->const_first == 0 && exec->nconst > 0)
        ? ((int)exec->nconst + 1) & ~1
        : 0;
    assert(first <= nslots);
    _PyInterpreterFrame *frame = _PyThreadState_PushFrameUncheckedFrom(
        tstate, nslots, first);
    _PyFrame_InitPushed(frame, prev, func, exec);
    _PyRop_frame_InitImage(frame);
    if ((exec->code->co_flags & CO_VARKEYWORDS) &&
        exec->code->_co_ir != NULL &&
        (exec->code->_co_ir->flags & _PyIR_CODE_VIRTUAL_KWARGS))
    {
        _PyFrame_SetPendingKwargs(frame);
    }
    return frame;
}

/* frame.Materialize (lib/thread.rop): the frame of a trace's virtual level,
 * of code's executing copy (the trace holds the code) */
PYJIT_EXTERN(_PyInterpreterFrame *)
_PyRop_frame_Materialize(PyThreadState *tstate, _PyInterpreterFrame *prev,
                         PyValue func, const PyCodeObject *code);
static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyRop_frame_Materialize_inline(PyThreadState *tstate, _PyInterpreterFrame *prev,
                                PyValue func, const PyCodeObject *code)
{
    return _PyFrame_Materialize(tstate, prev, func,
                                (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec));
}
#define _PyRop_frame_Materialize(...) _PyRop_frame_Materialize_inline(__VA_ARGS__)

/* Move n values from the caller's argument window to the first slots of
 * child, a frame that _PyFrame_PushUnchecked pushed at the top of the value
 * stack, for a thread or a heap-owned caller alike. Each home is left NULL,
 * the empty-home authority: the child owns the values. */
static inline Py_ALWAYS_INLINE void
_PyFrame_MoveArgs(_PyInterpreterFrame *child, PyValue *args, int n)
{
    PyValue *base = child->slots;
    for (int i = 0; i < n; i++) {
        base[i] = args[i];
        args[i] = PyValue_NULL;
    }
}

/* Materialize any deferred StopAsyncIteration handoff armed by
 * _PyEval_MarkAsyncGenExhausted() into a real exception on tstate before
 * code that may run finalizers or take a trace error exit. */
extern void _PyEval_MaterializeAsyncGenFastStop(PyThreadState *tstate);

#ifdef __cplusplus
}
#endif
#endif  // !Py_INTERNAL_INTERP_FRAME_H
