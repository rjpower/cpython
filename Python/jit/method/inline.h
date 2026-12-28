/*
 * Shared plan and virtual-frame state (MJInlinePlan, MJInlineCtx) for the
 * small-callee inliner across inline_plan.c, inline_vframe.c, and
 * inline_call.c.
 *
 * Mode-0 callees have no observable side effects (or defer them into a
 * verified commit tail) so guard misses abort straight to the caller fallback
 * without modifying caller state; Mode-1 callees own virtual-frame slots and
 * materialize a real _PyInterpreterFrame lazily on cold exits.
 */

#ifndef Py_JIT_METHOD_INLINE_H
#define Py_JIT_METHOD_INLINE_H

#include "expand.h"

#ifdef _PY_JIT_SUPPORTED

#define MJ_INLINE_REF_RECIPE      _PyJIT_REF_RECIPE_BASE
#define MJ_INLINE_REF_VFRAME      _PyJIT_REF_VFRAME_BASE

/* Byte-calibrated MJInlinePlan budgets:
 * With native fast_call + MJFastCallPostKind covering Call.Exact,
 * Call.BoundExact, Call.Init, GetAttr.Property, Call.PolyExact, closures,
 * and megamorphic Call.Generic without interpreter bounces, non-loop callers
 * keep hot/cold code compact by declining bloated cold OOP callees while
 * continuing to inline tiny leaves, PEA scalar-replacement callees, leaf
 * loops, and sync-coro awaits. */
#define MJ_INLINE_TINY_HOT_BYTES          256u
#define MJ_INLINE_TINY_COLD_BYTES         512u
#define MJ_INLINE_NONLOOP_MAX_HOT_BYTES   896u
#define MJ_INLINE_NONLOOP_MAX_COLD_BYTES 1536u
#define MJ_INLINE_PEA_MAX_HOT_BYTES      2560u
#define MJ_INLINE_PEA_MAX_COLD_BYTES     4096u
#define MJ_INLINE_LOOP_MAX_HOT_BYTES     4096u
#define MJ_INLINE_LOOP_MAX_COLD_BYTES    6144u

static_assert(MJ_INLINE_REF_RECIPE >= _PyJIT_MAX_INS,
              "MJ_INLINE_REF_RECIPE must not overlap IR instruction refs");
static_assert(MJ_INLINE_REF_RECIPE + MAX_RECIPES <= MJ_INLINE_REF_VFRAME,
              "MJ_INLINE_REF_RECIPE range must not overlap MJ_INLINE_REF_VFRAME");
static_assert(MJ_INLINE_REF_VFRAME < _PyJIT_REF_SENTINEL_BASE,
              "MJ_INLINE_REF_VFRAME must not overlap pass sentinels");

typedef enum {
    MJ_INL_EXACT     = 0,
    MJ_INL_BOUND     = 1,
    MJ_INL_INIT      = 2,
    MJ_INL_PLAN      = 3,
    MJ_INL_BINARY    = 4,
    MJ_INL_PROPERTY  = 5,
    MJ_INL_GETITEM   = 6,
    MJ_INL_SYNC_CORO = 7,
} MJInlineCallKind;

static inline int
inl_call_kind_is_noncall(MJInlineCallKind k)
{
    return k == MJ_INL_BINARY || k == MJ_INL_PROPERTY || k == MJ_INL_GETITEM;
}

typedef struct {
    uint32_t w;
    uint16_t obj_slot;
    uint16_t val_slot;
    uint32_t type_version;
    uint32_t shape;
    uint32_t offset;
} MJInlineWrite;

typedef struct {
    const _PyCodeExec *exec;
    PyCodeObject *code;
    uint32_t func_version;
    uint32_t type_version;      /* Call.Init / Binary / Property / GetItem type version */
    uint32_t rhs_version;       /* Binary/Add.PyMethod rhs tp_version_tag */
    uint8_t rhs_kind;           /* Binary/Add.PyMethod rhs_kind (0=obj, 1=int, 2=float) */
    uint8_t bin_op;             /* Binary/Add.PyMethod NB_* op */
    uint8_t is_add;             /* 1 for Add.PyMethod, 0 for Binary.PyMethod */
    const void *fb_ptr;         /* Binary/Add.PyMethod or GetAttr.Property feedback entry */
    MJInlineCallKind call_kind;
    uint8_t use_owned;          /* 0=Mode 0 pure/2PC, 1=Mode 1 owned+materialize */
    uint8_t is_sync_coro;       /* 1=MJ_INL_SYNC_CORO (await coro() sync fast path) */
    uint8_t sync_coro_bind_kind;/* underlying EXACT/BOUND/PLAN kind for sync coro */
    uint32_t sync_coro_send_w;  /* caller Send.Gen/Generic word index */
    uint32_t sync_coro_done_w;  /* caller done target word after Send */
    uint16_t sync_coro_completed_slot; /* IR_A(caller_words[sync_coro_send_w]) */
    uint16_t sync_coro_slot;           /* IR_A(caller_words[call_w]) */
    uint16_t sync_coro_send_rcv_slot;  /* IR_B(caller_words[sync_coro_send_w]) */
    uint8_t self_present;
    uint8_t first_arg;
    uint8_t argc;               /* positional params of callee (co_argcount) */
    uint8_t kwonly_count;       /* keyword-only params of callee (co_kwonlyargcount) */
    uint8_t total_params;       /* argc + kwonly_count */
    uint8_t filled_args;        /* positional args supplied (incl. bound/init self) */
    uint8_t nkeywords;          /* keyword args supplied (0.._Py_CALL_BIND_KEYWORD_CAPACITY) */
    uint16_t keyword_dest[_Py_CALL_BIND_KEYWORD_CAPACITY];
    uint16_t default_mask;      /* positional slots filled from func->__defaults__ */
    uint8_t def_need;           /* minimum len(func->__defaults__) required */
    uint8_t snap_def_len;       /* expected len(func->__defaults__) */
    uint16_t kwonly_mask;       /* kwonly bits filled from func->__kwdefaults__ */
    uint32_t kwdef_dk_ver;      /* expected func->__kwdefaults__->ma_keys->dk_version */
    uint32_t kwdef_off[16];     /* byte offset in PyDictKeysObject for each kwonly bit */
    uint8_t nfreevars;          /* callee co_nfreevars */
    uint8_t ncellvars;          /* callee co_ncellvars */
    uint16_t free_base;         /* co_nlocalsplus - co_nfreevars */
    uint16_t nslots;
    uint16_t max_mat_slots;     /* max datastack slots needed to materialize chain */
    uint16_t max_tpl_slots;     /* peak EBB tpl slots needed by plan + nested callees */
    uint16_t nested_max_tpl_slots; /* max nested.max_tpl_slots across accepted nested calls */
    uint16_t hot_words;         /* sum of wlen for non-mat_only reachable words */
    uint16_t est_hot_bytes;     /* estimated native hot bytes for inlined body */
    uint16_t est_cold_bytes;    /* estimated native cold bytes (guards + mat stubs) */
    uint16_t nested_hot_bytes;  /* accumulated nested callee hot bytes */
    uint16_t nested_cold_bytes; /* accumulated nested callee cold bytes */
    uint32_t start_w;
    uint32_t ro_param_mask;     /* callee param slots (0..total_params-1) never written */
    uint8_t has_branches;
    uint8_t has_loop;
    uint32_t loop_hdr_w;
    uint32_t loop_back_w;
    uint8_t nreturns;
    uint8_t returns_tuple;      /* reachable Build.Tuple present for PEA */
    uint8_t caller_unpacks;     /* caller's next word unpacks / indexes dst_slot */
    uint8_t unlocks_pea;        /* 1 if callee unlocks PEA scalar replacement */
    uint8_t has_nested_init;    /* 1 if nested Call.Init present (depth-2 PEA) */
    uint8_t caller_in_loop;     /* 1 if root call site sits inside a caller loop */
    uint8_t tiny_caller;        /* 1 if root caller is a tiny wrapper (<= 16w) */
    uint8_t max_depth_used;

    uint8_t is_head[MJ_INLINE_MAX_WORDS];
    uint8_t wlen[MJ_INLINE_MAX_WORDS];
    uint8_t leader[MJ_INLINE_MAX_WORDS];
    uint8_t reach[MJ_INLINE_MAX_WORDS];
    uint8_t mat_only[MJ_INLINE_MAX_WORDS];
    uint16_t eff_handler[MJ_INLINE_MAX_WORDS];
    uint8_t is_nested_call[MJ_INLINE_MAX_WORDS];
    uint16_t nested_next_w[MJ_INLINE_MAX_WORDS];
    uint16_t nested_send_w[MJ_INLINE_MAX_WORDS];
    uint16_t nested_dst_slot[MJ_INLINE_MAX_WORDS];
    uint8_t is_builtin_call[MJ_INLINE_MAX_WORDS];
    uint8_t is_commit_tail[MJ_INLINE_MAX_WORDS];
    uint8_t vslot_touched[MJ_INLINE_MAX_SLOTS];
    uint8_t may_alloc;          /* 1 if any inlined word/call may allocate */
    uint8_t has_user_exc_handler; /* 1 if plan or any nested callee has reachable user exc handler */

    /* Straight-line commit tail (Mode 0, depth <= 2 inside Mode-1 parent) */
    int32_t commit_start_w;
    uint8_t commit_kind;        /* 0=AttrWrite.Shape, 1=deque.append, 2=deque.popleft */
    uint8_t nwrites;
    int32_t commit_call_w;      /* Call.DescriptorFast word for commit_kind 1/2 */
    MJInlineWrite writes[MJ_INLINE_MAX_WRITES];
    int32_t trailing_get_w;
    uint8_t trailing_is_poly;
    uint16_t trailing_dst;
    uint16_t trailing_obj;
    uint32_t trailing_tv;
    uint32_t trailing_shape;
    uint32_t trailing_offset;
    _PyFbPolySnap trailing_poly;
    uint16_t commit_ret_slot;
} MJInlinePlan;

typedef struct {
    uint32_t origin_cw;
    uint32_t resume_cw;
    int32_t  bid;
} MJMatDrainEntry;

typedef struct MJInlineCtx {
    MJMethod *m;
    MJInlinePlan *plan;
    int depth;
    struct MJInlineCtx *outer_ic; /* non-NULL for depth-1 Mode-1 inside Mode-1 outer */
    uint32_t root_call_w;
    uint32_t root_ret_w;
    uint16_t root_dst_slot;
    uint32_t outer_call_w;        /* nested call word inside outer_ic->plan->exec */
    uint32_t outer_ret_w;
    uint16_t outer_dst_slot;
    uint8_t mat_base_flags;       /* MJ_MAT_F_IS_INIT / FN_OWNED / BOUND_OWNED */
    uint8_t mode0_commit_done;    /* 1 => commit tail already committed into outer_ic */
    uint8_t mode0_commit_needs_drain;

    int32_t fallback_bid;
    int32_t merge_bid;
    int16_t ret_tpl_slot;
    _PyJitRef single_ret_val;
    uint8_t single_ret_set;

    int32_t word_bid[MJ_INLINE_MAX_WORDS];
    int32_t mat_resume_bid[MJ_INLINE_MAX_WORDS];
    int32_t mat_miss_bid[MJ_INLINE_MAX_WORDS];
    MJMatDrainEntry *mat_drains;
    uint16_t nmat_drains;
    uint16_t mat_drains_cap;

    _PyJitRef vslot[MJ_INLINE_MAX_SLOTS];
    int16_t vslot_tpl[MJ_INLINE_MAX_SLOTS];
    uint8_t vslot_needs_refdec[MJ_INLINE_MAX_SLOTS];
    uint8_t vslot_may_finalize[MJ_INLINE_MAX_SLOTS];
    uint64_t ebb_uncounted_vslots;
    uint64_t ebb_nofin_vslots;
    uint16_t vframe_tpl_base;
    uint32_t borrowed_param_mask; /* depth-0 Mode-1 ro params borrowed from caller locals */
    uint8_t borrowing_locked;     /* debug: assert no writes to borrowed params */

    _PyJitRef callee_func;
    int16_t func_tpl_slot;

    uint16_t *next_tpl_slot;
    const _PyCodeExec *const *ancestors;
    uint16_t loc_code_idx;        /* JitLocTable code index for plan->code */
    JitLocId loc_parent;          /* caller call-site JitLocId */
    uint32_t loc_cur_cw;          /* current callee word index for sub-block BeInit */
} MJInlineCtx;

static inline void
inl_be_init_cw(const MJInlineCtx *ic, MJBlockEmit *be, int32_t bid,
               uint32_t callee_cw, MJFramePhase phase, MJEbbState *ebb)
{
    _PyMethodJit_BeInit(be, ic->m, bid, ic->root_call_w, phase, ebb);
    if (ic->loc_code_idx != JIT_LOC_NO_CODE) {
        be->loc.cur.parent = ic->loc_parent;
        be->loc.cur.code = ic->loc_code_idx;
        be->loc.cur.cw = callee_cw;
        be->loc.cur.aux = JIT_LOC_NO_AUX;
        be->loc.cur.tpl = JIT_LOC_NO_TPL;
        be->loc.cur.macro = 0;
        be->loc.cur.kind = (uint8_t)(callee_cw != JIT_LOC_NO_CW
                                     ? JIT_LOC_BODY : JIT_LOC_SYNTHETIC);
        be->loc.cur.flags = 0;
        be->loc.id = JIT_LOC_NONE;
    }
}

static inline void
inl_be_init(const MJInlineCtx *ic, MJBlockEmit *be, int32_t bid,
            MJFramePhase phase, MJEbbState *ebb)
{
    inl_be_init_cw(ic, be, bid, ic->loc_cur_cw, phase, ebb);
}

static inline MJInlineCallKind
inl_plan_bind_kind(const MJInlinePlan *plan)
{
    return plan->call_kind == MJ_INL_SYNC_CORO
        ? (MJInlineCallKind)plan->sync_coro_bind_kind
        : plan->call_kind;
}

static inline int
inl_is_return_handler(const MJInlinePlan *plan, int h)
{
    if (plan->is_sync_coro) {
        return h == ROP_HANDLER_Return_Generator ||
               h == ROP_HANDLER_Return_GeneratorEmpty;
    }
    return h == ROP_HANDLER_Return_Empty;
}

static inline int16_t
inl_alloc_tpl(MJInlineCtx *ic)
{
    if (*ic->next_tpl_slot >= MJ_EBB_MAX_TPL) {
        ic->m->failed = 1;
        return 0;
    }
    uint16_t s = (*ic->next_tpl_slot)++;
    if ((uint32_t)s + 1u > ic->m->plan.max_tpl_slots) {
        ic->m->plan.max_tpl_slots = (uint32_t)s + 1u;
    }
    return (int16_t)s;
}

static inline void
inl_invalidate_ssa_cache(MJInlineCtx *ic)
{
    ic->callee_func = _PyJIT_NO_REF;
    ic->ebb_uncounted_vslots = 0;
    ic->ebb_nofin_vslots = 0;
    for (int s = 0; s < (int)ic->plan->nslots; s++) {
        ic->vslot[s] = _PyJIT_NO_REF;
    }
}

typedef enum {
    INL_CALL_Q_NONE = 0,
    INL_CALL_Q_HAS_SELF = 1,
    INL_CALL_Q_OPERANDS = 2,
    INL_CALL_Q_SELF_OPD = 3,
    INL_CALL_Q_ARG = 4,
} MJInlCallQueryKind;

static inline MJInlCallQueryKind
inl_call_query_kind(uint16_t op)
{
    if (op == _PyJIT_OP_frame_HasSelf) {
        return INL_CALL_Q_HAS_SELF;
    }
    if (op == _PyJIT_OP_frame_CallOperands) {
        return INL_CALL_Q_OPERANDS;
    }
    if (op == _PyJIT_OP_frame_SelfOperand) {
        return INL_CALL_Q_SELF_OPD;
    }
    if (op == _PyJIT_OP_frame_CallArg) {
        return INL_CALL_Q_ARG;
    }
    return INL_CALL_Q_NONE;
}

static inline int
inl_is_call_query_op(uint16_t op)
{
    return inl_call_query_kind(op) != INL_CALL_Q_NONE;
}

/* Single source of truth for builtin-call ROP arms supported by the small-callee
 * inliner. Shared between inline_plan.c (admission) and inline_vframe.c
 * (emission) so the planner can never admit a call arm that the emitter does
 * not explicitly lower. */
typedef enum {
    MJ_INL_BUILTIN_ARM_UNSUPPORTED   = 0,
    MJ_INL_BUILTIN_ARM_BOUND1        = 1,
    MJ_INL_BUILTIN_ARM_BOUND2        = 2,
    MJ_INL_BUILTIN_ARM_BOUND_METHOD2 = 3,
    MJ_INL_BUILTIN_ARM_BUILTIN_CLASS = 4,
    MJ_INL_BUILTIN_ARM_DESCR_FAST    = 5,
    MJ_INL_BUILTIN_ARM_BUILTIN_FAST  = 6,
} MJInlBuiltinCallArm;

static inline MJInlBuiltinCallArm
inl_classify_builtin_call_arm(int handler)
{
    switch (_PyIR_DeclaredArm(handler)) {
        case ROP_HANDLER_Call_Bound1:
            return MJ_INL_BUILTIN_ARM_BOUND1;
        case ROP_HANDLER_Call_Bound2:
            return MJ_INL_BUILTIN_ARM_BOUND2;
        case ROP_HANDLER_Call_BoundMethod2:
            return MJ_INL_BUILTIN_ARM_BOUND_METHOD2;
        case ROP_HANDLER_Call_BuiltinClass:
            return MJ_INL_BUILTIN_ARM_BUILTIN_CLASS;
        case ROP_HANDLER_Call_DescriptorFast:
        case ROP_HANDLER_Call_DescriptorFastKeywords:
            return MJ_INL_BUILTIN_ARM_DESCR_FAST;
        case ROP_HANDLER_Call_BuiltinFast:
        case ROP_HANDLER_Call_BuiltinFastKeywords:
            return MJ_INL_BUILTIN_ARM_BUILTIN_FAST;
        default:
            return MJ_INL_BUILTIN_ARM_UNSUPPORTED;
    }
}

static inline int
inl_tpl_arg_static_int(const uint64_t *opd, const int64_t *consts,
                       const _PyJitTplArg *a, int64_t *out)
{
    if (a->kind == _PyJIT_TPLARG_IMM) {
        *out = (int64_t)opd[a->index];
        return 1;
    }
    if (a->kind == _PyJIT_TPLARG_CONST) {
        *out = consts[a->index];
        return 1;
    }
    return 0;
}

/* ---- Inline profitability, admissibility, and CFG analysis (inline_plan.c) ---- */
extern int _PyMethodInline_AttrClassValueLive(uint32_t guard_tv,
                                              PyValueBorrow cv);
extern int _PyMethodInline_SnapshotFbField(const _PyFbHeader *fb,
                                           uint16_t field, int handler,
                                           int64_t *out_val);
extern int32_t _PyMethodInline_TplTrivialExitWord(const _PyJitTpl *t,
                                                  const uint64_t *opd,
                                                  const int64_t *consts,
                                                  uint32_t cw, uint32_t wlen,
                                                  int bi, int depth,
                                                  int allow_retire_ops);
extern int _PyMethodInline_TplBlockIsCleanRaise(const _PyJitTpl *t,
                                                const int64_t *consts,
                                                const uint64_t *opd, int bi,
                                                int depth, uint32_t *out_entry);
extern int _PyMethodInline_AnalyzeCalleeFromParts(
    const _PyIRWord *caller_words, uint32_t call_w, int call_handler,
    uint32_t fver, uint32_t type_ver, PyFunctionObject *known_func,
    const _PyFbCallee *ce, const _PyBindPlan *bp, const void *fb_ptr,
    int depth, int allow_owned, const _PyCodeExec *const *ancestors,
    MJInlinePlan *plan);
extern int _PyMethodInline_AnalyzeCallee(const _PyIRWord *caller_words,
                                         uint32_t call_w, int call_handler,
                                         int depth, int allow_owned,
                                         const _PyCodeExec *const *ancestors,
                                         MJInlinePlan *plan);

/* ---- Virtual-frame slot model and word expansion (inline_vframe.c) ---- */
extern _PyJitRef _PyMethodInline_GetCalleeFunc(MJInlineCtx *ic, MJBlockEmit *be);
extern _PyJitRef _PyMethodInline_ReadVSlot(MJInlineCtx *ic, MJBlockEmit *be,
                                           int slot);
extern void _PyMethodInline_WriteVSlot(MJInlineCtx *ic, MJBlockEmit *be,
                                       int slot, _PyJitRef val);
extern int _PyMethodInline_RefNeedsRefdec(MJBlockEmit *be, _PyJitRef v);
extern int _PyMethodInline_RefMayFinalize(MJBlockEmit *be, _PyJitRef v);
extern int32_t _PyMethodInline_NewMatBlock(MJInlineCtx *ic, uint32_t origin_cw,
                                           uint32_t resume_cw,
                                           uint32_t raise_entry,
                                           uint8_t extra_flags);
extern int32_t _PyMethodInline_GetMatResume(MJInlineCtx *ic, uint32_t cw,
                                            int is_miss);
extern int32_t _PyMethodInline_GetMatDrain(MJInlineCtx *ic, uint32_t origin_cw,
                                           uint32_t resume_cw);
extern int _PyMethodInline_EmitDrainGuard(MJInlineCtx *ic, MJBlockEmit *be,
                                          uint32_t origin_cw,
                                          uint32_t resume_cw);
extern int _PyMethodInline_CloseChainWithDrains(MJInlineCtx *ic, MJBlockEmit *be,
                                                uint32_t origin_cw,
                                                uint32_t resume_cw,
                                                const _PyJitRef *vals, int nvals,
                                                int has_pub, int dst_slot,
                                                _PyJitRef pub_val,
                                                int *out_did_close);
extern int32_t _PyMethodInline_ExpandWord(MJInlineCtx *ic, MJBlockEmit *be,
                                          uint32_t cw);
extern int _PyMethodInline_GuardUncounted(MJInlineCtx *ic, MJBlockEmit *be,
                                          _PyJitRef v);
extern int _PyMethodInline_GuardNotDying(MJBlockEmit *be, _PyJitRef v,
                                         int min_rc, int32_t fallback_bid);
extern int _PyMethodInline_GuardAsObject(MJBlockEmit *be, _PyJitRef word,
                                         int32_t fallback_bid,
                                         _PyJitRef *out_obj);
extern int _PyMethodInline_EmitAttrShapeGuard(MJInlineCtx *ic, MJBlockEmit *be,
                                              _PyJitRef obj_word, uint32_t tv,
                                              uint32_t shape, uint32_t offset,
                                              _PyJitRef *out_slot_base,
                                              _PyJitRef *out_slot_val);
extern int _PyMethodInline_EmitAttrPolyShapeGuard(MJInlineCtx *ic,
                                                  MJBlockEmit *be,
                                                  _PyJitRef obj_word,
                                                  const _PyFbPolySnap *ps,
                                                  _PyJitRef *out_slot_base);

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_INLINE_H */
