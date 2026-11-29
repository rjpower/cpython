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
#include "pycore_ir_exception.h"  // _PyIRExceptionEntry
#include "pycore_ir_observer.h"   // _PyIRObserverSpec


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
    uint64_t f_line_epoch;      /* monitoring configuration at publication */
    char f_trace_lines;         /* Emit per-line trace events? */
    char f_trace_opcodes;       /* Emit per-opcode trace events? */
    PyObject *f_extra_locals;   /* Dict for locals set by users using f_locals, could be NULL */
    /* This is purely for backwards compatibility for PyEval_GetLocals.
       PyEval_GetLocals requires a borrowed reference so the actual reference
       is stored here */
    PyObject *f_locals_cache;
    /* A tuple containing strong references to fast locals that were overwritten
     * via f_locals. Borrowed references to these locals may exist in frames
     * closer to the top of the stack. The references in this tuple act as
     * "support" for the borrowed references, ensuring that they remain valid.
     */
    PyObject *f_overwritten_fast_locals;
    PyObject *f_weakreflist;    /* List of weak references */
    /* The frame data, if this frame object owns the frame */
    PyObject *_f_frame_data[1];
};

// Exported for external JIT support
PyAPI_FUNC(PyFrameObject *) _PyFrame_New_NoTrack(PyCodeObject *code);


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

/* The register-IR analysis behind a debugger jump (Objects/frame_jump.c).
 * frame_lineno_set_impl calls it to prove a target line reachable, plan the
 * homes to preserve or restore, and bind the stopped state's origin rows. */

typedef struct {
    int from, to, next, reverse_next, floor;
    /* -1 is a pre-operation error; 0/1 is a committed normal outcome. */
    int phase;
    int recipe;     // an exceptional edge's ingress recipe, or 0
} _PyFrameJumpEdge;

typedef struct {
    int n, nl, nt;
    size_t stride;
    unsigned char *safe;
    uint64_t *required;
    uint64_t *null_states, *value_required, *null_required;
    _PyIRExceptionEntry *handlers;
    int *context, *origins, *parents;
    int *save_tops, *save_parents, *save_columns;
    unsigned char *save_acyclic;
    int nsave_columns;
    int *edge_heads, *reverse_heads, nedges;
    _PyFrameJumpEdge *edges;
    int *source_heads, *source_next;
    _PyIRRecoveryEvent *source_events;
    uint32_t nsource;
    int *stopped_row;
} _PyFrameJumpAnalysis;

typedef struct {
    int local, home;
} _PyFrameJumpRestore;

typedef struct {
    uint64_t *preserve;
    size_t stride;
    _PyFrameJumpRestore *restores;
    int nrestores;
} _PyFrameJumpPlan;

typedef struct {
    enum {
        _PY_FRAME_JUMP_OTHER,
        _PY_FRAME_JUMP_PRE_WORD,
        _PY_FRAME_JUMP_COMMITTED_NEUTRAL,
        _PY_FRAME_JUMP_COMMITTED,
    } kind;
    int pc;
    /* PRE/neutral views borrow exact site rows. Other committed views bind
     * request-owned transferred rows, never the merged destination rows. */
    int context;
    const int *save_tops, *origins;
    _PyIRObserverSpec scope;
} _PyFrameJumpStoppedState;

extern int _PyFrameJump_Analyze(_PyInterpreterFrame *frame, bool path_null,
                                _PyFrameJumpAnalysis *analysis);
extern void _PyFrameJump_AnalysisClear(_PyFrameJumpAnalysis *analysis);
extern _PyFrameJumpStoppedState _PyFrameJump_StoppedState(
    PyFrameObject *self, int current, int what_event,
    _PyInterpreterFrame *observed);
extern int _PyFrameJump_BindStoppedState(PyFrameObject *self,
                                         _PyFrameJumpAnalysis *analysis,
                                         _PyFrameJumpStoppedState *phase);
extern int _PyFrameJump_ContextNormal(PyCodeObject *code, int pc, int taken,
                                      _PyFrameJumpAnalysis *analysis,
                                      int context, int *save_tops,
                                      int *origins);
extern int _PyFrameJump_Plan(_PyInterpreterFrame *frame, int current,
                             int target, _PyFrameJumpAnalysis *analysis,
                             _PyFrameJumpStoppedState phase,
                             _PyFrameJumpPlan *plan);
extern void _PyFrameJump_PlanClear(_PyFrameJumpPlan *plan);
extern bool _PyFrameJump_PlanHas(const _PyFrameJumpPlan *plan, int relative);
extern bool _PyFrameJump_PlanRestoresLocal(const _PyFrameJumpPlan *plan,
                                           int local);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_FRAME_H */
