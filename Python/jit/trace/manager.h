/*
 * Shared operations on a _PyTraceManager and its _PyTraceEntry records.
 * manager.c changes an entry's recording state; policy.c decides when
 * the entry should become eligible to record again.
 *
 * Arm an entry through _PyTrace_Arm so its saved countdown, installed
 * counter slot, and compiled OSR gate agree. A fresh sampling window
 * must also discard the previous entry and backedge counts.
 *
 * Recording sites drain retired traces because a thread can remain
 * inside its outermost evaluator activation indefinitely.
 */

#ifndef Py_JIT_TRACE_MANAGER_H
#define Py_JIT_TRACE_MANAGER_H

#include "Python.h"
#include "pycore_interp.h"          // PyInterpreterState
#include "pycore_jit_config.h"      // _PyJitConfig
#include "jit_trace.h"              // _PyTraceManager, _PyTrace, _PyTraceEntry
#include "internal.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>

#ifdef _PY_JIT_SUPPORTED

static inline _PyTraceManager *
_PyTrace_ManagerOf(PyInterpreterState *interp)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    assert(mgr != NULL);
    return mgr;
}

extern void _PyTrace_SyncOsrGate(_PyTraceEntry *entry);
extern int _PyTrace_EntryIsPermanentlyBlacklisted(const _PyTraceEntry *e);
extern int _PyTrace_EntryShouldBypassOsrGate(const _PyTraceEntry *e);

static inline void
_PyTrace_SetState(_PyTraceEntry *entry, _PyTraceState state,
                  _PyTraceBlacklistState bl)
{
    assert((state == _PyTRACE_BLACKLISTED) == (bl != _PyTRACE_BL_NONE));
    entry->state = (uint8_t)state;
    entry->blacklist_state = (uint8_t)bl;
}

extern int32_t _PyTracePolicy_ShortTripDelay(const _PyTraceEntry *entry);
extern int32_t _PyTracePolicy_ThrashCooldownDelay(const _PyTraceEntry *entry);

/* Single authoritative counter value for any _PyTraceEntry state. */
static inline int32_t
_PyTrace_NextArmedCount(const _PyTraceEntry *entry)
{
    switch ((_PyTraceState)entry->state) {
        case _PyTRACE_COUNTING:
            return entry->threshold;
        case _PyTRACE_RECORDING:
        case _PyTRACE_COMPILED:
            return INT32_MAX;
        case _PyTRACE_BLACKLISTED:
            switch ((_PyTraceBlacklistState)entry->blacklist_state) {
                case _PyTRACE_BL_COOLDOWN_SHORT_TRIP:
                    return _PyTracePolicy_ShortTripDelay(entry);
                case _PyTRACE_BL_COOLDOWN_THRASH:
                    return _PyTracePolicy_ThrashCooldownDelay(entry);
                case _PyTRACE_BL_RETURN_REPRIEVE:
                case _PyTRACE_BL_OBSERVED_PAUSED:
                case _PyTRACE_BL_PERM:
                    return INT32_MAX;
                case _PyTRACE_BL_NONE:
                    break;
            }
            Py_UNREACHABLE();
    }
    Py_UNREACHABLE();
}

static inline void
_PyTrace_Arm(_PyTraceEntry *entry, int32_t count)
{
    entry->armed_count = count;
    if (entry->site.slot != NULL) {
        entry->site.slot->count = count;
        if (count == INT32_MAX || count >= entry->threshold) {
            entry->site.slot->entries = 0;
            entry->window_backedges = 0;
            entry->window_entries = 0;
        }
    }
    _PyTrace_SyncOsrGate(entry);
}

static inline void
_PyTrace_ArmEntry(_PyTraceEntry *entry)
{
    _PyTrace_Arm(entry, _PyTrace_NextArmedCount(entry));
}

/* Verify OSR site bounds (V82) and _PyTraceEntry gate/link/armed-count
 * consistency with explicit state (V83). Active in asserts builds only. */
#ifndef NDEBUG
extern void _PyTrace_VerifyOsrState(const PyInterpreterState *interp,
                                    const _PyCodeExec *exec);
#else
static inline void
_PyTrace_VerifyOsrState(const PyInterpreterState *Py_UNUSED(interp),
                        const _PyCodeExec *Py_UNUSED(exec))
{
}
#endif

extern int _PyTrace_TreeMaterializedExit(PyInterpreterState *interp,
                                         _PyCompiledTrace *trace);

extern void _PyTrace_NoteExitLinked(_PyTraceManager *mgr);
extern void _PyTrace_NoteSideInlined(_PyTraceManager *mgr);
extern _PyTraceTestArmed *_PyTrace_TestArmed(_PyTraceManager *mgr);

/* Traces are made only by recordings, and a recording starts at a hot backedge
 * or at a hot side exit: draining the dead list at both bounds it by the
 * recording rate, as a compile bounds the dead units (Python/jit/core/jit.c).  A thread
 * that never leaves its outermost activation never reaches the other point at
 * which the list drains (_PyJit_Reclaim()). */
static inline void
_PyTrace_DrainDead(PyInterpreterState *interp)
{
    if (_PyTrace_HasDead(_PyTrace_ManagerOf(interp))) {
        _PyTrace_Reclaim(interp);
    }
}

/* Single-owner trace policy (Python/jit/trace/policy.c) */
extern void _PyTracePolicy_Init(_PyTraceManager *mgr, const _PyJitConfig *cfg);
extern int _PyTracePolicy_IsEnabled(const _PyTraceManager *mgr);
extern uint16_t _PyTracePolicy_MaxSides(const _PyTraceManager *mgr);
extern uint8_t _PyTracePolicy_MaxSideDepth(const _PyTraceManager *mgr);
extern int32_t _PyTracePolicy_Backoff(int32_t threshold);
extern int _PyTracePolicy_GlobalBudgetFull(const _PyTraceManager *mgr,
                                           size_t pending_bytes);
extern int _PyTracePolicy_TreeBudgetFull(const _PyTraceManager *mgr,
                                         const _PyTrace *root,
                                         size_t pending_bytes);
extern int _PyTracePolicy_CanAdmitRoot(PyInterpreterState *interp,
                                       _PyTraceManager *mgr,
                                       _PyTraceEntry *entry,
                                       const _PyInterpreterFrame *frame,
                                       const _PyInstr *target);
extern int _PyTracePolicy_TryRecoverShortTrip(PyInterpreterState *interp,
                                              _PyTraceManager *mgr,
                                              _PyTraceEntry *entry,
                                              const _PyInterpreterFrame *frame,
                                              const _PyInstr *target);
extern void _PyTracePolicy_OnPostInstallBudget(PyInterpreterState *interp,
                                               _PyTraceManager *mgr,
                                               const _PyTrace *exclude_root);
extern void _PyTracePolicy_OnUnitRepublished(_PyTraceEntry *entry);
extern void _PyTracePolicy_OnRootAbort(_PyTraceManager *mgr,
                                       _PyTraceEntry *entry,
                                       _PyTraceStatus cause,
                                       _PyCodeExec *residual);
extern void _PyTracePolicy_OnSideAbort(_PyTraceManager *mgr,
                                       _PyTraceExitInfo *info,
                                       _PyTraceStatus cause);
extern void _PyTracePolicy_RecordUnlink(_PyTraceManager *mgr,
                                        _PyTraceUnlink cause);
extern void _PyTracePolicy_ArmExits(_PyTraceManager *mgr,
                                    _PyCompiledTrace *trace);
extern int _PyTracePolicy_CanAdmitSideExit(const _PyTraceManager *mgr,
                                           _PyCompiledTrace *trace,
                                           uint32_t exit);
extern int _PyTracePolicy_CheckSideGlobalBudget(PyInterpreterState *interp,
                                                _PyTraceManager *mgr,
                                                const _PyTrace *root,
                                                _PyTraceExitInfo *info);
extern int _PyTracePolicy_CanInstallSide(const _PyTraceManager *mgr,
                                         const _PyTrace *root,
                                         size_t side_bytes);
extern void _PyTracePolicy_OnSideInstalled(_PyTraceManager *mgr,
                                           _PyTrace *root,
                                           const _PyCompiledTrace *parent,
                                           uint32_t exit,
                                           const _PyCompiledTrace *side);
extern void _PyTracePolicy_OnRootInstalled(_PyTraceManager *mgr,
                                           _PyTrace *root);
extern void _PyTracePolicy_OnMethodExitLinked(_PyTraceManager *mgr,
                                              const _PyCompiledTrace *trace,
                                              uint32_t exit);
extern void _PyTracePolicy_OnTreeUnlinked(_PyTraceManager *mgr,
                                          const _PyTrace *root,
                                          _PyTraceUnlink cause);
extern void _PyTracePolicy_DumpRetirements(FILE *out,
                                           const _PyTraceManager *mgr);
extern void _PyTracePolicy_Fini(_PyTraceManager *mgr);

/* Tree & side-trace metrics (Python/jit/trace/tree.c) */
extern size_t _PyTrace_OwnCodeBytes(const _PyCompiledTrace *ct);
extern uint64_t _PyTrace_TreeCompletedIterations(const _PyTrace *root);
extern uint64_t _PyTrace_TreeLinkedExits(const _PyTrace *root);

/* Telemetry & summary helpers (Python/jit/trace/telemetry.c) */
extern void _PyTrace_RecordRetiredSummary(_PyTraceManager *mgr,
                                          const _PyTrace *root);
extern void _PyTrace_DumpSummary(FILE *out, const _PyTraceManager *mgr);
extern void _PyTrace_FreeRetiredSummary(_PyTraceManager *mgr);

#include "jit_pass_poison.h"

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_TRACE_MANAGER_H */
