/*
 * Private concrete layout of MJBlock and low-level CFG edge/reference macros
 * shared exclusively by the Method-JIT CFG kernel owners: passes/cfg.c,
 * passes/dom.c, and passes/verify.c.
 *
 * Every other Method-JIT translation unit sees MJBlock as an incomplete opaque
 * type and queries or mutates blocks solely through _PyMethodCfg_* in
 * internal.h and pull iterators in cfg_iter.h, enforcing cfg_epoch, region
 * sealing, and auxiliary-edge synchronization at compile time.
 */

#ifndef Py_JIT_METHOD_CFG_IMPL_H
#define Py_JIT_METHOD_CFG_IMPL_H

#ifndef PYJIT_ALLOW_CFG_IMPL
#  error "method/cfg_impl.h is private to passes/{cfg,dom,verify}.c"
#endif

#include "internal.h"

#ifdef _PY_JIT_SUPPORTED

struct MJBlock {
    uint32_t id;
    /* >= 0 if this block is the entry of Python IR word py_word, else -1 */
    int32_t py_word;
    uint8_t is_cold;
    uint8_t has_body_gate;
    uint8_t has_viter_divert;    /* 1 => body-gate diversion routes through viter_divert_bid */
    uint8_t no_ext_entry;
    uint8_t ir_dirty;            /* 1 => block IR created or mutated since last compaction */
    uint8_t loop_depth;
    int16_t loop_id;
    int32_t viter_divert_bid;    /* valid when has_viter_divert == 1 */
    uint8_t wb_mask;
    uint8_t wb_uncounted_mask;
    uint8_t has_fast_ret;        /* 0=none, 1=single value, 2=2-tuple */
    uint8_t fast_drain_after;    /* 1 => emit post-fast-call drain & check */
    int8_t viter_mat_id;         /* >= 0 => viter materialization tramp block for vid */
    int8_t viter_hdr_id;         /* >= 0 => viter header/step block for vid */
    int16_t fast_ret_slot0;      /* tpl_slot for fast return value 0, or -1 */
    int16_t fast_ret_slot1;      /* tpl_slot for fast return value 1, or -1 */
    int32_t fast_t2_bid;         /* >= 0 => branch here on fast_mode == 2 */
    JitLocId term_loc;           /* terminator provenance (e.g. JIT_LOC_DRAIN resume) */
    uint64_t always_uncounted_slots;
    uint64_t always_int_slots;
    uint64_t always_float_slots;
    uint32_t annot_flags;
    uint8_t nsunk_copies;
    uint16_t sunk_dst[MJ_MAX_SUNK_COPIES];
    uint16_t sunk_src[MJ_MAX_SUNK_COPIES];

    /* Block-local linear SSA IR */
    _PyJitIR *ir;

    /* Side-exit targets for trace.Guard / checked MACHINE ops inside ir,
     * indexed by ins->snap (each entry is a block id in blocks) */
    int32_t *guard_targets;
    uint16_t nguards;
    uint16_t guards_cap;

    /* Terminator */
    MJTermKind term;
    int32_t succ[MJ_MAX_CASES];

    union {
        MJTermBranch branch;
        MJTermCases cases;
        MJTermJumpWarm jump_warm;
        MJTermTakeArgs take_args;
        MJTermSpendArgs spend_args;
        MJTermAllocInit alloc_init;
        MJTermMaterialize materialize;
        MJTermGenSuspend gen_suspend;
        MJTermGenReturn gen_return;
        MJTermExit exit;
        MJTermExitRaise exit_raise;
        MJTermDispatch dispatch;
    } u;
};

/* Single source of truth for all 6 auxiliary CFG edges on an MJBlock
 * (in addition to b->succ[0..nsucc) and b->guard_targets[0..nguards)).
 * X(enum_id, field_lvalue, active_cond) */
#define MJ_IS_DISPATCH(b) ((b)->term == MJ_TERM_EXIT_DISPATCH)

#define MJ_BLOCK_AUX_EDGES(b, X)                                              \
    X(MJ_AUX_FAST_T2, (b)->fast_t2_bid, 1)                                    \
    X(MJ_AUX_RET1,    (b)->u.dispatch.ret1_bid,                               \
      MJ_IS_DISPATCH(b) &&                                                    \
      ((b)->u.dispatch.fast_call || (b)->u.dispatch.leaf_call))               \
    X(MJ_AUX_RET2,    (b)->u.dispatch.ret2_bid,                               \
      MJ_IS_DISPATCH(b) && (b)->u.dispatch.fast_call)                         \
    X(MJ_AUX_TAIL_T2, (b)->u.dispatch.tail_t2_bid,                            \
      MJ_IS_DISPATCH(b) && (b)->u.dispatch.fast_call)                         \
    X(MJ_AUX_LEAF_FB, (b)->u.dispatch.leaf_fb_bid,                            \
      MJ_IS_DISPATCH(b) && (b)->u.dispatch.leaf_call)                         \
    X(MJ_AUX_DIVERT,  (b)->viter_divert_bid,                                  \
      (b)->has_body_gate && (b)->has_viter_divert)

/* Single exhaustive switch over MJTermRefLayout (no default: fallback) shared
 * by mutable mj_block_term_refs() and _PyMethodCfg_TermUses(). */
#define MJ_TERM_VISIT_REFS(b, EMIT)                                           \
    do {                                                                      \
        switch (mj_term_ref_layout((b)->term)) {                              \
            case MJ_REFS_NONE:                                                \
                break;                                                        \
            case MJ_REFS_BRANCH:                                              \
                EMIT((b)->u.branch.cond);                                     \
                break;                                                        \
            case MJ_REFS_CASES:                                               \
                for (int _ti = 0; _ti < (b)->u.cases.call_nargs; _ti++) {     \
                    EMIT((b)->u.cases.call_args[_ti]);                        \
                }                                                             \
                if ((b)->u.cases.call_out_slot != _PyJIT_NO_REF) {            \
                    EMIT((b)->u.cases.call_out_slot);                         \
                }                                                             \
                break;                                                        \
            case MJ_REFS_TAKE_ARGS:                                           \
                EMIT((b)->u.take_args.child);                                 \
                EMIT((b)->u.take_args.dst_off);                               \
                EMIT((b)->u.take_args.first);                                 \
                EMIT((b)->u.take_args.count);                                 \
                break;                                                        \
            case MJ_REFS_ALLOC_INIT:                                          \
                EMIT((b)->u.alloc_init.cls);                                  \
                break;                                                        \
            case MJ_REFS_GEN_SUSPEND:                                         \
                EMIT((b)->u.gen_suspend.value);                               \
                break;                                                        \
            case MJ_REFS_GEN_RETURN:                                          \
                EMIT((b)->u.gen_return.value);                                \
                break;                                                        \
            case MJ_REFS_EXIT_DISPATCH:                                       \
                EMIT((b)->u.dispatch.frame);                                  \
                if ((b)->u.dispatch.pc != _PyJIT_NO_REF) {                    \
                    EMIT((b)->u.dispatch.pc);                                 \
                }                                                             \
                break;                                                        \
        }                                                                     \
    } while (0)

/* Collect pointers to every live SSA _PyJitRef slot owned by b's terminator. */
static inline int
mj_block_term_refs(MJBlock *b, _PyJitRef **out)
{
    int n = 0;
#define MJ_TERM_EMIT_PTR(slot) (out[n++] = &(slot))
    MJ_TERM_VISIT_REFS(b, MJ_TERM_EMIT_PTR);
#undef MJ_TERM_EMIT_PTR
    assert(n <= MJ_MAX_TERM_REFS);
    return n;
}

/* Kernel-internal helper in passes/cfg.c (not exposed to passes). */
extern void _PyMethodCfg_ResetBlockTerm(MJBlock *b, MJTermKind term);

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_CFG_IMPL_H */
