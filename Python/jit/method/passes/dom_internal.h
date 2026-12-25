/*
 * Private structures and cross-TU prototypes shared exclusively among the
 * Method-JIT dominator-fact optimization modules: dom_facts.c, dom_proofs.c,
 * dom_transfer.c, entry_adapters.c, retire_inline.c, and dom_opt.c.
 *
 * Defines the immutable-field fact set (MJDomInitSet), per-block forward
 * transfer state (MJDomBlockState), branch-edge refined facts (MJDomBranchOut),
 * and fast-call edge maps (MJFcMap). Public cross-pass APIs live in opt.h.
 */

#ifndef Py_JIT_METHOD_PASSES_DOM_INTERNAL_H
#define Py_JIT_METHOD_PASSES_DOM_INTERNAL_H

#include "opt.h"
#include "jit_simplify.h"

#ifdef _PY_JIT_SUPPORTED

typedef struct {
    int16_t  slot;        /* -1 for Frame/Thread-rooted, else Frame.slots[slot] */
    uint16_t base_field;  /* _PyJIT_FIELD_COUNT for 1-hop, else immutable 1st hop */
    uint16_t field;       /* immutable (init) 2nd-hop or 1-hop field */
    uint16_t cmp_op;      /* _PyJIT_OP_arith_{Eq,Ne,LtU} */
    uint64_t mask;        /* 0 = unmasked, nonzero = (val & mask) */
    uint64_t uval;        /* RHS constant */
} MJDomInitFact;

typedef struct {
    MJDomInitFact items[MJ_DOM_MAX_TRACKED];
    uint8_t       n;
    uint16_t      from_in_mask; /* bit i set iff items[i] inherited from block entry */
} MJDomInitSet;

typedef struct {
    uint32_t k;
    int32_t  guard_target;
} MJEpochCheck;

typedef struct {
    const MJMethod     *m;
    JitBlockId          bid;
    _PyJitIR           *ir;
    const MJDomFacts   *in_f;
    MJDomFacts          cur;
    MJDomInitSet        cur_init;
    uint8_t             use_init;
    uint8_t             frame_departed;
    _PyJitFactSet      *rf;
    const void        **rtp;
    uint8_t            *runc;
    uint8_t            *rfrom_in;
    uint8_t            *rdup_live;
    uint8_t            *rattr_borrowed;
    uint8_t            *rstatic_kind;   /* 1=static immutable PyTypeObject*, 2=PyMappingMethods* */
    int16_t            *rslot;
    uint16_t           *rgen;
    int16_t            *rtpl;
    uint16_t           *rtgen;
    uint16_t            slot_gen[MJ_DOM_MAX_SLOTS];
    uint16_t            tpl_gen[64];
    _PyJitRef           slot_src[MJ_DOM_MAX_SLOTS];
    _PyJitRef           tpl_src[64];
    uint64_t            in_slot_active;
    uint64_t            ro_slots;
    int16_t            *epoch_slot_io;
    MJEpochCheck        epoch_checks[MJ_DOM_MAX_EPOCH_CHECKS];
    uint8_t             nepoch_checks;
    uint8_t             in_gchk;
    uint8_t             in_bchk;
    uint8_t             in_gval;
    uint8_t             in_bval;
    uint8_t             has_mutable_rtp;
    uint8_t             has_dup_live;
    uint8_t             has_attr_borrowed;
    uint64_t            always_unc;
    uint64_t            always_int;
    uint64_t            always_flt;
    uint64_t            in_tpl_active;
} MJDomBlockState;

/* Edge-refined facts leaving a conditional MJ_TERM_BRANCH block along its
 * true (succ[0]) and false (succ[1]) edges. */
typedef struct {
    MJDomFacts   f_true;
    MJDomFacts   f_false;
    MJDomInitSet init_true;
    MJDomInitSet init_false;
    uint8_t      has_true;
    uint8_t      has_false;
} MJDomBranchOut;

typedef struct {
    uint32_t call_bi;
    uint32_t ret_bi;
} MJFcEdge;

typedef struct {
    MJFcEdge *edges;
    uint32_t  nedges;
    uint8_t  *is_fc_ret;
    int       has_fc_ret;
} MJFcMap;

/* ---- dom_facts.c ---- */
extern void mj_dom_clear_slot(MJDomFacts *f, int slot);
extern void mj_dom_clear_slots_mask(MJDomFacts *f, uint64_t written);
extern void mj_dom_mark_call_tentative(MJDomFacts *f, uint64_t ro_slots,
                                       uint64_t written, uint8_t eff);
extern void mj_dom_make_fc_tentative(MJDomFacts *f, uint64_t ro_slots);
extern void mj_dom_clear_heap(MJDomFacts *f, uint8_t eff);
extern void mj_dom_facts_meet(MJDomFacts *dst, const MJDomFacts *src);
extern int mj_dom_facts_equal(const MJDomFacts *a, const MJDomFacts *b);
extern void mj_dom_sync_slot_from_ref(MJDomFacts *cur, int slot,
                                      _PyJitFactSet fs, uint8_t uncounted,
                                      const void *exact_tp);
extern int mj_dom_init_find(const MJDomInitSet *s, int16_t slot,
                            uint16_t base_field, uint16_t field,
                            uint16_t cmp_op, uint64_t mask, uint64_t uval);
extern void mj_dom_init_add(MJDomInitSet *s, int16_t slot, uint16_t base_field,
                            uint16_t field, uint16_t cmp_op, uint64_t mask,
                            uint64_t uval);
extern void mj_dom_init_clear_slot(MJDomInitSet *s, int slot);
extern void mj_dom_init_clear_slots_mask(MJDomInitSet *s, uint64_t written);
extern void mj_dom_init_meet(MJDomInitSet *dst, const MJDomInitSet *src);
extern int mj_dom_init_equal(const MJDomInitSet *a, const MJDomInitSet *b);
extern int mj_dom_insert_epoch_checks(MJMethod *m, JitBlockId bid,
                                      uint16_t epoch_slot,
                                      const MJEpochCheck *checks,
                                      uint8_t nchecks);
extern void mj_dom_emit_save_epoch_be(MJBlockEmit *be, uint16_t epoch_slot);
extern int mj_dom_prepend_save_epoch(MJMethod *m, JitBlockId bid,
                                     uint16_t epoch_slot);

/* ---- dom_proofs.c ---- */
extern void mj_dom_bump_slot_gens(MJDomBlockState *st, uint64_t mask);
extern void mj_dom_init_home_srcs(MJDomBlockState *st);
extern void mj_dom_clear_dup_live(MJDomBlockState *st, uint32_t limit);
extern void mj_dom_clear_attr_borrowed(MJDomBlockState *st, uint32_t limit);
extern void mj_dom_set_rtp(MJDomBlockState *st, _PyJitRef r, const void *tp);
extern void mj_dom_clear_mutable_rtp(MJDomBlockState *st, uint32_t limit);
extern int mj_dom_ref_is_live_slot(const MJDomBlockState *st, _PyJitRef r);
extern int mj_dom_fact_query(const void *ctx, uint8_t fact, const void *type,
                             _PyJitRef v, int *out_from_in);
extern int mj_dom_cond_proven_true(const MJDomBlockState *st, _PyJitRef cond,
                                   int *out_from_in);
extern int mj_dom_cond_proven_false(const MJDomBlockState *st, _PyJitRef cond,
                                    int *out_from_in);
extern int mj_dom_arith_guard_check(MJDomBlockState *st, _PyJitRef cond,
                                    int record, int is_branch_edge,
                                    int *out_from_in);
extern int mj_dom_guard_matches_tentative(const MJDomBlockState *st, uint32_t k,
                                          _PyJitRef cond);
extern void mj_dom_promote_tentative(MJDomBlockState *st, uint32_t k,
                                     int *used_in);
extern void mj_dom_record_cond_facts(MJDomBlockState *st, _PyJitRef cond,
                                     int truth, int is_branch_edge);
extern void mj_dom_record_guard_facts(MJDomBlockState *st, _PyJitRef cond);

/* ---- dom_transfer.c ---- */
extern int mj_dom_transfer_block_ex(MJMethod *m, JitBlockId bid,
                                    const MJDomFacts *in_f, MJDomFacts *out_f,
                                    int rewrite, int *out_used_in,
                                    uint64_t ro_slots, int16_t *epoch_slot_io,
                                    const MJDomInitSet *in_init,
                                    MJDomInitSet *out_init,
                                    MJDomBranchOut *out_br);
extern int32_t mj_dom_facts_before_ins(MJMethod *m, JitBlockId bid,
                                       const MJDomFacts *start_f,
                                       uint32_t stop_k, uint64_t ro_slots,
                                       MJDomFacts *out_f);

/* ---- entry_adapters.c ---- */
extern void mj_dom_collect_fc_edges(const MJMethod *m, const MJDomTree *dt,
                                    MJFcMap *fc);
extern int mj_dom_mark_no_ext_entries(MJMethod *m, const MJDomTree *dt,
                                      const MJDomFacts *in_f,
                                      const MJDomInitSet *init_in,
                                      const uint8_t *used_cross,
                                      const int32_t *licm_ph_of_hdr,
                                      uint32_t licm_ph_len, const MJFcMap *fc,
                                      uint8_t *fc_has_ext);

/* ---- retire_inline.c ---- */
extern int mj_inline_hot_retire_fixed(MJMethod *m, const MJDomTree *dt,
                                      const MJDomFacts *in_f,
                                      uint8_t *used_cross, int *any_cross);

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_PASSES_DOM_INTERNAL_H */
