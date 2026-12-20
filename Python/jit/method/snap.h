/*
 * Explicit typed store-lowering decisions and cold deopt-snapshot home records
 * bridging pre-codegen snapshot planning in snap.c with codegen lowering in
 * codegen.c.
 *
 * _PyMethodJit_PlanSnapBlock classifies every instruction in an eligible hot
 * block into one MJStoreDecision (normal, deferred-to-snap, commit-point, or
 * elided-redundant) together with per-instruction ownership flags and explicit
 * MJSnapHome records in a single ownership-verified pass. codegen.c queries
 * mj_store_decision() directly so commit-point stores terminating a deferred
 * chain or reclaiming an owned SSA temp cannot be elided by edge-carry or
 * dead-store elimination.
 *
 * Temp-slot homes recorded on an eligible guard stay live strictly past the
 * guard so a checked instruction cannot overwrite a home register before
 * branching to its failure stub; cold stubs materialize deferred homes into
 * Frame.slots[] only on side exit. Cross-block store elimination lives in
 * passes/opt.c and codegen.c.
 */

#ifndef Py_JIT_METHOD_SNAP_H
#define Py_JIT_METHOD_SNAP_H

#include "internal.h"

#ifdef _PY_JIT_SUPPORTED

/* Maximum simultaneously deferred temp-slot homes attached to a single guard. */
#define MJ_SNAP_MAX_HOMES 16

/* Explicit per-instruction lowering decision computed by snap.c. */
typedef enum {
    MJ_STORE_NORMAL = 0,           /* ordinary emitted instruction */
    MJ_STORE_DEFERRED_TO_SNAP = 1, /* omitted on hot path; materialized only
                                    * on cold exit stubs from MJSnapHome */
    MJ_STORE_COMMIT_POINT = 2,     /* commit store terminating a deferred chain
                                    * or reclaiming an owned SSA temp; MUST NOT
                                    * be elided by DSE or edge-carry */
    MJ_STORE_ELIDED_REDUNDANT = 3, /* provably known-zero store or noop
                                    * own.Close(0) elided with zero deferral */
} MJStoreDecision;

/* Per-instruction ownership and commit provenance flags computed alongside
 * `decisions[]` in _PyMethodJit_PlanSnapBlock. */
enum {
    MJ_STORE_F_TRANSFERS_OWNED = 1u << 0, /* store transfers an owned SSA temp */
    MJ_STORE_F_RECLAIMS_OWNED  = 1u << 1, /* store reclaims earlier owned slot */
    MJ_STORE_F_DEFERRED_COMMIT = 1u << 2, /* store commits a deferred chain */
};

/* Explicit cold snapshot home record owned by MJSnapBlockPlan. Mirrors the
 * corresponding _PyJitHome attached to b->ir->snaps[guard] while preserving
 * source-store and SSA-ownership provenance for V60/V66 verification. */
typedef struct {
    uint16_t guard;             /* guard index in [0, b->nguards) */
    uint16_t slot;              /* Frame.slots[] index (>= nfixed) */
    _PyJitRef val;              /* SSA value materialized on cold exit */
    _PyJitRef src_store;        /* deferred store ins index, or _PyJIT_NO_REF */
    uint8_t owned;              /* 1 => val carries an owned SSA temp */
} MJSnapHome;

typedef struct {
    uint8_t *decisions;         /* [ir->nins]: MJStoreDecision per ins */
    uint8_t *store_flags;       /* [ir->nins]: MJ_STORE_F_* per ins */
    uint8_t *skip_ins;          /* [ir->nins]: derived view for passes/verify.c
                                 * V66 only (1 iff decision is skipped);
                                 * snap.c and codegen.c query decisions[] */
    MJSnapHome *homes;          /* [nhomes]: explicit cold snapshot homes */
    uint32_t nhomes;
    uint32_t homes_cap;
    uint32_t nskipped;
    uint32_t ncommits;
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

/* Plan MJStoreDecision, ownership flags, and explicit MJSnapHome records for a
 * single hot block `b` in one ownership-verified pass. `kz_in` may be NULL when
 * the code object has no temp slots (`nfixed >= nslots`).
 * Returns 0 on success, -1 on OOM. */
extern int _PyMethodJit_PlanSnapBlock(MJMethod *m, MJBlock *b,
                                      const uint64_t *kz_in,
                                      int nfixed, int nslots,
                                      MJSnapBlockPlan *bp);

/* Build intra-block guard snapshots and typed MJStoreDecision plans for all
 * eligible hot blocks, populating b->ir->snaps[g] and plan->blocks[].
 * Returns 0 on success, -1 on OOM. */
extern int _PyMethodSnap_BuildPlan(MJMethod *m, const uint8_t *reachable,
                                   int32_t w0_entry_block, MJSnapPlan *plan);

/* Mark instruction `ins` in block `bi` as an MJ_STORE_COMMIT_POINT carrying
 * `extra_flags` (e.g. after forwarding a load of an owned temp store).
 * Allocates plan arrays on demand from m->zone. Returns 0 on success, -1 OOM. */
extern int _PyMethodSnap_MarkCommitPoint(MJMethod *m, MJSnapPlan *plan,
                                         uint32_t bi, uint32_t ins,
                                         uint8_t extra_flags);

/* Record an explicit cold carry snapshot home `{guard, slot, val}` in
 * plan->blocks[bi].homes alongside b->ir->snaps[guard].
 * Returns 0 on success, -1 on OOM. */
extern int _PyMethodSnap_AppendCarryHome(MJMethod *m, MJSnapPlan *plan,
                                         uint32_t bi, uint16_t guard,
                                         uint16_t slot, _PyJitRef val);

#if !defined(NDEBUG) || defined(Py_DEBUG)
/* Verify V66 SSA owner balance against finalized snapshot plans and skipped
 * deferred stores, enforcing unique RESTORE_STORE ownership transfers. */
extern void _PyMethodJit_VerifySnapPlanV66(const MJMethod *m,
                                           const uint8_t *reachable,
                                           const MJSnapPlan *plan);

/* Verify V60/V66 invariants directly against MJStoreDecision and MJSnapHome
 * records for every reachable hot block in `plan`. */
extern void _PyMethodSnap_VerifyPlan(const MJMethod *m,
                                     const uint8_t *reachable,
                                     const MJSnapPlan *plan);
#else
static inline void
_PyMethodJit_VerifySnapPlanV66(const MJMethod *Py_UNUSED(m),
                               const uint8_t *Py_UNUSED(reachable),
                               const MJSnapPlan *Py_UNUSED(plan))
{
}

static inline void
_PyMethodSnap_VerifyPlan(const MJMethod *Py_UNUSED(m),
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

static inline const MJSnapBlockPlan *
mj_snap_block_plan(const MJSnapPlan *plan, uint32_t bi)
{
    if (plan != NULL && plan->blocks != NULL && bi < plan->nblocks) {
        return &plan->blocks[bi];
    }
    return NULL;
}

static inline MJStoreDecision
mj_block_store_decision(const MJSnapBlockPlan *bp, uint32_t ins)
{
    if (bp != NULL && bp->decisions != NULL) {
        return (MJStoreDecision)bp->decisions[ins];
    }
    return MJ_STORE_NORMAL;
}

static inline uint8_t
mj_block_store_flags(const MJSnapBlockPlan *bp, uint32_t ins)
{
    if (bp != NULL && bp->store_flags != NULL) {
        return bp->store_flags[ins];
    }
    return 0;
}

static inline MJStoreDecision
mj_store_decision(const MJSnapPlan *plan, uint32_t bi, uint32_t ins)
{
    return mj_block_store_decision(mj_snap_block_plan(plan, bi), ins);
}

static inline uint8_t
mj_store_flags(const MJSnapPlan *plan, uint32_t bi, uint32_t ins)
{
    return mj_block_store_flags(mj_snap_block_plan(plan, bi), ins);
}

static inline int
mj_store_decision_is_skipped(MJStoreDecision d)
{
    return d == MJ_STORE_DEFERRED_TO_SNAP || d == MJ_STORE_ELIDED_REDUNDANT;
}

static inline int
mj_store_decision_is_commit(MJStoreDecision d)
{
    return d == MJ_STORE_COMMIT_POINT;
}

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_SNAP_H */
