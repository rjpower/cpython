/* Private header shared exclusively among Python/trace_manager.c,
 * Python/trace_tree.c, and Python/trace_telemetry.c. */
#ifndef Py_TRACE_MANAGER_INTERNAL_H
#define Py_TRACE_MANAGER_INTERNAL_H

#include "Python.h"
#include "pycore_interp.h"          // PyInterpreterState
#include "pycore_trace.h"           // _PyTraceManager, _PyTrace, _PyTraceEntry

#include <assert.h>
#include <limits.h>
#include <stdio.h>

/* Read -X jit_perf_map / PYTHON_JIT_PERF_MAP / -X perf from config
 * (Python/trace_telemetry.c). */
extern int _PyTrace_ReadPerfMapEnabled(const PyConfig *config);

#ifdef _PY_JIT_SUPPORTED

/* Per-cause abort rule in default mode (Python/trace_manager.c). */
typedef struct {
    uint8_t at_first;               // the first abort blacklists
    uint8_t streak;                 // consecutive aborts of this cause that blacklist (0: none)
} _PyTraceAbortRule;

extern const _PyTraceAbortRule _PyTrace_AbortRules[_PyTrace_STATUS_COUNT];

static inline _PyTraceManager *
_PyTrace_ManagerOf(PyInterpreterState *interp)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    assert(mgr != NULL);
    return mgr;
}

static inline void
_PyTrace_Arm(_PyTraceEntry *entry, int32_t count)
{
    if (entry->site.slot != NULL) {
        entry->site.slot->count = count;
    }
}

static inline int32_t
_PyTrace_ArmedCount(const _PyTraceEntry *entry)
{
    switch ((_PyTraceState)entry->state) {
        case _PyTRACE_COUNTING:
            return entry->threshold;
        case _PyTRACE_RECORDING:
        case _PyTRACE_COMPILED:
        case _PyTRACE_BLACKLISTED:
            return INT32_MAX;
    }
    Py_UNREACHABLE();
}

/* The warm-up of a retired or evicted loop's next recording: twice its last. */
static inline int32_t
_PyTrace_BackedOff(int32_t threshold)
{
    return threshold > INT32_MAX / 4 ? INT32_MAX / 2 : 2 * threshold;
}

static inline int
_PyTrace_CodeBudgetExceeded(const _PyTraceManager *mgr)
{
    return (mgr->mode == _PyTRACE_ON || mgr->code_budget_explicit) &&
           mgr->trace_code_bytes >= mgr->code_budget;
}

static inline int
_PyTrace_CodeBudgetOver(const _PyTraceManager *mgr)
{
    return (mgr->mode == _PyTRACE_ON || mgr->code_budget_explicit) &&
           mgr->code_budget > 0 &&
           mgr->trace_code_bytes > mgr->code_budget;
}

static inline void
_PyTrace_NoteCodeBytes(_PyTraceManager *mgr, size_t delta)
{
    mgr->trace_code_bytes += delta;
    if (mgr->trace_code_bytes > mgr->trace_code_bytes_peak) {
        mgr->trace_code_bytes_peak = mgr->trace_code_bytes;
    }
}

/* Traces are made only by recordings, and a recording starts at a hot backedge
 * or at a hot side exit: draining the dead list at both bounds it by the
 * recording rate, as a compile bounds the dead units (Python/jit.c).  A thread
 * that never leaves its outermost activation never reaches the other point at
 * which the list drains (_PyJit_Reclaim()). */
static inline void
_PyTrace_DrainDead(PyInterpreterState *interp)
{
    if (_PyTrace_ManagerOf(interp)->dead != NULL) {
        _PyTrace_Reclaim(interp);
    }
}

/* Tree & side-trace helpers (Python/trace_tree.c) */
extern size_t _PyTrace_OwnCodeBytes(const _PyCompiledTrace *ct);
extern void _PyTrace_ArmExits(_PyTraceManager *mgr, _PyCompiledTrace *trace);
extern uint64_t _PyTrace_TreeCompletedIterations(const _PyTrace *root);
extern int _PyTrace_EvictForBudget(PyInterpreterState *interp,
                                   _PyTraceManager *mgr,
                                   const _PyTrace *exclude_root,
                                   int allow_equal);

/* Telemetry & summary helpers (Python/trace_telemetry.c) */
extern void _PyTrace_RecordRetiredSummary(_PyTraceManager *mgr,
                                          const _PyTrace *root);
extern void _PyTrace_DumpSummary(FILE *out, const _PyTraceManager *mgr);
extern void _PyTrace_FreeRetiredSummary(_PyTraceManager *mgr);

#endif  /* _PY_JIT_SUPPORTED */
#endif  /* !Py_TRACE_MANAGER_INTERNAL_H */
