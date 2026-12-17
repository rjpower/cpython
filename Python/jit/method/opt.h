/* Private shared declarations for the method-JIT optimization passes
 * (Python/jit/method/passes/{pass,dom,licm,rc,opt,pea}.c).
 *
 * This header is visible ONLY inside Python/jit/method/ via the
 * directory-scoped -I$(srcdir)/Python/jit/method flag on method-JIT
 * object rules. */

#ifndef Py_METHOD_OPT_INTERNAL_H
#define Py_METHOD_OPT_INTERNAL_H

#include "internal.h"
#include "jit_pipeline.h"

#ifdef _PY_JIT_SUPPORTED

/* Analyses tracked automatically by MJPassCtx */
enum {
    MJ_AN_DOM      = 1u << 0, /* shared MJDomTree (reach/summary/loops) */
    MJ_AN_DOM_IDOM = 1u << 1, /* idom[] computed on shared MJDomTree */
};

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
    MJ_PASS_ALL           = (1u << 11) - 1u,
};

typedef struct {
    MJDomTree dt;
    uint16_t  valid_an;
    int       any_changed;
    uint8_t   tuple_scanned;
    uint8_t   has_pea_cand;
    uint8_t   has_alloc_tuple;
    uint8_t   has_tuple_track;
} MJPassCtx;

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
extern int _PyMethodPass_ForIterIdx(MJMethod *m, MJPassCtx *ctx);
extern int _PyMethodPass_Pea(MJMethod *m, MJPassCtx *ctx);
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

/* Cross-block dominator facts (shared between opt.c and licm.c) */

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

/* Stratified heap-mutation effect bits (shared by dom.c, opt.c, licm.c).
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

/* ---- dom.c: dominator tree, natural loops, and block IR cleanup -------- */
extern int _PyMethodOpt_InsMayMutateHeap(const _PyJitIns *ins);
extern int _PyMethodOpt_CallMayMutateHeap(uint16_t op);
extern uint8_t _PyMethodOpt_InsHeapEffects(const _PyJitIns *ins);
extern uint8_t _PyMethodOpt_CallHeapEffects(uint16_t op);
extern int _PyMethodOpt_TypeIsImmutableClass(const void *tp_ptr);
extern void _PyMethodOpt_CompactBlockGuards(MJBlock *b);
extern void _PyMethodOpt_DceBlock(_PyJitZone *zone, MJBlock *b);
/* Compute Cooper-Harvey-Kennedy immediate dominators; returns 1 on convergence,
 * 0 if the iteration budget was exhausted (callers must fail closed). */
extern int _PyMethodOpt_DomComputeIdom(MJDomTree *dt, int has_be);
extern int _PyMethodOpt_DomBuild(MJMethod *m, MJDomTree *dt, int flags);
extern uint64_t _PyMethodOpt_ComputeRoSlots(const MJMethod *m);

/* ---- licm.c: loop-invariant code motion -------------------------------- */
extern void _PyMethodOpt_RedirectColdEdgesTo(MJMethod *m, uint32_t nb_scan,
                                             int32_t old_tgt, int32_t new_tgt);
extern int _PyMethodOpt_DomLicm(MJMethod *m, const MJDomTree *dt,
                                const MJDomFacts *in_f,
                                const MJDomFacts *out_f,
                                int32_t *licm_ph_of_hdr);

/* ---- rc.c: RC elision, dup/close cancellation, dom-region virtual temps */
extern int _PyMethodOpt_OpWritesNonFrameMem(const _PyJitIns *ins);

/* ---- opt.c: frame-slot predicates & dominator fact helpers ------------- */
extern int _PyMethodOpt_InsResultIsUncounted(const _PyJitIns *ins);
extern int _PyMethodOpt_OpCanObserveFrameSlots(const _PyJitIns *ins);
extern int _PyMethodOpt_RawMemCanWriteFrameSlots(const _PyJitIR *ir,
                                                 const _PyJitIns *ins);
/* Prove that Frame.slots[slot] is overwritten/cleared inside block `b` from
 * `start_k` onward with zero intervening deopt guards (except an optional
 * proven-redundant `allow_guard_k`), raising ops, or frame-slot observers. */
extern int _PyMethodOpt_SlotConsumedBeforeGuard(const MJBlock *b, int slot,
                                                uint32_t start_k,
                                                int32_t allow_guard_k,
                                                int32_t *out_load_k,
                                                int32_t *out_clear_k);

static inline int
_PyMethodOpt_InsCanWriteFrameSlots(const _PyJitIR *ir,
                                   const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (_PyJitOp_IsRawMem(op)) {
        return _PyJitOp_IsStore(op)
            ? _PyMethodOpt_RawMemCanWriteFrameSlots(ir, ins)
            : 0;
    }
    if (_PyJitOp_IsTplSlot(op)) {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        if (!_PyJitOp_IsStore(op) || ins->field != _PyJIT_FIELD_Frame_slots) {
            return 0;
        }
        if (ir != NULL && ins->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
            if (base < ir->nins && _PyJit_Ops[ir->ins[base].op].new_frame != 0) {
                return 0;
            }
        }
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->pure || info->effects == 0) {
        return 0;
    }
    if (_PyJitOp_IsLinkWriter(op) &&
        info->reentry == _PyJIT_REENTRY_NONE &&
        (info->effects & ~_PyJIT_EFFECT_writes) == 0) {
        return 0;
    }
    if (op == _PyJIT_OP_own_Close &&
        (ins->imm & _PyJIT_CLOSE_NODRAIN) != 0) {
        return 0;
    }
    if (info->reentry >= _PyJIT_REENTRY_DRAINS ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_releases)) != 0 ||
        info->binds_args || info->dead_frame) {
        return 1;
    }
    return (info->effects & _PyJIT_EFFECT_writes) != 0 &&
           _PyJitOp_WritesField(op, _PyJIT_FIELD_Frame_slots);
}
extern MJSlotObjFact *_PyMethodOpt_DomFindObj(MJDomFacts *f, int slot,
                                              int create);
extern const MJSlotObjFact *_PyMethodOpt_DomFindObjConst(const MJDomFacts *f,
                                                         int slot);
extern _PyJitRef _PyMethodOpt_DomUnwrapAsObj(const _PyJitIR *ir, _PyJitRef r);
extern int _PyMethodOpt_DomExtractCmpConst(const _PyJitIR *ir,
                                           const _PyJitIns *ci,
                                           _PyJitRef *out_lhs,
                                           int64_t *out_imm);
extern int _PyMethodOpt_DomTransferBlock(MJMethod *m, MJBlock *b,
                                         const MJDomFacts *in_f,
                                         MJDomFacts *out_f, int rewrite,
                                         int *out_used_in);
extern int _PyMethodOpt_DomFactsEmpty(const MJDomFacts *f);
extern void _PyMethodOpt_DomFilterGuardableFacts(MJDomFacts *f);
extern int _PyMethodOpt_DomEmitFactGuards(MJBlockEmit *be,
                                          const MJDomFacts *f,
                                          int32_t bail_bid);

#endif  /* _PY_JIT_SUPPORTED */
#endif  /* !Py_METHOD_OPT_INTERNAL_H */
