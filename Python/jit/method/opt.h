/*
 * Analysis accessors (MJPassCtx, MJCandScan, MJDomFacts), pass enable bits,
 * stratified heap effect masks, and cross-pass helper prototypes shared among
 * the Method JIT optimization passes (Python/jit/method/passes/) and snapshot
 * planning.
 *
 * MJPassCtx is an incomplete opaque handle whose concrete layout lives in
 * private method/pass_impl.h (owned by passes/{pass,dom}.c). Passes request
 * epoch-stamped dominator trees via _PyMethodAn_Dom() / _PyMethodAn_DomIfValid()
 * and candidate scans via _PyMethodAn_CandScan(), failing closed if an analysis
 * did not converge or exhausted budget. CFG construction, template expansion,
 * and backend register allocation live outside passes/.
 */

#ifndef Py_JIT_METHOD_OPT_H
#define Py_JIT_METHOD_OPT_H

#include "internal.h"
#include "jit_pipeline.h"

#ifdef _PY_JIT_SUPPORTED

/* Analyses tracked automatically by opaque MJPassCtx.
 * Split structural CFG/dominator state from instruction-sensitive write/heap
 * summaries so IR-only passes can preserve structural dominance without
 * falsely claiming preserved block, loop, or cold-rejoin effect summaries. */
enum {
    MJ_AN_DOM_STRUCT  = 1u << 0, /* structural CFG (reach/pred/rpo/cold-rejoin shape) */
    MJ_AN_DOM_IDOM    = 1u << 1, /* idom[] and Euler dom_pre[]/dom_post[] on shared MJDomTree */
    MJ_AN_DOM_SUMMARY = 1u << 2, /* instruction-sensitive block/loop/cold write & heap summaries */
    MJ_AN_DOM_LOOPS   = 1u << 3, /* natural loop headers (loop_hdr[], loop_id_of_hdr[]) */
    MJ_AN_DOM         = MJ_AN_DOM_STRUCT, /* structural alias for single-bit callers */
    MJ_AN_DOM_FULL    = MJ_AN_DOM_STRUCT | MJ_AN_DOM_LOOPS | MJ_AN_DOM_SUMMARY,
    MJ_AN_DOM_ALL     = MJ_AN_DOM_STRUCT | MJ_AN_DOM_IDOM | MJ_AN_DOM_SUMMARY | MJ_AN_DOM_LOOPS,
};

static_assert((MJ_AN_DOM_STRUCT & MJ_AN_DOM_IDOM) == 0 &&
              (MJ_AN_DOM_STRUCT & MJ_AN_DOM_SUMMARY) == 0 &&
              (MJ_AN_DOM_STRUCT & MJ_AN_DOM_LOOPS) == 0 &&
              (MJ_AN_DOM_IDOM & MJ_AN_DOM_SUMMARY) == 0 &&
              (MJ_AN_DOM_IDOM & MJ_AN_DOM_LOOPS) == 0 &&
              (MJ_AN_DOM_SUMMARY & MJ_AN_DOM_LOOPS) == 0,
              "MJ_AN_DOM_* validity bits must be distinct");

/* Monotonic pipeline stages validated over mj_passes[] in pass.c. */
typedef enum {
    MJ_STAGE_CFG_NORMALIZE = 0, /* thread_cfg, fold_tpl */
    MJ_STAGE_EARLY_OPT     = 1, /* elide_rc, stage2_pre */
    MJ_STAGE_DOM_LOOP_OPT  = 2, /* dom_opt, form_switches, mask_fusion, foriter_idx */
    MJ_STAGE_SCALAR_LOWER  = 3, /* pea, lower_tuple, stage2_temps */
    MJ_STAGE_LATE_CLEANUP  = 4, /* fwd_slots, elide_rc_post, late_cleanup, sink_copies */
} MJPassStage;

/* Optional optimization pass enable bits (pass.c) */
enum {
    MJ_PASS_FOLD_TPL   = 1u << 0,
    MJ_PASS_ELIDE_RC   = 1u << 1,
    MJ_PASS_DOM_OPT    = 1u << 2, /* dom facts + LICM */
    MJ_PASS_FORITER    = 1u << 3,
    MJ_PASS_PEA        = 1u << 4,
    MJ_PASS_LOWER_TUP  = 1u << 5,
    MJ_PASS_STAGE2     = 1u << 6,
    MJ_PASS_FWD_SLOTS  = 1u << 7,
    MJ_PASS_ELIDE_RC_POST = 1u << 8,
    MJ_PASS_LATE_CLEANUP  = 1u << 9,
    MJ_PASS_SINK_COPIES   = 1u << 10,
    MJ_PASS_SWITCH        = 1u << 11,
    MJ_PASS_MASK_FUSION   = 1u << 12,
    MJ_PASS_ALL           = (1u << 13) - 1u,
};

/* Opaque pass execution context (concrete layout in private method/pass_impl.h). */
typedef struct MJPassCtx MJPassCtx;

/* Registered candidate-scan analysis cached per cfg_epoch by MJPassCtx. */
typedef struct {
    uint8_t has_pea_cand;
    uint8_t has_alloc_tuple;
    uint8_t has_tuple_track;
} MJCandScan;

/* Epoch-stamped dominator tree accessors (passes/pass.c + passes/dom.c).
 * _PyMethodAn_Dom() lazily builds or refreshes the cached MJDomTree for `need`
 * (bitmask of MJ_AN_DOM_*), returning NULL on small CFG, non-convergence,
 * OOM, or compile-budget exhaustion. _PyMethodAn_DomIfValid() returns the
 * cached MJDomTree only when already valid and fresh for the current cfg_epoch
 * (never triggering a new DomBuild). */
extern const MJDomTree *_PyMethodAn_Dom(MJPassCtx *ctx, uint16_t need);
extern const MJDomTree *_PyMethodAn_DomIfValid(const MJPassCtx *ctx,
                                               uint16_t need);
extern const MJCandScan *_PyMethodAn_CandScan(MJPassCtx *ctx);

/* Pass run() return bitmask (>0 changed, 0 unchanged, <0 error) */
enum {
    MJ_PASS_UNCHANGED   = 0,
    MJ_PASS_CHANGED_IR  = 1 << 0,
    MJ_PASS_CHANGED_CFG = 1 << 1,
};

typedef struct {
    _PyJitPassMeta meta;
    int (*run)(MJMethod *m, MJPassCtx *ctx); /* >0 changed, 0 unchanged, <0 err */
} MJPassDesc;

/* Pipeline pass entries (pass.c) */
extern int _PyMethodPass_ThreadCfg(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_FoldTplJumps(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_ElideRc(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_DomOpt(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_FormSwitches(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_MaskFusion(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_ForIterIdx(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_Pea(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPea_IsPureAllocFn(const void *fn);
extern int _PyMethodPass_LowerTuple(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_Stage2Temps(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_ForwardSlots(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_ElideRcPost(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_LateCleanup(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_SinkTempCopies(MJMethod *m, MJPassCtx *ctx);

/* Dominator build flags (dom.c) */
#define MJ_DOM_F_IDOM         1
#define MJ_DOM_F_SUMMARY      2
#define MJ_DOM_F_COLD_REJOINS 4
#define MJ_DOM_F_LOOPS        8
#define MJ_DOM_F_FULL         (MJ_DOM_F_SUMMARY | MJ_DOM_F_COLD_REJOINS | MJ_DOM_F_LOOPS)

/* Cross-block dominator facts (shared across dom_*.c and licm.c) */

typedef struct {
    int16_t slot;
    const void *exact_tp;
    uint32_t type_ver;
    uint64_t shape;
} MJSlotObjFact;

typedef struct {
    uint64_t slot_is_int;
    uint64_t slot_is_float;
    uint64_t slot_is_obj;
    uint64_t slot_is_tagged_index;
    uint64_t slot_is_uncounted;
    uint64_t slot_epoch_tentative;
    uint64_t tpl_is_int;
    uint64_t tpl_is_float;
    uint64_t tpl_is_uncounted;
    uint8_t globals_checked;
    uint8_t builtins_checked;
    uint8_t globals_valid_ok;
    uint8_t builtins_valid_ok;
    uint8_t nobj;
    MJSlotObjFact obj[MJ_DOM_MAX_TRACKED];
} MJDomFacts;

/* Stratified heap-mutation effect bits (shared across dom.c, dom_*.c, effects.c, licm.c).
 * Aliased directly to _PyJIT_HEAP_* generated in generated_jit_ops.c.h. */
#define MJ_HEAP_NONE        ((uint8_t)_PyJIT_HEAP_NONE)
#define MJ_HEAP_CONTAINERS  ((uint8_t)_PyJIT_HEAP_CONTAINERS) /* container/dict/list/raw stores: kills container
                                                               * fields and globals/builtins valid; preserves
                                                               * exact_tp, type_ver, and shape */
#define MJ_HEAP_SHAPES      ((uint8_t)_PyJIT_HEAP_SHAPES)     /* InlineValues/managed-dict shape transitions:
                                                               * kills shape; preserves exact_tp and type_ver */
#define MJ_HEAP_PYTHON      ((uint8_t)_PyJIT_HEAP_PYTHON)     /* arbitrary Python, draining close, type writes:
                                                               * kills type_ver, shape, globals/builtins valid,
                                                               * and non-immutable exact_tp */
#define MJ_HEAP_ALL         ((uint8_t)(MJ_HEAP_CONTAINERS | MJ_HEAP_SHAPES | MJ_HEAP_PYTHON))

/* ---- Dominator tree, natural loops, and block IR cleanup (passes/dom.c) ---- */
extern int _PyMethodOpt_InsMayMutateHeap(const _PyJitIns *ins);
extern int _PyMethodOpt_CallMayMutateHeap(uint16_t op);
extern uint8_t _PyMethodOpt_InsHeapEffects(const _PyJitIns *ins);
extern uint8_t _PyMethodOpt_CallHeapEffects(uint16_t op);
extern void _PyMethodOpt_CompactBlockGuards(MJMethod *m, JitBlockId bid);
extern void _PyMethodOpt_DceBlock(MJMethod *m, JitBlockId bid);
/* Compute Cooper-Harvey-Kennedy immediate dominators; returns converged=true
 * on convergence, converged=false if the iteration budget was exhausted
 * (callers must check `.converged` and fail closed). */
extern JIT_MUST_USE JitConvergence _PyMethodOpt_DomComputeIdom(MJDomTree *dt,
                                                               int has_be);
extern int _PyMethodOpt_DomBuild(MJMethod *m, MJDomTree *dt, int flags);
extern uint64_t _PyMethodOpt_ComputeRoSlots(const MJMethod *m);

/* ---- Loop-invariant code motion (passes/licm.c) ---- */
extern void _PyMethodOpt_RedirectColdEdgesTo(MJMethod *m, uint32_t nb_scan,
                                             int32_t old_tgt, int32_t new_tgt);
extern int _PyMethodOpt_DomLicm(MJMethod *m, const MJDomTree *dt,
                                const MJDomFacts *in_f,
                                const MJDomFacts *out_f,
                                int32_t *licm_ph_of_hdr);

/* ---- RC elision and dominator-region virtual temps (passes/rc.c) ---- */
extern int _PyMethodOpt_OpWritesNonFrameMem(const _PyJitIns *ins);

/* ---- Frame-slot predicates, known-zero analysis, and dominator fact helpers ---- */
extern int _PyMethodOpt_InsResultIsUncounted(const _PyJitIns *ins);
/* True if predecessor block `p` reaches `bi` exclusively via MJ_TERM_BRANCH
 * succ[arm] (not via the opposite arm, any guard target, or any aux edge). */
extern int _PyMethodOpt_PredIsPureBranchArm(const MJMethod *m, JitBlockId p,
                                            uint32_t bi, int arm);
/* Single canonical known-zero temp-slot forward must-analysis (known_zero.c).
 * Consumed by both _PyMethodPass_SinkTempCopies (sink_copies.c) and
 * _PyMethodSnap_BuildPlan (snap.c); uses MJBlockEdge.depart_ins directly
 * for exact mid-block guard transfer, fails closed on non-convergence,
 * and verifies fixpoint convergence under debug/assert builds (V64). */
extern void _PyMethodOpt_KnownZeroTransferIns(const _PyJitIR *ir,
                                              const _PyJitIns *ins,
                                              int nfixed, uint64_t kz[2]);
extern uint64_t (*_PyMethodOpt_ComputeKnownZero(
    MJMethod *m, const uint8_t *reachable, uint32_t nb,
    int32_t w0_entry_block, const MJDomTree *dt_opt,
    int nfixed, int nslots))[2];
/* Prove that Frame.slots[slot] is overwritten/cleared inside block `b` from
 * `start_k` onward with zero intervening deopt guards (except an optional
 * proven-redundant `allow_guard_k`), raising ops, or frame-slot observers. */
extern int _PyMethodOpt_SlotConsumedBeforeGuard(const MJMethod *m,
                                                JitBlockId bid, int slot,
                                                uint32_t start_k,
                                                int32_t allow_guard_k,
                                                int32_t *out_load_k,
                                                int32_t *out_clear_k);
extern int _PyMethodEffects_RefCarriesOwned(const _PyJitIR *ir, _PyJitRef r);

extern MJSlotObjFact *_PyMethodOpt_DomFindObj(MJDomFacts *f, int slot,
                                              int create);
extern const MJSlotObjFact *_PyMethodOpt_DomFindObjConst(const MJDomFacts *f,
                                                         int slot);
extern _PyJitRef _PyMethodOpt_DomUnwrapAsObj(const _PyJitIR *ir, _PyJitRef r);
extern int _PyMethodOpt_DomExtractCmpConst(const _PyJitIR *ir,
                                           const _PyJitIns *ci,
                                           _PyJitRef *out_lhs,
                                           int64_t *out_imm);
extern int _PyMethodOpt_DomTransferBlock(MJMethod *m, JitBlockId bid,
                                         const MJDomFacts *in_f,
                                         MJDomFacts *out_f, int rewrite,
                                         int *out_used_in);
extern int _PyMethodOpt_DomFactsEmpty(const MJDomFacts *f);
extern void _PyMethodOpt_DomFilterGuardableFacts(MJDomFacts *f);
extern int _PyMethodOpt_DomEmitFactGuards(MJBlockEmit *be,
                                          const MJDomFacts *f,
                                          int32_t bail_bid);

/* Shared constant/field/condition helpers used across split pass TUs
 * (dom_facts.c, dom_proofs.c, fwd_slots.c, late_cleanup.c). */
extern _PyJitFactSet _PyMethodOpt_DomConstInsFacts(const MJMethod *m,
                                                   const _PyJitIns *ins,
                                                   const void **out_tp);
extern _PyJitFactSet _PyMethodOpt_DomImmediateWordFacts(int64_t bits,
                                                        const void **out_tp);
extern _PyJitFactSet _PyMethodOpt_DomFactImplies(uint8_t fact, const void *type,
                                                 const void **out_tp);
extern int _PyMethodOpt_DomFieldIsInit(uint16_t field);
extern _PyJitRef _PyMethodOpt_DomUnwrapBoolCond(const _PyJitIR *ir,
                                                _PyJitRef cond,
                                                int *out_invert);

/* True when ins produces a pointer into Frame.slots (potentially aliasing slot). */
static inline int
mj_is_frame_slot_addr(const _PyJitIns *ins)
{
    return ins->op == _PyJIT_OP_frame_SlotAddr ||
           (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots);
}

static inline int
mj_is_frame_slot_addr_for(const _PyJitIns *ins, int slot)
{
    return ins->op == _PyJIT_OP_frame_SlotAddr ||
           (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots &&
            (ins->imm < 0 || ins->imm == slot));
}

/* Built-in leaf types whose tp_dealloc never runs Python, releases the GIL,
 * or mutates frame/heap state. Delegates directly to shared IR predicates in
 * Python/jit/ir/ir.c. */
static inline bool
mj_type_is_safe_leaf(const void *tp)
{
    return _PyJitType_IsSafeLeafType((const PyTypeObject *)tp);
}

/* Mortal subset of mj_type_is_safe_leaf() (excluding immortal bool and NoneType). */
static inline bool
mj_type_is_mortal_safe_leaf(const void *tp)
{
    return _PyJitType_IsMortalLeafType((const PyTypeObject *)tp);
}

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_OPT_H */
