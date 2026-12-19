/*
 * Guard deopt-snapshot plan types and interfaces bridging pre-codegen snapshot
 * planning in snap.c with codegen lowering in codegen.c.
 *
 * Temp-slot homes recorded on an eligible guard stay live strictly past the
 * guard so a checked instruction cannot overwrite a home register before
 * branching to its failure stub; cold stubs materialize deferred homes into
 * Frame.slots[] only on side exit. Cross-block store elimination lives in
 * passes/opt.c.
 */

#ifndef Py_JIT_METHOD_SNAP_H
#define Py_JIT_METHOD_SNAP_H

#include "internal.h"

#ifdef _PY_JIT_SUPPORTED

/* Maximum simultaneously deferred temp-slot homes attached to a single guard. */
#define MJ_SNAP_MAX_HOMES 16

typedef struct {
    uint8_t *skip_ins;          /* [ir->nins]: 1 => skip hot lowering of ins k */
    uint32_t nskipped;
    uint8_t has_snaps;          /* 1 => at least one guard in block has nhomes > 0 */
} MJSnapBlockPlan;

typedef struct {
    MJSnapBlockPlan *blocks;    /* [m->nblocks], zone-allocated */
    uint32_t nblocks;
    int nfixed;
} MJSnapPlan;

typedef struct {
    uint16_t slot;
    uint8_t restore;            /* _PyJitRestore */
    uint8_t is_const;
    _PyJitLoc loc;
    int64_t const_val;
} MJSnapEmitHome;

typedef struct {
    uint16_t nhomes;
    MJSnapEmitHome homes[MJ_SNAP_MAX_HOMES];
} MJSnapCaptured;

typedef struct {
    int stub_label;
    int tgt_label;
    uint16_t nhomes;
    MJSnapEmitHome *homes;
} MJSnapStub;

typedef struct {
    MJSnapStub *stubs;
    uint32_t nstubs;
    uint32_t cap;
} MJSnapStubList;

/* Build intra-block guard snapshots for all eligible hot blocks,
 * populating b->ir->snaps[g] with _PyJitHome entries and recording
 * deferrable hot-path temp stores/clears in `plan`.
 * Returns 0 on success, -1 on OOM. */
extern int _PyMethodSnap_BuildPlan(MJMethod *m, const uint8_t *reachable,
                                   int32_t w0_entry_block, MJSnapPlan *plan);

#if !defined(NDEBUG) || defined(Py_DEBUG)
/* Verify V66 SSA owner balance against finalized snapshot plans and skipped
 * deferred stores, enforcing unique RESTORE_STORE ownership transfers. */
extern void _PyMethodJit_VerifySnapPlanV66(const MJMethod *m,
                                           const uint8_t *reachable,
                                           const MJSnapPlan *plan);
#else
static inline void
_PyMethodJit_VerifySnapPlanV66(const MJMethod *Py_UNUSED(m),
                               const uint8_t *Py_UNUSED(reachable),
                               const MJSnapPlan *Py_UNUSED(plan))
{
}
#endif

/* Extend live intervals (`end[]` and `uses[]`) for all snapshot home refs in
 * block `b` so every deferred value stays live strictly past every guard that
 * references it (preventing checked ops from overwriting home registers), and
 * verify snapshot invariants under debug/assert builds. */
extern void _PyMethodSnap_ExtendLiveness(const MJBlock *b, uint32_t *end,
                                         uint16_t *uses, int nfixed);

/* Allocate per-guard capture buffer if block `b` has active snapshots. */
extern MJSnapCaptured *_PyMethodSnap_AllocCaptured(_PyJitCodegen *c,
                                                   _PyJitZone *zone,
                                                   const MJBlock *b,
                                                   const MJSnapPlan *plan);

/* Capture live register/spill/constant locations for every _PyJitHome of
 * guard exits `[prev_nexits, cur_nexits)` emitted while lowering instruction
 * `k` in block `b`. */
extern void _PyMethodSnap_CaptureExits(const _PyJitCodegen *c,
                                       const MJBlock *b, uint32_t k,
                                       int first_exit, int prev_nexits,
                                       int cur_nexits, int nfixed,
                                       MJSnapCaptured *captured);

/* Return a (deduplicated) cold stub label that materializes `cap` into
 * Frame.slots[] and jumps to `tgt_label`. */
extern int _PyMethodSnap_GetOrAddStub(_PyJitCodegen *c, _PyJitZone *zone,
                                      MJSnapStubList *list, int tgt_label,
                                      const MJSnapCaptured *cap);

/* Emit all queued cold snapshot materialization stubs into the cold stream. */
extern void _PyMethodSnap_EmitStubs(_PyJitCodegen *c,
                                    const MJSnapStubList *list);

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_SNAP_H */
