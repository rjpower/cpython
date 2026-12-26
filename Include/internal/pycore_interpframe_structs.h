/* Structures used by pycore_debug_offsets.h.
 *
 * See InternalDocs/frames.md for an explanation of the frame stack
 * including explanation of the PyFrameObject and _PyInterpreterFrame
 * structs.
 */

#ifndef Py_INTERNAL_INTERP_FRAME_STRUCTS_H
#define Py_INTERNAL_INTERP_FRAME_STRUCTS_H

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stddef.h>               // offsetof()
#include "pycore_structs.h"       // PyValue
#include "pycore_typedefs.h"      // _PyInterpreterFrame

#ifdef __cplusplus
extern "C" {
#endif

/* _PyInterpreterFrame.flags bits */
#define _PyFRAME_F_COLD           (1u << 0)
#define _PyFRAME_F_OWNS_CODE      (1u << 1)
#define _PyFRAME_F_PENDING_KWARGS (1u << 2)
#define _PyFRAME_F_DISTURBED      (1u << 3)
#ifdef Py_DEBUG
#define _PyFRAME_F_LLTRACE        (1u << 4)
#define _PyFRAME_F_LLTRACE_FULL   (1u << 5)
#endif
#define _PyFRAME_F_BORROWED_FUNC  (1u << 6)

enum _frameowner {
    FRAME_OWNED_BY_THREAD = 0,
    FRAME_OWNED_BY_GENERATOR = 1,
    FRAME_OWNED_BY_FRAME_OBJECT = 2,
    FRAME_OWNED_BY_INTERPRETER = 3,
};

struct _PyInterpreterFrame {
    /* The executing code, or NULL for an interpreter sentinel.  A thread
     * frame borrows it from f_funcobj unless owns_code is set; a generator's
     * or a frame object's frame owns it. */
    PyCodeObject *f_executable;
    struct _PyInterpreterFrame *previous;
    /* Strong reference, NULL for interpreter entry and trampoline frames.
     * Globals and builtins are read through f_funcobj. */
    PyFunctionObject *f_funcobj;
    /* Strong reference, may be NULL. Only valid if not on C stack.
     * For non-optimized frames with a locals mapping, f_locals lives on the
     * frame object (with _PyFRAME_F_COLD set). */
    PyFrameObject *frame_obj;
    _PyInstr *instr_ptr; /* Instruction currently executing (or about to begin) */
    /* Word 0 of the executing copy that instr_ptr points into: the base of
     * jump targets and, at fixed negative offsets, of feedback entries
     * (_PyIR_FbEntry()). */
    _PyInstr *ir_words;
    /* Real executable continuation while this frame awaits a child result. */
    _PyInstr *return_pc;
    /* The Python frames on the thread's chain up to this one: previous's
     * depth + 1, and an entry frame repeats its previous's.  Its push (or
     * the link of a generator's frame) writes it; the start compares it with
     * the recursion limit (tstate->py_recursion_limit) */
    int32_t depth;
#ifdef Py_GIL_DISABLED
    /* Index of thread-local bytecode containing instr_ptr. */
    int32_t tlbc_index;
#endif
    /* The slot that receives the value when control comes back to this
     * frame: the dst of the call it is making, or for a suspended
     * generator the slot of the value it yielded, where the value sent in
     * goes. */
    uint16_t return_slot;
    char owner;
    /* Packed frame flags:
     * _PyFRAME_F_COLD: rare retirement (frame object or owns_code), tested
     * alone on plain return (_PyRop_FrameUnobserved).
     * _PyFRAME_F_OWNS_CODE: thread frame owns a reference to f_executable
     * (set by func_set_code while running).
     * _PyFRAME_F_PENDING_KWARGS: virtual empty **kwargs dict pending in
     * _PyFrame_PendingKwargsSlot(f).
     * _PyFRAME_F_DISTURBED: a write through frame-locals proxy modified a
     * home while waiting on an operation (set atomically).
     * _PyFRAME_F_LLTRACE / _PyFRAME_F_LLTRACE_FULL (Py_DEBUG): lltrace active. */
    uint8_t flags;
    /* Slot 0: co_nlocalsplus locals, cells and free variables, then
     * co_stacksize temporaries.  Every slot holds a value or NULL; a
     * temporary that no instruction has written or that an instruction
     * consumed is NULL.  The slots follow the header inline for every frame
     * owner (thread stack, generator, frame object, and entry frame). */
    PyValue slots[1];
};

#if SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
static_assert(offsetof(_PyInterpreterFrame, slots) == 64,
              "the frame header must keep its fixed size");
#endif


struct PyAsyncGenASend;

/* _PyGenObject_HEAD defines the initial segment of generator
   and coroutine objects. */
#define _PyGenObject_HEAD(prefix)                                           \
    PyObject_HEAD                                                           \
    /* List of weak reference. */                                           \
    PyObject *prefix##_weakreflist;                                         \
    /* Name of the generator. */                                            \
    PyObject *prefix##_name;                                                \
    /* Qualified name of the generator. */                                  \
    PyObject *prefix##_qualname;                                            \
    _PyErr_StackItem prefix##_exc_state;                                    \
    PyObject *prefix##_origin_or_finalizer;                                 \
    /* Borrowed PyAsyncGenASend currently driving this async generator via  \
     * in-evaluator Send.AsyncGen; non-NULL only while executing and        \
     * cleared on suspend, return, or error unwind before frame release. */ \
    struct PyAsyncGenASend *prefix##_async_step;                            \
    int8_t prefix##_hooks_inited;                                           \
    int8_t prefix##_closed;                                                 \
    int8_t prefix##_running_async;                                          \
    /* The frame */                                                         \
    int8_t prefix##_frame_state;                                            \
    /* A generator or coroutine that nothing has made more than the object   \
     * its call creates: its names are those of its code, it has no origin   \
     * and it is not an async generator.  Once its frame is retired and no   \
     * one else refers to it, it can be freed without running code.  Set     \
     * when it is created and cleared where one of these is given. */        \
    int8_t prefix##_plain;                                                  \
    /* Set to 1 while _PyGen_DrainToList pins this generator as a delegating \
     * root (distinct from ag_running_async so async generators awaiting a  \
     * JIT-compiled @types.coroutine never alias the drain-pinned flag). */ \
    int8_t prefix##_drain_pinned;                                           \
    /* Set to 1 on an async generator when unelided INTRINSIC_ASYNC_GEN_WRAP \
     * wrapped the pending yielded value, so async_gen_unwrap_send only     \
     * unwraps runtime-produced wrappers and preserves user-yielded         \
     * async_generator_wrapped_value objects verbatim. */                   \
    int8_t prefix##_yield_wrapped;                                          \
    _PyInterpreterFrame prefix##_iframe;                                    \

struct _PyGenObject {
    /* The gi_ prefix is intended to remind of generator-iterator. */
    _PyGenObject_HEAD(gi)
};

struct _PyCoroObject {
    _PyGenObject_HEAD(cr)
};

struct _PyAsyncGenObject {
    _PyGenObject_HEAD(ag)
};

#undef _PyGenObject_HEAD


#ifdef __cplusplus
}
#endif
#endif  // !Py_INTERNAL_INTERP_FRAME_STRUCTS_H
