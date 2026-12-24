/*
 * Shared IR copy-rewriter (JitIRCopy), DCE liveness marking (_PyJitIR_MarkDead),
 * in-place compaction, block splitting, and two-phase tier boundary remapping
 * (JitBoundaryOps).
 *
 * JitRemap separates value substitution (values[]) from physical instruction
 * relocation (positions[]). Eliminating an instruction via _PyJitIRCopy_Alias()
 * sets values[k] to the surviving SSA ref while leaving positions[k] as
 * JIT_POS_ERASED so semantic instruction-site attachments (close sites, guards,
 * drains, witness positions) are never mis-attached to an unrelated instruction.
 *
 * JitBoundaryOps splits tier-owned metadata updates into a fallible
 * prepare_remap step and an infallible commit_remap step so OOM or validation
 * failure leaves both the IR body and the tier boundary unchanged.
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

#define JIT_POS_ERASED UINT32_MAX

/* Remapping table produced by JitIRCopy, _PyJitIR_CompactInPlace, or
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
 * commit_remap publishes prepared state infallibly after IR replacement. */
typedef struct JitBoundaryOps {
    int  (*visit_roots)(const void *owner, JitVisitRefFn visit, void *ctx);
    int  (*prepare_remap)(const void *owner, const JitRemap *remap,
                          void **out_prepared);
    void (*commit_remap)(void *owner, void *prepared);
    void (*abort_remap)(void *owner, void *prepared);
} JitBoundaryOps;

/* Eager copy-rewriter building a replacement _PyJitIR from an immutable input. */
typedef struct {
    const _PyJitIR *in;
    _PyJitIR       *out;
    JitRemap        map;
    uint8_t         error;
} JitIRCopy;

/* ---- Copy rewriter ---- */

PyAPI_FUNC(int) _PyJitIRCopy_Begin(JitIRCopy *cp, _PyJitZone *zone,
                                   const _PyJitIR *in);
PyAPI_FUNC(_PyJitRef) _PyJitIRCopy_Ins(JitIRCopy *cp, uint32_t k);
PyAPI_FUNC(_PyJitRef) _PyJitIRCopy_InsWithSnap(JitIRCopy *cp, uint32_t k,
                                               uint16_t snap);
PyAPI_FUNC(_PyJitRef) _PyJitIRCopy_Emit(JitIRCopy *cp, JitLocId loc,
                                        const _PyJitIns *proto,
                                        const _PyJitRef *args);
PyAPI_FUNC(void) _PyJitIRCopy_Alias(JitIRCopy *cp, uint32_t k, _PyJitRef to);
PyAPI_FUNC(_PyJitIR *) _PyJitIRCopy_Commit(JitIRCopy *cp);
PyAPI_FUNC(int) _PyJitIRCopy_CommitWithBoundary(JitIRCopy *cp,
                                                const JitBoundaryOps *ops,
                                                void *owner,
                                                _PyJitIR **out_ir);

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

static inline _PyJitRef
_PyJitIRCopy_MapRef(const JitIRCopy *cp, _PyJitRef old_ref)
{
    return _PyJitRemap_Value(&cp->map, old_ref);
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_API_REWRITE_H */
