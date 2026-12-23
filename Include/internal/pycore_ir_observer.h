/*
 * Synchronous IR observer phase, 4-coordinate bytecode location (_PyIRBcLoc),
 * observer site (_PyIRObserverSite / _PyIRObserverSpec), unified error
 * attribution (_PyObserverErrorSite), and branch-redirect contracts connecting
 * the observing evaluator, sys.monitoring, frame jumps, and trace recording.
 *
 * Borrowed observer sites retain the provider's intent snapshot across all
 * tools invoked for a single event. Observer dispatch lives in the evaluator
 * runtime and Python/instrumentation.c.
 */

#ifndef Py_INTERNAL_IR_OBSERVER_H
#define Py_INTERNAL_IR_OBSERVER_H
#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stdint.h>

#include "pycore_structs.h"
#include "pycore_typedefs.h"

typedef enum {
    _PY_IR_OBSERVER_UNSUPPORTED,
    _PY_IR_OBSERVER_PRE_WORD,
    _PY_IR_OBSERVER_POST_COMMITTED,
    _PY_IR_OBSERVER_SOURCE_POST,
    _PY_IR_OBSERVER_STEP_READY,
    _PY_IR_OBSERVER_YIELD_READY,  /* CAPTURED: operand snapshotted, homes intact */
} _PyIRObserverPhase;

typedef enum {
    _PY_IR_OBSERVER_HOMES_PRE,      /* incoming homes untouched */
    _PY_IR_OBSERVER_HOMES_POST,     /* target homes already published */
    _PY_IR_OBSERVER_HOMES_DEFERRED, /* edge decided, outputs/retirements pending */
} _PyIRObserverHomes;

/* Validity mask for _PyIRBcLoc fields; zero-initialization leaves all unset. */
#define _PY_IR_LOC_EVENT   0x01u
#define _PY_IR_LOC_HANDLER 0x02u
#define _PY_IR_LOC_TB      0x04u
#define _PY_IR_LOC_ANCHOR  0x08u

/* Four orthogonal bytecode coordinates (co_code code-unit offsets). */
typedef struct {
    int32_t event_bc;   /* offset tools see; RAISE / PY_UNWIND report on error */
    int32_t handler_bc; /* exception-table lookup target if callback raises */
    int32_t tb_bc;      /* traceback / f_lineno coordinate during & after raise */
    int32_t anchor_bc;  /* mark_stacks start for frame.f_lineno jump */
    uint8_t flags;      /* _PY_IR_LOC_* validity bits */
} _PyIRBcLoc;

#define _PyIR_NO_BC_LOC ((_PyIRBcLoc){-1, -1, -1, -1, 0})

static inline int
_PyIRBcLoc_HasEvent(const _PyIRBcLoc *loc)
{
    return (loc->flags & _PY_IR_LOC_EVENT) != 0 && loc->event_bc >= 0;
}

static inline int
_PyIRBcLoc_HasAnchor(const _PyIRBcLoc *loc)
{
    return (loc->flags & _PY_IR_LOC_ANCHOR) != 0 && loc->anchor_bc >= 0;
}

/* Borrowed coordinates of one synchronous callback. The provider's intent
 * snapshot is retained across all tools receiving the same event. */
typedef struct {
    _PyInterpreterFrame *frame;
    _PyInstr *site;
    _PyInstr *next;
    uint64_t generation;
    int event;
    _PyIRObserverPhase phase;
    _PyIRObserverHomes homes;
    int edge;
    uint32_t source_record;
    _PyIRBcLoc loc;
} _PyIRObserverSite;

typedef _PyIRObserverSite _PyIRObserverSpec;

/* Unified error-attribution record stored on _PyEvalActivation when a
 * synchronous observer callback raises. Separates handler lookup,
 * RAISE/PY_UNWIND reporting coordinate, and traceback location. */
typedef struct {
    _PyInterpreterFrame *frame;
    _PyIRBcLoc loc;
    int exc_slot;
    int handler;
    int recipe;
    uint8_t handled;
    uint8_t lasti;
} _PyObserverErrorSite;

#define _PyIR_EMPTY_OBSERVER_ERROR \
    ((_PyObserverErrorSite){.frame = NULL, .loc = _PyIR_NO_BC_LOC})

typedef struct {
    struct _PyEvalActivation *activation;
    const _PyIRObserverSite *previous;
} _PyIRObserverScope;

void _PyEval_EnterObserverContext(PyThreadState *, const _PyIRObserverSite *,
                                  _PyIRObserverScope *);
void _PyEval_LeaveObserverContext(PyThreadState *, _PyIRObserverScope *);
int _PyEval_GetObserverContext(PyThreadState *, _PyInterpreterFrame *, int,
                               _PyIRObserverSite *);
void _PyEval_RecordObserverError(PyThreadState *, const _PyObserverErrorSite *);
void _PyEval_InvalidateSourceErrors(PyThreadState *, _PyInterpreterFrame *);

typedef struct {
    int status;  /* -1 error, 0 unchanged, 1 committed redirect */
    _PyInstr *next;
} _PyIRObserverResult;

_PyIRObserverResult _PyIR_ObserveCommittedBranch(
    PyThreadState *, _PyInterpreterFrame *, _PyInstr *site,
    _PyInstr *reported_source, _PyInstr *next, int event, int edge);

#endif /* !Py_INTERNAL_IR_OBSERVER_H */
