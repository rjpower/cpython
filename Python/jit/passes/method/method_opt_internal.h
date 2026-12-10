/* Private shared declarations for the method-JIT optimization passes
 * (Python/jit/passes/method/{dom,licm,rc,opt}.c).
 *
 * This header is visible ONLY inside Python/jit/passes/method/ via the
 * directory-scoped -I$(srcdir)/Python/jit/passes/method flag on method-pass
 * object rules. */

#ifndef Py_METHOD_OPT_INTERNAL_H
#define Py_METHOD_OPT_INTERNAL_H

#include "method_jit_internal.h"

#ifdef _PY_JIT_SUPPORTED

/* Dominator build flags (dom.c) */
#define MJ_DOM_F_IDOM         1
#define MJ_DOM_F_SUMMARY      2
#define MJ_DOM_F_COLD_REJOINS 4
#define MJ_DOM_F_LOOPS        8
#define MJ_DOM_F_FULL         (MJ_DOM_F_SUMMARY | MJ_DOM_F_COLD_REJOINS | MJ_DOM_F_LOOPS)

/* Cross-block dominator facts (shared between opt.c and licm.c) */
#define MJ_DOM_MAX_TRACKED    8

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
    uint8_t globals_checked;
    uint8_t builtins_checked;
    uint8_t globals_valid_ok;
    uint8_t builtins_valid_ok;
    uint8_t nobj;
    MJSlotObjFact obj[MJ_DOM_MAX_TRACKED];
} MJDomFacts;

/* ---- dom.c: dominator tree, natural loops, and block IR cleanup -------- */
extern int _PyMethodOpt_InsMayMutateHeap(const _PyJitIns *ins);
extern int _PyMethodOpt_CallMayMutateHeap(uint16_t op);
extern void _PyMethodOpt_CompactBlockGuards(MJBlock *b);
extern void _PyMethodOpt_DceBlock(_PyJitZone *zone, MJBlock *b);
extern void _PyMethodOpt_DomComputeIdom(MJDomTree *dt, int has_be);
extern int _PyMethodOpt_DomBuild(MJMethod *m, MJDomTree *dt, int flags);

/* ---- licm.c: loop-invariant code motion -------------------------------- */
extern void _PyMethodOpt_RedirectColdEdgesTo(MJMethod *m, uint32_t nb_scan,
                                             int32_t old_tgt, int32_t new_tgt);
extern int _PyMethodOpt_DomLicm(MJMethod *m, const MJDomTree *dt,
                                const MJDomFacts *in_f,
                                const MJDomFacts *out_f,
                                int32_t *licm_ph_of_hdr);

/* ---- rc.c: RC elision, dup/close cancellation, dom-region virtual temps */
extern int _PyMethodOpt_OpWritesNonFrameMem(const _PyJitIns *ins);
extern int _PyMethodOpt_ElideRc(MJMethod *m);
extern int _PyMethodOpt_Stage2TempsAndMoves(MJMethod *m, MJDomTree *shared_dt,
                                            int *out_reg_changed,
                                            int *out_move_changed);

/* ---- opt.c: frame-slot predicates & dominator fact helpers ------------- */
extern int _PyMethodOpt_OpCanObserveFrameSlots(const _PyJitIns *ins);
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
