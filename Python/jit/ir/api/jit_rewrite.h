/*
 * Unified IR rewriter (JitRewriter), DCE liveness marking (_PyJitIR_MarkDead),
 * lockstep compaction (_PyJitIR_CompactInPlace), IR splitting (_PyJitIR_Split),
 * and two-phase tier boundary remapping (JitBoundaryOps).
 *
 * JitRewriter unifies Method-JIT and Trace-JIT IR mutations behind a single
 * opaque handle supporting both JIT_RW_EDIT (deferred compaction for Trace or
 * in-place block edits for Method) and JIT_RW_REBUILD (streaming a fresh IR
 * with automatic JitRemap values[] vs positions[] separation). Every mutation
 * automatically preserves JitLocId provenance, keeper remapping, snapshot
 * npre_releases, dirty flags, and JitChange accounting.
 */

#ifndef Py_JIT_IR_API_REWRITE_H
#define Py_JIT_IR_API_REWRITE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stdint.h>
#include "jit_ir.h"
#include "jit_loc.h"
#include "jit_pipeline.h"

#define JIT_POS_ERASED UINT32_MAX

/* Remapping table produced by JitRewriter, _PyJitIR_CompactInPlace, or
 * _PyJitIR_Split. Semantic instruction sites must index positions[];
 * SSA operand and keeper rewrites index values[]. */
typedef struct {
    _PyJitRef *values;       /* length old_n; _PyJIT_NO_REF if erased */
    uint32_t  *positions;    /* length old_n; JIT_POS_ERASED if removed/aliased */
    uint32_t   old_n;
    uint32_t   new_n;
} JitRemap;

typedef enum {
    JIT_ROOT_VALUE = 0,
    JIT_ROOT_KEEPER,
    JIT_ROOT_TERM,
    JIT_ROOT_SNAPSHOT,
    JIT_ROOT_MATERIALIZATION,
    JIT_ROOT_BACKEDGE,
    JIT_ROOT_OWNERSHIP,
} JitRootKind;

typedef int (*JitVisitRefFn)(void *ctx, _PyJitRef ref, JitRootKind kind);

/* Two-phase boundary contract for tier-owned external references and sites.
 * prepare_remap performs all allocation and validation without mutating owner;
 * commit_remap publishes prepared state infallibly after IR replacement.
 * replace_ref (optional) updates external references during in-place edits.
 * publish_ir and mark_dirty (optional) let owners whose block storage can
 * relocate during a rewrite resolve the block by ID at commit/edit time. */
typedef struct JitBoundaryOps {
    int  (*visit_roots)(const void *owner, JitVisitRefFn visit, void *ctx);
    int  (*prepare_remap)(const void *owner, const JitRemap *remap,
                          void **out_prepared);
    void (*commit_remap)(void *owner, void *prepared);
    void (*abort_remap)(void *owner, void *prepared);
    void (*replace_ref)(void *owner, _PyJitRef old_ref, _PyJitRef new_ref);
    void (*publish_ir)(void *owner, _PyJitIR *new_ir);
    void (*mark_dirty)(void *owner);
} JitBoundaryOps;

/* ---- Unified opaque IR rewriter (JitRewriter) ---- */

typedef struct JitRewriter JitRewriter;

typedef enum {
    JIT_RW_EDIT    = 0,  /* edits recorded against input; applied on Commit */
    JIT_RW_REBUILD = 1,  /* stream a fresh IR from input */
} JitRwMode;

typedef struct {
    const JitBoundaryOps *boundary;  /* external roots and remap callbacks */
    void *boundary_ctx;
    JitAnalysisState *an;            /* optional: receives JitChange on Commit */
    _PyJitZone *zone;                /* defaults to _PyJitIR_Zone(ir) if NULL */
    uint8_t inplace;                 /* 1: JIT_RW_EDIT edits block in-place */
    uint8_t copy_snaps;              /* 1: JIT_RW_REBUILD copies input snaps/frames */
    uint8_t track_work;              /* 1: account steps/edits to _PyTrace_Work */
    uint8_t track_members;           /* 1: maintain def-use equivalence classes */
    uint8_t *dirty_flag;             /* optional: auto-set to 1 on any edit */
    _PyJitIR **target_ir;            /* optional: Commit publishes new IR here */
} JitRwHost;

PyAPI_FUNC(JitRewriter *) _PyJitRw_Begin(_PyJitIR *ir, JitRwMode mode,
                                         const JitRwHost *host);
PyAPI_FUNC(JitInsSpan) _PyJitRw_Input(const JitRewriter *rw);
PyAPI_FUNC(JitChange) _PyJitRw_Commit(JitRewriter *rw) JIT_MUST_USE;
PyAPI_FUNC(void) _PyJitRw_Abort(JitRewriter *rw);

/* Cursor and emission (EDIT deferred and REBUILD modes) */
PyAPI_FUNC(void) _PyJitRw_Seek(JitRewriter *rw, uint32_t k);
PyAPI_FUNC(void) _PyJitRw_SeekLoc(JitRewriter *rw, JitLocId loc);
PyAPI_FUNC(_PyJitRef) _PyJitRw_Insert(JitRewriter *rw, const _PyJitNode *node);
PyAPI_FUNC(_PyJitRef) _PyJitRw_InsertBefore(JitRewriter *rw, uint32_t k,
                                            const _PyJitIns *proto,
                                            const _PyJitRef *args);
PyAPI_FUNC(_PyJitRef) _PyJitRw_Emit(JitRewriter *rw, JitLocId loc,
                                    const _PyJitIns *proto,
                                    const _PyJitRef *args);

/* Cloning and aliasing (REBUILD mode) */
PyAPI_FUNC(_PyJitRef) _PyJitRw_Clone(JitRewriter *rw, uint32_t k);
PyAPI_FUNC(_PyJitRef) _PyJitRw_CloneWithSnap(JitRewriter *rw, uint32_t k,
                                             uint16_t snap);
PyAPI_FUNC(void) _PyJitRw_Alias(JitRewriter *rw, uint32_t k, _PyJitRef to);
PyAPI_FUNC(_PyJitRef) _PyJitRw_MapRef(const JitRewriter *rw, _PyJitRef old_ref);
PyAPI_FUNC(const JitRemap *) _PyJitRw_Remap(const JitRewriter *rw);
PyAPI_FUNC(_PyJitIR *) _PyJitRw_OutIR(JitRewriter *rw);

/* Edits (EDIT mode: deferred Trace and in-place Method) */
PyAPI_FUNC(void) _PyJitRw_Replace(JitRewriter *rw, _PyJitRef old_ref,
                                  _PyJitRef new_ref);
PyAPI_FUNC(void) _PyJitRw_Erase(JitRewriter *rw, uint32_t k);
PyAPI_FUNC(void) _PyJitRw_ReplaceIns(JitRewriter *rw, uint32_t k,
                                     const _PyJitIns *proto,
                                     const _PyJitRef *args);
PyAPI_FUNC(void) _PyJitRw_SetCloseMode(JitRewriter *rw, uint32_t k,
                                       JitCloseMode mode);
PyAPI_FUNC(void) _PyJitRw_SetCloseTypeHint(JitRewriter *rw, uint32_t k,
                                           uint8_t type_hint);

/* Close-group descriptor: retags potentially-deallocating own.Close
 * instructions in [first, end) to `mode` and, for JIT_CLOSE_NODRAIN with a
 * valid fence snapshot/guard, appends a single own.DrainFence. */
typedef struct {
    uint32_t first;        /* first instruction index in [first, end) */
    uint32_t end;          /* exclusive end index in [first, end) */
    JitCloseMode mode;     /* NODRAIN: defer closes + emit one own.DrainFence */
    uint32_t origin_word;  /* bytecode word owning the closes */
    uint32_t resume_word;  /* where interpretation resumes after a drain */
    uint8_t check_switch;  /* non-zero: fence also checks _PY_EVAL_LOOP_SWITCH_BIT */
} JitCloseGroup;

PyAPI_FUNC(int) _PyJitRw_EmitCloseGroup(JitRewriter *rw,
                                        const JitCloseGroup *group,
                                        uint16_t fence_snap);
PyAPI_FUNC(void) _PyJitRw_ShareSnap(JitRewriter *rw, uint32_t k, uint16_t snap);
PyAPI_FUNC(uint16_t) _PyJitRw_EditSnap(JitRewriter *rw, uint16_t base_snap,
                                       const JitReleaseEdit *edit);
PyAPI_FUNC(void) _PyJitRw_SetReplacement(JitRewriter *rw, _PyJitIR *replacement);

/* Deferred-edit queries */
PyAPI_FUNC(_PyJitRef) _PyJitRw_Resolve(const JitRewriter *rw, _PyJitRef v);
PyAPI_FUNC(int) _PyJitRw_IsErased(const JitRewriter *rw, uint32_t k);
PyAPI_FUNC(const uint8_t *) _PyJitRw_ErasedMask(const JitRewriter *rw);
PyAPI_FUNC(uint16_t) _PyJitRw_SnapOf(const JitRewriter *rw, uint32_t k);
PyAPI_FUNC(int) _PyJitRw_HasEdits(const JitRewriter *rw);
PyAPI_FUNC(int) _PyJitRw_HasReplacement(const JitRewriter *rw);
PyAPI_FUNC(_PyJitRef) _PyJitRw_MemberHead(const JitRewriter *rw, _PyJitRef v);
PyAPI_FUNC(_PyJitRef) _PyJitRw_MemberNext(const JitRewriter *rw, _PyJitRef v);

/* ---- Shared DCE liveness marking ---- */

/* Removability predicate for _PyJitIR_MarkDead(): non-zero if unused `k` may
 * be removed (NULL defaults to `!_PyJitOp_IsDceRoot && snap == NO_SNAP`). */
typedef int (*JitDceRemovableFn)(const _PyJitIR *ir, uint32_t k, void *ctx);

PyAPI_FUNC(int) _PyJitIR_MarkDead(const _PyJitIR *ir, const JitBoundaryOps *ops,
                                  const void *owner, JitDceRemovableFn is_removable,
                                  void *ctx, const uint8_t *erased,
                                  uint8_t *out_dead, uint32_t *out_ndead);

/* ---- In-place compaction and splitting ---- */

PyAPI_FUNC(int) _PyJitIR_CompactInPlace(_PyJitIR *ir, const uint8_t *dead,
                                        JitRemap *out_remap);
PyAPI_FUNC(int) _PyJitIR_CompactInPlaceWithBoundary(_PyJitIR *ir,
                                                    const uint8_t *dead,
                                                    const JitBoundaryOps *ops,
                                                    void *owner,
                                                    JitRemap *out_remap);
PyAPI_FUNC(int) _PyJitIR_Split(_PyJitZone *zone, const _PyJitIR *ir,
                               uint32_t split_k,
                               _PyJitIR **out_head, _PyJitIR **out_tail,
                               JitRemap *out_tail_remap);

static inline _PyJitRef
_PyJitRemap_Value(const JitRemap *remap, _PyJitRef old_ref)
{
    if (remap == NULL || old_ref >= remap->old_n) {
        return _PyJIT_NO_REF;
    }
    return remap->values[old_ref];
}

static inline uint32_t
_PyJitRemap_Position(const JitRemap *remap, uint32_t old_idx)
{
    if (remap == NULL || old_idx >= remap->old_n) {
        return JIT_POS_ERASED;
    }
    return remap->positions[old_idx];
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_API_REWRITE_H */
