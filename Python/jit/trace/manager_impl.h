/*
 * Private concrete layout of _PyTraceManager shared exclusively by the
 * Trace-JIT control-plane owners: Python/jit/trace/{manager,policy,tree,telemetry}.c.
 *
 * Non-owner translation units (including trace/exit.c, target/, backends/,
 * and Modules/_testinternalcapi.c) see _PyTraceManager as an incomplete
 * opaque type through trace/api/jit_trace.h and query or update manager
 * state through narrow accessor helpers. Offset 0 is pinned to `dead` for
 * the hot inline _PyTrace_HasDead() check in pycore_jit_trace.h.
 */

#ifndef Py_JIT_TRACE_MANAGER_IMPL_H
#define Py_JIT_TRACE_MANAGER_IMPL_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef PYJIT_ALLOW_TRACE_MANAGER_IMPL
#  error "trace/manager_impl.h is private to trace/{manager,policy,tree,telemetry}.c"
#endif

#include "manager.h"

#ifdef _PY_JIT_SUPPORTED

struct _PyTraceManager {
    struct _PyTrace *dead;          // unlinked traces that a thread may be in (offset 0: _PyTrace_HasDead)
    int mode;                       // _PyTraceMode
    int32_t t_loop;
    int32_t t_side;
    uint32_t rng;
    _PyTraceEntry **buckets;
    Py_ssize_t nbuckets;
    Py_ssize_t nentries;
    _PyListHead active_roots;       // intrusive list of active compiled root trees
    size_t inlined_trees;           // active root trees with has_inlined != 0
    struct _PyTraceSlab *slabs;
    _PyTraceSlot *free_slots;
    uint64_t aborts[_PyTrace_STATUS_COUNT];
    uint64_t unlinks_by_cause[_PyTRACE_UNLINK_COUNT];
    uint64_t exits_to_copy;
    uint64_t exits_linked;
    uint64_t sides_installed;
    uint64_t side_inlined;
    uint8_t use_heat_gate;
    uint8_t use_depth_scale;
    uint8_t perf_map;
    uint8_t dump_summary;
    uint8_t code_budget_explicit;
    size_t code_budget;
    size_t trace_code_bytes;
    size_t trace_code_bytes_peak;
    uint64_t roots_compiled;
    uint64_t sides_compiled;
    uint64_t trees_unlinked;
    uint64_t trees_evicted;
    uint64_t evict_epoch;
    uint64_t compile_ns;
    void *summary_retired;
    _PyTracePolicyState *policy_state;
    _PyTraceTestArmed test_armed;
};

static_assert(offsetof(_PyTraceManager, dead) == 0,
              "_PyTraceManager.dead must stay at offset 0 for _PyTrace_HasDead()");

static inline void
_PyTrace_NoteCodeBytes(_PyTraceManager *mgr, size_t delta)
{
    mgr->trace_code_bytes += delta;
    if (mgr->trace_code_bytes > mgr->trace_code_bytes_peak) {
        mgr->trace_code_bytes_peak = mgr->trace_code_bytes;
    }
}

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_TRACE_MANAGER_IMPL_H */
