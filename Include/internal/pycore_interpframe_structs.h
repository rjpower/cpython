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

/* A continuation's receiving action, independent of value representation. */
typedef enum {
    _PyIR_RETURN_INVALID = 0,
    _PyIR_RETURN_SCRATCH = 1,
    _PyIR_RETURN_LOCAL = 2,
    _PyIR_RETURN_DISCARD = 3,
    _PyIR_RETURN_EXTERNAL = 4,
} _PyIRReturnAction;

#define _PyIR_RETURN_HOME_MASK UINT16_C(0x0fff)
#define _PyIR_RETURN_INVALID_RECIPIENT UINT16_C(0)
#define _PyIR_RETURN_DISCARD_RECIPIENT UINT16_C(0x3fff)

static inline _PyIRReturnAction
_PyFrame_RecipientAction(uint16_t recipient)
{
    return (_PyIRReturnAction)(recipient >> 12);
}

static inline int
_PyFrame_RecipientHome(uint16_t recipient)
{
    return recipient & _PyIR_RETURN_HOME_MASK;
}

static inline int
_PyFrame_RecipientIsDiscard(uint16_t recipient)
{
    return recipient == _PyIR_RETURN_DISCARD_RECIPIENT;
}

/* Cold local/remote readers validate the encoding before deriving an address. */
static inline int
_PyFrame_RecipientMatchesLayout(uint16_t recipient, int nlocals, int nslots)
{
    if (nlocals < 0 || nslots < nlocals || nslots > _PyIR_RETURN_HOME_MASK) {
        return 0;
    }
    if (_PyFrame_RecipientIsDiscard(recipient)) {
        return 1;
    }
    int home = _PyFrame_RecipientHome(recipient);
    if (home >= nslots || home == _PyIR_RETURN_HOME_MASK)
    {
        return 0;
    }
    switch (_PyFrame_RecipientAction(recipient)) {
        case _PyIR_RETURN_SCRATCH:
            return home >= nlocals;
        case _PyIR_RETURN_LOCAL:
            return home < nlocals;
        default:
            return 0;
    }
}

static inline uint16_t
_PyFrame_EncodeRecipient(_PyIRReturnAction action, int home)
{
    assert(action == _PyIR_RETURN_SCRATCH || action == _PyIR_RETURN_LOCAL ||
           action == _PyIR_RETURN_EXTERNAL);
    assert(home >= 0 && home < _PyIR_RETURN_HOME_MASK);
    return (uint16_t)((action << 12) | home);
}

struct _PyInterpreterFrame {
    /* Strong executing-code reference, or NULL for an interpreter sentinel. */
    PyCodeObject *f_executable;
    struct _PyInterpreterFrame *previous;
    /* Slot 0: co_nlocalsplus locals, cells and free variables, then
     * co_stacksize temporaries.  Every slot holds a value or NULL; a
     * temporary that no instruction has written or that an instruction
     * consumed is NULL.  The slots of a frame on the frame stack are on the
     * thread's value stack; a generator and a frame object keep them in
     * owned_slots. */
    PyValue *base;
    /* For a frame on the frame stack, the top of the value stack before it
     * was pushed, which popping it restores */
    PyValue *saved_top;
    /* Strong reference, NULL for interpreter entry and trampoline frames. */
    PyFunctionObject *f_funcobj;
    PyObject *f_globals; /* Borrowed reference. Only valid if not on C stack */
    PyObject *f_builtins; /* Borrowed reference. Only valid if not on C stack */
    PyObject *f_locals; /* Strong reference, may be NULL. Only valid if not on C stack */
    PyFrameObject *frame_obj; /* Strong reference, may be NULL. Only valid if not on C stack */
    _PyInstr *instr_ptr; /* Instruction currently executing (or about to begin) */
    /* Word 0 and feedback entry 0 of the IR block that instr_ptr points
     * into: the bases of jump targets and feedback indices. */
    _PyInstr *ir_words;
    char *ir_feedback;
    /* Real executable continuation while this frame awaits a child result. */
    _PyInstr *return_pc;
#ifdef Py_GIL_DISABLED
    /* Index of thread-local bytecode containing instr_ptr. */
    int32_t tlbc_index;
#endif
    /* Receiving action and home for a child result or resumed generator
     * input. INVALID until a checked producer arms the continuation. */
    uint16_t return_recipient;
    /* Virtual empty **kwargs local, or IR_NO_DST when no binding is pending. */
    uint16_t pending_kwargs;
    char owner;
    uint8_t visited:1;
    uint8_t external:1; /* Set when the frame was pushed by something other than the VM */
    uint8_t pending_redirect:1; /* Commit a debugger continuation after child retirement */
#ifdef Py_DEBUG
    uint8_t lltrace:5;
#endif
    /* Last reached publication, with phase ID/validity and shadow status.
     * Only a collector/suspended-state protocol establishes its validity. */
    uint16_t phase_state;
    /* The slots of a frame that owns them, which base then points to */
    PyValue owned_slots[1];
};

#if SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
static_assert(offsetof(_PyInterpreterFrame, phase_state) == 110,
              "phase publication must fit the existing frame padding");
static_assert(offsetof(_PyInterpreterFrame, owned_slots) == 112,
              "phase publication must preserve the fixed frame header");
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
