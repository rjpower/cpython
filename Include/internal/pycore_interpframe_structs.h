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

#include "pycore_structs.h"       // PyValue
#include "pycore_typedefs.h"      // _PyInterpreterFrame

#ifdef __cplusplus
extern "C" {
#endif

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
    /* Slot 0: co_nlocalsplus locals, cells and free variables, then
     * co_stacksize temporaries.  Every slot holds a value or NULL; a
     * temporary that no instruction has written or that an instruction
     * consumed is NULL.  The slots of a frame on the frame stack are on the
     * thread's value stack; a generator and a frame object keep them in
     * owned_slots. */
    PyValue *base;
    /* Strong reference, NULL for interpreter entry and trampoline frames. */
    PyFunctionObject *f_funcobj;
    /* Borrowed from f_funcobj, which the caller writes too; the builtins
     * are read through f_funcobj (_PyFrame_GetBuiltins()) */
    PyObject *f_globals; /* Borrowed reference. Only valid if not on C stack */
    PyObject *f_locals; /* Strong reference, may be NULL. Only valid if not on C stack */
    PyFrameObject *frame_obj; /* Strong reference, may be NULL. Only valid if not on C stack */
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
    /* Virtual empty **kwargs local, or IR_NO_DST when no binding is pending. */
    uint16_t pending_kwargs;
    char owner;
    uint8_t visited:1;
    uint8_t external:1; /* Set when the frame was pushed by something other than the VM */
    /* A thread frame's rare retirement: it has a frame object or owns its
     * code.  The plain return tests this bit alone (_PyRop_FrameUnobserved) */
    uint8_t cold:1;
    /* A thread frame that counts f_executable: assigning __code__ to its
     * function while it ran (func_set_code) */
    uint8_t owns_code:1;
    /* Set when a write through the frame-locals proxy changes a home while
     * the frame waits on an operation (its old owner is parked on the frame
     * object).  The interpreter never reads it; compiled code that keeps
     * homes in registers across a call tests it after the call, and clears
     * it when it rereads the homes.  Another thread sets it, so it has a
     * byte of its own and is accessed atomically once the frame is
     * visible to others. */
    uint8_t disturbed;
#ifdef Py_DEBUG
    uint8_t lltrace:5;
#endif
    /* The slots of a frame that owns them, which base then points to */
    PyValue owned_slots[1];
};

#if SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
static_assert(offsetof(_PyInterpreterFrame, owned_slots) == 96,
              "the frame header must keep its fixed size");
#endif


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
