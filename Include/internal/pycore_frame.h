/* See InternalDocs/frames.md for an explanation of the frame stack
 * including explanation of the PyFrameObject and _PyInterpreterFrame
 * structs. */

#ifndef Py_INTERNAL_FRAME_H
#define Py_INTERNAL_FRAME_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_typedefs.h"      // _PyInterpreterFrame
#include "pycore_ir.h"            // _PyIRHomeView


struct _frame {
    PyObject_HEAD
    PyFrameObject *f_back;      /* previous frame, or NULL */
    _PyInterpreterFrame *f_frame; /* points to the frame data */
    PyObject *f_trace;          /* Trace function */
    int f_lineno;               /* Current line number. Only valid if non-zero */
    int f_source_event;         /* source-only observer cursor, -1 otherwise */
    int f_source_event_error;   /* explicit callback exception recipe, -1 otherwise */
    /* Observed edge already processed before this real LINE landing. */
    int f_line_next;            /* compact landing offset, -1 if inactive */
    int f_line_previous;        /* preceding source line, including unknown -1 */
    uint64_t f_lineno_generation; /* successful debugger redirect commits */
    uint64_t f_lineno_unwind_generation; /* commits that unwound except/temp/saved-local state */
    int f_lineno_min_unwound_slot; /* cumulative lowest unwound slot in active observer scope, INT_MAX if none, -1 if except/local */
    int f_lineno_redirect_bc;   /* bytecode unit of elided redirect target when f_line_next >= 0, else -1 */
    uint64_t f_line_epoch;      /* monitoring configuration at publication */
    char f_trace_lines;         /* Emit per-line trace events? */
    char f_trace_opcodes;       /* Emit per-opcode trace events? */
    PyObject *f_locals;         /* Strong reference to locals mapping for non-optimized frames, may be NULL */
    PyObject *f_extra_locals;   /* Dict for locals set by users using f_locals, could be NULL */
    /* This is purely for backwards compatibility for PyEval_GetLocals.
       PyEval_GetLocals requires a borrowed reference so the actual reference
       is stored here */
    PyObject *f_locals_cache;
    /* The parked owners: the old values of homes that a write through
     * f_locals replaced while the frame waited on an operation, or NULL.
     * The operation in flight may still read them.  Private to the frame
     * object (the collector visits each owner); closed at the frame's next
     * poll or when it retires. */
    struct _PyFrameParked *f_parked;
    PyObject *f_weakreflist;    /* List of weak references */
    /* The frame data, if this frame object owns the frame */
    PyObject *_f_frame_data[1];
};

// Exported for external JIT support
PyAPI_FUNC(PyFrameObject *) _PyFrame_New_NoTrack(PyCodeObject *code);

/* A frame object's parked owners: an array of strong references, grown
 * under the frame object's critical section (pyjit/design/jit.md, section
 * 2.6). */
typedef struct _PyFrameParked {
    Py_ssize_t length;
    Py_ssize_t size;
    PyObject *items[1];
} _PyFrameParked;

/* Detach the parked owners of f, or NULL.  Nothing parked before can be read
 * once the frame retires, or polls: a poll is between the frame's words. */
extern _PyFrameParked *_PyFrame_TakeParked(PyFrameObject *f);

/* Close the owners of a detached array and free it (NULL is a no-op) */
extern void _PyFrame_CloseParked(_PyFrameParked *parked);

/* The poll's part (_Py_HandlePending()): close the parked owners of the
 * thread's current frame, which has no operation in flight there */
extern void _PyFrame_ClosePolledParked(PyThreadState *tstate);


/* other API */

typedef enum _framestate {
    FRAME_CREATED = 0,
    FRAME_SUSPENDED = 1,
    FRAME_SUSPENDED_YIELD_FROM = 2,
    FRAME_SUSPENDED_YIELD_FROM_LOCKED = 3,
    FRAME_EXECUTING = 4,
    FRAME_CLEARED = 5
} PyFrameState;

#define FRAME_STATE_SUSPENDED(S) ((S) >= FRAME_SUSPENDED && (S) <= FRAME_SUSPENDED_YIELD_FROM_LOCKED)
#define FRAME_STATE_FINISHED(S) ((S) == FRAME_CLEARED)

/* The frame states below it can be claimed: created or suspended, and
 * free-threaded, not locked by a thread that reads the delegation (the
 * constant obj.GenClaimBound, which the trace templates read too) */
#ifdef Py_GIL_DISABLED
#  define _PyGen_CLAIM_BOUND FRAME_SUSPENDED_YIELD_FROM_LOCKED
#else
#  define _PyGen_CLAIM_BOUND FRAME_EXECUTING
#endif
#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_FRAME_H */
