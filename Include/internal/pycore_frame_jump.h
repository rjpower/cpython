/* The register-IR analysis behind a debugger jump (Objects/frame_jump.c),
 * used by frame_lineno_set_impl in Objects/frameobject.c. */

#ifndef Py_INTERNAL_FRAME_JUMP_H
#define Py_INTERNAL_FRAME_JUMP_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_frame.h"         // PyFrameObject
#include "pycore_ir_exception.h"  // _PyIRExceptionEntry
#include "pycore_ir_observer.h"   // _PyIRObserverSpec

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
    const int *origins;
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
enum {
    _PY_FRAME_JUMP_CONTEXT_ERROR = -3,
};

extern int _PyFrameJump_ContextNormal(PyCodeObject *code, int pc, int taken,
                                      _PyFrameJumpAnalysis *analysis,
                                      int context, int *origins);
extern bool _PyFrameJump_ScopeEdgeMatches(const _PyCodeIR *ir,
                                          int from, int to);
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
#endif /* !Py_INTERNAL_FRAME_JUMP_H */
