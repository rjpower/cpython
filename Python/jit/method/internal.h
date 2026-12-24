/*
 * Shared CFG, IR-builder, and unit-metadata types bridging Method JIT planning,
 * template/inline expansion, optimization passes, and codegen. Defines
 * MJMethod, MJBlock, MJEbbState, MJBlockEmit, MJWordInfo, and cross-module
 * helper prototypes.
 *
 * Guard indices stay paired 1:1 with b->ir->snaps and auxiliary cold/resume
 * edges must be visited through MJ_BLOCK_AUX_EDGES so CFG transformations keep
 * every target valid. Public JIT-core entry points live in api/jit_method.h.
 */

#ifndef Py_JIT_METHOD_INTERNAL_H
#define Py_JIT_METHOD_INTERNAL_H

#include "pycore_fb_poly.h"
#include "pycore_ir.h"
#include "pycore_jit.h"
#include "jit_ir.h"
#include "jit_loc.h"
#include "jit_rewrite.h"
#include "jit_annot.h"
#include "jit_method.h"
#include "jit_method_target.h"
#include "jit_target.h"
#include "jit_zone.h"
#include "policy.h"
#include "effects.h"

#ifdef _PY_JIT_SUPPORTED

/* Provenance of a trace.Const instruction in Method-JIT IR, stored in
 * ins->field (unused by trace.Const). Distinguishes raw non-object bits,
 * immortal process-lifetime objects, and pinned/code-rooted heap objects so
 * optimization passes never dereference untyped raw bits or sniff runtime
 * refcounts on unowned feedback pointers. */
typedef enum {
    MJ_CONST_IMMEDIATE = 0, /* raw scalar/ptr or inline int/float/index/NULL */
    MJ_CONST_IMMORTAL  = 1, /* proven _Py_IsImmortal(o): process lifetime, uncounted */
    MJ_CONST_PINNED    = 2, /* non-immortal PyObject* pinned/code-rooted: never uncounted */
} MJConstOrigin;

/* Zone-backed provenance registry of non-immortal heap objects referenced
 * during a Method-JIT compilation attempt. */
typedef struct {
    PyObject **objs;
    uint32_t   count;
    uint32_t   cap;
} MJKeepalive;

/* Canonical terminator effect flags (single source of truth across passes). */
typedef enum {
    MJ_TE_READS_ALL     = 1u << 0,  /* reads/observes arbitrary frame slots */
    MJ_TE_WRITES_ALL    = 1u << 1,  /* may write arbitrary frame slots */
    MJ_TE_WRITES_CALLER = 1u << 2,  /* TAKE_ARGS: NULLs non-local caller slots */
    MJ_TE_RUNS_PYTHON   = 1u << 3,  /* may run arbitrary Python / reenter */
    MJ_TE_MAY_RAISE     = 1u << 4,  /* may raise a Python exception */
    MJ_TE_MAY_DEOPT     = 1u << 5,  /* exits/deopts to interpreter or miss */
    MJ_TE_ALLOCATES     = 1u << 6,  /* may allocate Python objects */
    MJ_TE_MAY_DEALLOC   = 1u << 7,  /* may invoke C tp_dealloc / close owners */
    MJ_TE_LEAVES_FRAME  = 1u << 8,  /* leaves compiled frame (exit/suspend/return/dispatch) */
    MJ_TE_DYNAMIC_CALL  = 1u << 9,  /* CASES: derive fine-grained effects from call_op */
    MJ_TE_READS_TPL     = 1u << 10, /* may read tpl_slots (MATERIALIZE / EXIT_DISPATCH) */
    MJ_TE_PURE_EXIT     = 1u << 11, /* pure tail exit (INTERPRET / MISS / RAISE / REDIRECT) */
} MJTermEffectBits;

typedef enum {
    MJ_TERM_SUCC_FIXED = 0, /* exact nsucc = nsucc_min */
    MJ_TERM_SUCC_CASES = 1, /* nsucc = b->u.cases.ncases within [min, max] */
} MJTermSuccKind;

typedef enum {
    MJ_TERM_EW_NONE = 0,     /* no per-edge tpl_slot defs */
    MJ_TERM_EW_CASES,        /* CASES: succ[i] defines payload_slot[i] / second_slot[i] */
    MJ_TERM_EW_ALLOC_RESULT, /* ALLOC_INIT: succ[0] defines result_slot, succ[1] none */
} MJTermEdgeWriteKind;

/* Exhaustive SSA ref-layout descriptor for every MJTermKind enumerator.
 * Declared alongside successor/effect metadata in MJ_TERM_TABLE so adding a
 * terminator kind without declaring its SSA ref layout is a compile error. */
typedef enum {
    MJ_REFS_NONE = 0,
    MJ_REFS_BRANCH,
    MJ_REFS_CASES,
    MJ_REFS_TAKE_ARGS,
    MJ_REFS_ALLOC_INIT,
    MJ_REFS_GEN_SUSPEND,
    MJ_REFS_GEN_RETURN,
    MJ_REFS_EXIT_DISPATCH,
} MJTermRefLayout;

#define MJ_TERM_ROW_8(X, kind, name, skind, smin, smax, eff, ew, lowered, refs) \
    X(kind, name, skind, smin, smax, eff, ew, lowered)
#define MJ_TERM_ROW_9(X, kind, name, skind, smin, smax, eff, ew, lowered, refs) \
    X(kind, name, skind, smin, smax, eff, ew, lowered, refs)

/* Canonical X-macro table covering every MJTermKind enumerator.
 * ROW(X, kind, name, succ_kind, nsucc_min, nsucc_max, effects, edge_write,
 *     lowered_before_emit, ref_layout) */
#define MJ_TERM_TABLE(ROW, X)                                                 \
    ROW(X, MJ_TERM_NONE,           "none",           MJ_TERM_SUCC_FIXED, 0, 0,\
      0u,                                                                     \
      MJ_TERM_EW_NONE, 0, MJ_REFS_NONE)                                       \
    ROW(X, MJ_TERM_JUMP,           "jump",           MJ_TERM_SUCC_FIXED, 1, 1,\
      0u,                                                                     \
      MJ_TERM_EW_NONE, 0, MJ_REFS_NONE)                                       \
    ROW(X, MJ_TERM_BRANCH,         "branch",         MJ_TERM_SUCC_FIXED, 2, 2,\
      0u,                                                                     \
      MJ_TERM_EW_NONE, 0, MJ_REFS_BRANCH)                                     \
    ROW(X, MJ_TERM_CASES,          "cases",          MJ_TERM_SUCC_CASES, 1,   \
      MJ_MAX_CASES,                                                           \
      MJ_TE_DYNAMIC_CALL,                                                     \
      MJ_TERM_EW_CASES, 1, MJ_REFS_CASES)                                     \
    ROW(X, MJ_TERM_JUMP_WARM,      "jump_warm",      MJ_TERM_SUCC_FIXED, 1, 1,\
      MJ_TE_READS_ALL | MJ_TE_MAY_DEOPT,                                      \
      MJ_TERM_EW_NONE, 0, MJ_REFS_NONE)                                       \
    ROW(X, MJ_TERM_TAKE_ARGS,      "take_args",      MJ_TERM_SUCC_FIXED, 1, 1,\
      MJ_TE_READS_ALL | MJ_TE_WRITES_CALLER,                                  \
      MJ_TERM_EW_NONE, 1, MJ_REFS_TAKE_ARGS)                                  \
    ROW(X, MJ_TERM_SPEND_ARGS,     "spend_args",     MJ_TERM_SUCC_FIXED, 1, 1,\
      MJ_TE_READS_ALL | MJ_TE_WRITES_ALL | MJ_TE_MAY_DEALLOC,                 \
      MJ_TERM_EW_NONE, 1, MJ_REFS_NONE)                                       \
    ROW(X, MJ_TERM_ALLOC_INIT,     "alloc_init",     MJ_TERM_SUCC_FIXED, 2, 2,\
      MJ_TE_READS_ALL | MJ_TE_WRITES_ALL | MJ_TE_RUNS_PYTHON |                \
      MJ_TE_MAY_RAISE | MJ_TE_ALLOCATES | MJ_TE_MAY_DEALLOC,                  \
      MJ_TERM_EW_ALLOC_RESULT, 1, MJ_REFS_ALLOC_INIT)                         \
    ROW(X, MJ_TERM_MATERIALIZE,    "materialize",    MJ_TERM_SUCC_FIXED, 0, 0,\
      MJ_TE_READS_ALL | MJ_TE_WRITES_ALL | MJ_TE_RUNS_PYTHON |                \
      MJ_TE_MAY_DEOPT | MJ_TE_MAY_DEALLOC | MJ_TE_LEAVES_FRAME |              \
      MJ_TE_READS_TPL,                                                        \
      MJ_TERM_EW_NONE, 0, MJ_REFS_NONE)                                       \
    ROW(X, MJ_TERM_GEN_SUSPEND,    "gen_suspend",    MJ_TERM_SUCC_FIXED, 0, 0,\
      MJ_TE_READS_ALL | MJ_TE_WRITES_ALL | MJ_TE_RUNS_PYTHON |                \
      MJ_TE_MAY_DEALLOC | MJ_TE_LEAVES_FRAME,                                 \
      MJ_TERM_EW_NONE, 0, MJ_REFS_GEN_SUSPEND)                                \
    ROW(X, MJ_TERM_GEN_RETURN,     "gen_return",     MJ_TERM_SUCC_FIXED, 0, 0,\
      MJ_TE_READS_ALL | MJ_TE_WRITES_ALL | MJ_TE_RUNS_PYTHON |                \
      MJ_TE_MAY_DEALLOC | MJ_TE_LEAVES_FRAME,                                 \
      MJ_TERM_EW_NONE, 0, MJ_REFS_GEN_RETURN)                                 \
    ROW(X, MJ_TERM_EXIT_INTERPRET, "exit_interpret", MJ_TERM_SUCC_FIXED, 0, 0,\
      MJ_TE_READS_ALL | MJ_TE_MAY_DEOPT | MJ_TE_LEAVES_FRAME |                \
      MJ_TE_PURE_EXIT,                                                        \
      MJ_TERM_EW_NONE, 0, MJ_REFS_NONE)                                       \
    ROW(X, MJ_TERM_EXIT_MISS,      "exit_miss",      MJ_TERM_SUCC_FIXED, 0, 0,\
      MJ_TE_READS_ALL | MJ_TE_MAY_DEOPT | MJ_TE_LEAVES_FRAME |                \
      MJ_TE_PURE_EXIT,                                                        \
      MJ_TERM_EW_NONE, 0, MJ_REFS_NONE)                                       \
    ROW(X, MJ_TERM_EXIT_RAISE,     "exit_raise",     MJ_TERM_SUCC_FIXED, 0, 0,\
      MJ_TE_READS_ALL | MJ_TE_MAY_RAISE | MJ_TE_MAY_DEOPT |                   \
      MJ_TE_LEAVES_FRAME | MJ_TE_PURE_EXIT,                                   \
      MJ_TERM_EW_NONE, 0, MJ_REFS_NONE)                                       \
    ROW(X, MJ_TERM_EXIT_REDIRECT,  "exit_redirect",  MJ_TERM_SUCC_FIXED, 0, 0,\
      MJ_TE_READS_ALL | MJ_TE_MAY_DEOPT | MJ_TE_LEAVES_FRAME |                \
      MJ_TE_PURE_EXIT,                                                        \
      MJ_TERM_EW_NONE, 0, MJ_REFS_NONE)                                       \
    ROW(X, MJ_TERM_EXIT_DISPATCH,  "exit_dispatch",  MJ_TERM_SUCC_FIXED, 0, 0,\
      MJ_TE_READS_ALL | MJ_TE_WRITES_ALL | MJ_TE_RUNS_PYTHON |                \
      MJ_TE_MAY_DEOPT | MJ_TE_MAY_DEALLOC | MJ_TE_LEAVES_FRAME |              \
      MJ_TE_READS_TPL,                                                        \
      MJ_TERM_EW_NONE, 0, MJ_REFS_EXIT_DISPATCH)

#define MJ_TERM_LIST(X)    MJ_TERM_TABLE(MJ_TERM_ROW_8, X)
#define MJ_TERM_LIST_EX(X) MJ_TERM_TABLE(MJ_TERM_ROW_9, X)

#define MJ_TERM_COUNT ((int)MJ_TERM_EXIT_DISPATCH + 1)

typedef struct {
    const char *name;
    uint8_t     succ_kind;
    uint8_t     nsucc_min;
    uint8_t     nsucc_max;
    uint16_t    effects;
    uint8_t     edge_write;
    uint8_t     lowered_before_emit;
} MJTermSpec;

typedef struct {
    _PyJitInsnEffects frame;       /* shared IR frame/reentry/dealloc/exit effects */
    uint8_t   heap_effects;        /* MJ_HEAP_* (_PyJIT_HEAP_*) */
    uint8_t   writes_all_slots;    /* writes arbitrary slots (incl. temps/caller) */
    uint8_t   writes_local_slots;  /* writes local slots via Python/reentry */
    uint8_t   leaves_frame;        /* leaves compiled frame */
    uint8_t   is_pure_exit;        /* INTERPRET / MISS / RAISE / REDIRECT */
    uint64_t  tpl_reads;           /* bitmask of tpl_slots[0..63] read by terminator */
    uint64_t  tpl_defs_all;        /* union of tpl_slots[0..63] defined on succ edges */
} MJTermEffects;

extern const MJTermSpec _PyMethodTermSpec[MJ_TERM_COUNT];
extern void _PyMethodEffects_SummarizeTerm(const MJBlock *b, MJTermEffects *out);
extern uint64_t _PyMethodEffects_TermEdgeTplDefs(const MJBlock *b, int succ_idx);
extern int _PyMethodEffects_TermEdgeTplDefSlots(const MJBlock *b, int succ_idx,
                                                int16_t out[2]);
extern int _PyMethodEffects_TermNSucc(const MJBlock *b);

static inline const MJTermSpec *
mj_term_spec(MJTermKind term)
{
    assert((unsigned)term < (unsigned)MJ_TERM_COUNT);
    return &_PyMethodTermSpec[(unsigned)term];
}

static inline void
mj_term_effects(const MJBlock *b, MJTermEffects *out)
{
    _PyMethodEffects_SummarizeTerm(b, out);
}

static inline uint64_t
mj_term_edge_tpl_defs(const MJBlock *b, int succ_idx)
{
    return _PyMethodEffects_TermEdgeTplDefs(b, succ_idx);
}

static inline int
mj_term_nsucc(const MJBlock *b)
{
    return _PyMethodEffects_TermNSucc(b);
}

static inline MJConstOrigin
mj_const_origin(const _PyJitIns *ins)
{
    assert(ins != NULL && ins->op == _PyJIT_OP_core_Const);
    if (ins->field == (uint16_t)MJ_CONST_IMMORTAL) {
        return MJ_CONST_IMMORTAL;
    }
    if (ins->field == (uint16_t)MJ_CONST_PINNED) {
        return MJ_CONST_PINNED;
    }
    return MJ_CONST_IMMEDIATE;
}

/* Sentinel value in MJBlock.u.gen_suspend.state requesting direct C return
 * of u.gen_suspend.value in the ABI return register (after IR-lowered
 * generator suspend/return frame teardown). */
#define MJ_GEN_DIRECT_CRETURN UINT16_MAX

typedef struct MJCallPatchSite {
    uint8_t *call_at;             /* 5-byte 0xE8 rel32 site in caller code */
    const void *fallback;         /* cold fallback stub in caller cold_code */
    _PyCodeExec *callee;          /* non-owning; NULL once detached/unlinked */
    struct MJCallPatchSite *prev;
    struct MJCallPatchSite *next;
    uint8_t kind;                 /* MJCallPatchKind */
    uint8_t linked;               /* 1 iff linked in callee->jit_call_sites */
} MJCallPatchSite;

/* Modes for _PyMethodJit_EmitTuple2FastReturn */
typedef enum {
    MJ_T2_BUILD  = 0,  /* Build.Tuple(2) + Return.Empty */
    MJ_T2_CONST  = 1,  /* Return.Empty of constant exact 2-tuple */
    MJ_T2_UNPACK = 2,  /* General Return.Empty: guard exact 2-tuple, unpack, retire */
    MJ_T2_TAIL   = 3,  /* Tail-forwarded fast_entry_tuple2: (s0,s1) already owned, retire */
} MJTuple2RetMode;

/* Method JIT compilation tier */
typedef enum {
    MJ_TIER_BASELINE = _PyJIT_TIER_BASELINE,
    MJ_TIER_OPT      = _PyJIT_TIER_OPT,
} MJCompileTier;

/* Special hand-lowered handlers (unified descriptor table in special_calls.c). */
typedef enum {
    MJ_SPECIAL_NONE = 0,
    MJ_SPECIAL_JUMP_WARM,
    MJ_SPECIAL_START_FRAME,
    MJ_SPECIAL_RESUME_POLL,
    MJ_SPECIAL_CALL_POLY_EXACT,
    MJ_SPECIAL_UNPACK_TUPLE,
    MJ_SPECIAL_UNPACK_LIST,
    MJ_SPECIAL_UNPACK_GENERIC,
    MJ_SPECIAL_BINARY_GENERIC,
    MJ_SPECIAL_ADD_GENERIC,
    MJ_SPECIAL_FOR_ITER_GEN,
    MJ_SPECIAL_SEND_GEN,
    MJ_SPECIAL_YIELD,
    MJ_SPECIAL_RETURN_GENERATOR,
    MJ_SPECIAL_COUNT
} MJSpecialHandler;

typedef enum {
    MJ_SPCHK_NONE = 0,
    MJ_SPCHK_STATIC_TGT,        /* StaticTarget in [0, nwords) */
    MJ_SPCHK_START_FRAME,       /* StaticTarget in [0, nwords) && w + 1 < nwords */
    MJ_SPCHK_NEXT_WORD,         /* w + 1 < nwords */
    MJ_SPCHK_WORD_BOUNDS,       /* wlen > 0 && w + wlen <= nwords */
    MJ_SPCHK_SINGLE_WORD_NEXT,  /* wlen == 1 && w + 1 < nwords */
    MJ_SPCHK_UNPACK_COUNT,      /* wlen > 0 && w + wlen <= nwords && IR_A <= _PY_ROP_PARK */
    MJ_SPCHK_GENERIC_FALLBACK,  /* generic fallback (min_wlen or unpack count) + !cold_generic */
} MJSpecialCheckKind;

typedef struct MJMethod MJMethod;

typedef struct {
    uint16_t handlers[2];       /* up to 2 ROP_HANDLER_* arms (0 = unused) */
    uint8_t check_kind;         /* MJSpecialCheckKind */
    uint8_t is_generic_fb;      /* 1 = valid target of ExpandGenericFallback */
    uint8_t generic_min_wlen;   /* min wlen for generic fallback (0 = unpack count check) */
    int (*expand)(MJMethod *m, uint32_t w);
    int (*expand_generic)(MJMethod *m, uint32_t w, int32_t entry_bid,
                          uint8_t force_cold, int32_t due_bid);
} MJSpecialDesc;

extern const MJSpecialDesc _PyMethodJit_SpecialDescs[MJ_SPECIAL_COUNT];

/* Unified guard-fact parser shared by dom.c, opt.c, and licm.c. */
typedef enum {
    MJ_GFACT_NONE = 0,
    MJ_GFACT_GLOBALS_VALID,     /* globals_cell->valid != 0 */
    MJ_GFACT_BUILTINS_VALID,    /* builtins_cell->valid != 0 */
    MJ_GFACT_GLOBALS_DICT,      /* frame.funcobj.globals == compile_globals */
    MJ_GFACT_BUILTINS_DICT,     /* frame.funcobj.builtins == compile_builtins */
    MJ_GFACT_EXACT_TYPE,        /* obj.ob_type == tp (val_ref = unwrapped obj) */
    MJ_GFACT_TYPE_VERSION,      /* obj.ob_type.tp_version_tag == ver (val_ref = unwrapped obj) */
    MJ_GFACT_SHAPE,             /* InlineValues(obj).shape == shape (val_ref = unwrapped obj) */
    MJ_GFACT_FIELD_CONST,       /* (obj[.base_field].field [& mask]) <cmp_op> uval */
} MJGuardFactKind;

typedef struct {
    MJGuardFactKind kind;
    _PyJitRef val_ref;          /* unwrapped value ref for EXACT_TYPE / TYPE_VERSION / SHAPE / FIELD_CONST */
    uint64_t uval;              /* pointer (EXACT_TYPE), version/shape, or imm (FIELD_CONST) */
    uint64_t mask;              /* 0 = unmasked, nonzero = (val & mask) for FIELD_CONST */
    uint16_t field;             /* field id (or 2nd-hop field id) for FIELD_CONST */
    uint16_t base_field;        /* _PyJIT_FIELD_COUNT for 1-hop, else 1st-hop field id */
    uint16_t cmp_op;            /* _PyJIT_OP_arith_{Eq,Ne,LtU} for FIELD_CONST */
    uint8_t field_rep;          /* rep of loaded field for FIELD_CONST */
} MJGuardFact;

extern int _PyMethodOpt_ParseGuardFact(const MJMethod *m, const _PyJitIR *ir,
                                       _PyJitRef cond, MJGuardFact *out);

/* Frame lifecycle phase inside an MJBlockEmit. */
typedef enum {
    MJ_FRAME_LIVE = 0,          // frame is live; instr_ptr may be stale
    MJ_FRAME_IP_PUBLISHED,      // frame->instr_ptr == &words[py_word]
    MJ_FRAME_RETIRED,           // frame popped/retired; must not write instr_ptr
} MJFramePhase;

static inline _PyFbPolyKind
_PyJitOp_PolyKind(uint16_t op)
{
    switch (op) {
        case _PyJIT_OP_fb_PolyShape:
#ifdef Py_SHAPES
            return _PyFB_POLY_SHAPE;
#else
            return _PyFB_POLY_NONE;
#endif
        case _PyJIT_OP_fb_PolyInstance:
            return _PyFB_POLY_INSTANCE;
        case _PyJIT_OP_fb_PolyMethod:
            return _PyFB_POLY_METHOD;
        default:
            return _PyFB_POLY_NONE;
    }
}

/* Whether method-JIT template expansion may inline/fold this _PyJIT_LOWER_CALL
 * op instead of emitting an unconditional C call (so intra-word IP-publish
 * analysis must not assume it unconditionally publishes frame->instr_ptr). */
static inline int
_PyMethodJit_OpInlinesCall(uint16_t op)
{
    switch (op) {
        case _PyJIT_OP_frame_PushHead:
        case _PyJIT_OP_own_RetireFixed:
        case _PyJIT_OP_frame_HasSelf:
        case _PyJIT_OP_frame_CallOperands:
        case _PyJIT_OP_frame_SelfOperand:
        case _PyJIT_OP_frame_CallArg:
        case _PyJIT_OP_fb_RecordCallTarget:
            return 1;
        default:
            return _PyJitOp_IsInlineCases(op);
    }
}

static inline int
mj_call_writes_slots_directly(uint16_t op)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    return info->binds_args || info->dead_frame ||
           ((info->effects & _PyJIT_EFFECT_writes) != 0 &&
            _PyJitOp_WritesField(op, _PyJIT_FIELD_Frame_slots));
}

static inline int
mj_call_may_write_slots(uint16_t op)
{
    return (_PyJit_OpEffectAspects[op] & _PyJIT_EFF_WRITES_FRAME_SLOTS) != 0;
}

#define MJ_MAT_MAX_POST_CLOSES 16

typedef struct MJMatChain {
    struct MJMatChain *next;
    const _PyCodeExec *outer_exec;
    const _PyCodeExec *inner_exec;
    uint32_t outer_call_w;
    uint32_t outer_ret_w;
    uint16_t outer_return_slot;
    uint8_t outer_flags;
    uint8_t inner_flags;
    uint32_t inner_call_w;
    uint32_t inner_ret_w;
    uint16_t inner_return_slot;
    uint16_t inner_vframe_off;
    uint8_t has_pub;
    uint8_t npost_closes;
    uint16_t pub_dst_slot;
    uint16_t pub_val_off;
    uint16_t post_close_off[MJ_MAT_MAX_POST_CLOSES];
} MJMatChain;

static inline int
mj_mat_desc_pub_tpl_slot(const MJMatDesc *md)
{
    if (md == NULL || (md->flags & MJ_MAT_F_CHAIN) == 0) {
        return -1;
    }
    const MJMatChain *ch = (const MJMatChain *)(const void *)md->callee_exec;
    if (ch == NULL || !ch->has_pub) {
        return -1;
    }
    return (int)md->tpl_base + (int)ch->pub_val_off;
}

static inline int
mj_mat_desc_extra_tpl_slots(const MJMatDesc *md, int *out_slots, int cap)
{
    if (md == NULL || (md->flags & MJ_MAT_F_CHAIN) == 0) {
        return 0;
    }
    const MJMatChain *ch = (const MJMatChain *)(const void *)md->callee_exec;
    if (ch == NULL) {
        return 0;
    }
    int n = 0;
    if (ch->has_pub && n < cap) {
        out_slots[n++] = (int)md->tpl_base + (int)ch->pub_val_off;
    }
    for (uint8_t i = 0; i < ch->npost_closes && n < cap; i++) {
        out_slots[n++] = (int)md->tpl_base + (int)ch->post_close_off[i];
    }
    return n;
}

static inline int
mj_mat_desc_has_extra_tpl_slot(const MJMatDesc *md, int64_t slot)
{
    if (md == NULL || (md->flags & MJ_MAT_F_CHAIN) == 0) {
        return 0;
    }
    const MJMatChain *ch = (const MJMatChain *)(const void *)md->callee_exec;
    if (ch == NULL) {
        return 0;
    }
    if (ch->has_pub && slot == (int64_t)md->tpl_base + (int64_t)ch->pub_val_off) {
        return 1;
    }
    for (uint8_t i = 0; i < ch->npost_closes; i++) {
        if (slot == (int64_t)md->tpl_base + (int64_t)ch->post_close_off[i]) {
            return 1;
        }
    }
    return 0;
}

/* Map every MJTermKind to its MJTermRefLayout via an exhaustive switch
 * expanded from MJ_TERM_LIST_EX (no default:, so -Wswitch catches any
 * MJTermKind missing a ref-layout declaration). */
static inline MJTermRefLayout
mj_term_ref_layout(MJTermKind term)
{
    switch (term) {
#define MJ_TERM_REF_LAYOUT_CASE(kind, tname, skind, smin, smax, eff, ew, lowered, refs) \
        case (kind): return (refs);
        MJ_TERM_LIST_EX(MJ_TERM_REF_LAYOUT_CASE)
#undef MJ_TERM_REF_LAYOUT_CASE
    }
    assert(0 && "unhandled MJTermKind");
    return MJ_REFS_NONE;
}

/* Single exhaustive switch over MJTermRefLayout (no default: fallback) shared
 * by mutable mj_block_term_refs() and const-correct MJTermUseIter. */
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

/* Collect pointers to every live SSA _PyJitRef slot owned by b's terminator.
 * Single source of truth across Method-JIT passes, derived exhaustively from
 * MJ_TERM_LIST_EX's MJ_REFS_* column. */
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

/* Const-correct pull iterator over the SSA _PyJitRef values read by b's
 * terminator, backed by the same exhaustive MJ_TERM_VISIT_REFS dispatch. */
typedef struct {
    _PyJitRef refs[MJ_MAX_TERM_REFS];
    uint8_t   index;
    uint8_t   count;
} MJTermUseIter;

static inline MJTermUseIter
mj_term_uses(const MJBlock *b)
{
    MJTermUseIter it;
    it.index = 0;
    it.count = 0;
#define MJ_TERM_EMIT_VAL(slot) (it.refs[it.count++] = (slot))
    MJ_TERM_VISIT_REFS(b, MJ_TERM_EMIT_VAL);
#undef MJ_TERM_EMIT_VAL
    assert(it.count <= MJ_MAX_TERM_REFS);
    return it;
}

static inline int
mj_term_use_next(MJTermUseIter *it, _PyJitRef *out)
{
    if (it->index < it->count) {
        *out = it->refs[it->index++];
        return 1;
    }
    return 0;
}

static inline void
mj_erase_ins(_PyJitIR *ir, uint32_t k)
{
#if !defined(NDEBUG) || defined(Py_DEBUG)
    for (uint32_t j = k + 1; j < ir->nins; j++) {
        assert(ir->ins[j].keeper != (_PyJitRef)k);
    }
#endif
    ir->ins[k] = (_PyJitIns){
        .op = _PyJIT_OP_core_Const,
        .rep = _PyJIT_REP_I64,
        .nargs = 0,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .imm = 0,
    };
}

static inline void
mj_blk_erase_ins(MJBlock *b, uint32_t k)
{
    mj_erase_ins(b->ir, k);
    b->ir_dirty = 1;
}

static inline int
mj_ref_used_by_term(const MJBlock *b, _PyJitRef r)
{
    MJTermUseIter it = mj_term_uses(b);
    _PyJitRef tr;
    while (mj_term_use_next(&it, &tr)) {
        if (tr == r) {
            return 1;
        }
    }
    return 0;
}

static inline void
mj_replace_ref(MJBlock *b, _PyJitRef old_r, _PyJitRef new_r)
{
    b->ir_dirty = 1;
    _PyJitIR *ir = b->ir;
    for (uint32_t k = (uint32_t)old_r + 1; k < ir->nins; k++) {
        _PyJitIns *ins = &ir->ins[k];
        _PyJitRef *args = &ir->operands[ins->args];
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] == old_r) {
                args[i] = new_r;
            }
        }
        if (ins->keeper == old_r) {
            ins->keeper = new_r;
        }
    }
    _PyJitRef *refs[MJ_MAX_TERM_REFS];
    int n = mj_block_term_refs(b, refs);
    for (int i = 0; i < n; i++) {
        if (*refs[i] == old_r) {
            *refs[i] = new_r;
        }
    }
}

/* Remap every terminator SSA operand on block b using JitRemap.values[]
 * after JitIRCopy, _PyJitIR_CompactInPlace, or _PyJitIR_Split. */
static inline void
mj_block_remap(MJBlock *b, const JitRemap *remap)
{
    _PyJitRef *refs[MJ_MAX_TERM_REFS];
    int n = mj_block_term_refs(b, refs);
    for (int i = 0; i < n; i++) {
        if (*refs[i] < remap->old_n) {
            _PyJitRef mapped = _PyJitRemap_Value(remap, *refs[i]);
            assert(mapped != _PyJIT_NO_REF);
            *refs[i] = mapped;
        }
    }
}

/* Commit a JitIRCopy onto block b, preserving snapshot headers/frames and
 * remapping terminator operands in one step. */
static inline int
mj_block_commit_copy(MJBlock *b, JitIRCopy *cp)
{
    _PyJitIR *old_ir = b->ir;
    _PyJitIR *nir = _PyJitIRCopy_Commit(cp);
    if (nir == NULL) {
        return -1;
    }
    nir->snaps = old_ir->snaps;
    nir->nsnaps = old_ir->nsnaps;
    nir->snaps_cap = old_ir->snaps_cap;
    nir->frames = old_ir->frames;
    nir->nframes = old_ir->nframes;
    nir->frames_cap = old_ir->frames_cap;
    b->ir = nir;
    b->ir_dirty = 1;
    mj_block_remap(b, &cp->map);
    return 0;
}

extern int _PyMethodOpt_CompactBlockIR(_PyJitZone *zone, MJBlock *b);

#define MJ_DICT_CELL_INLINE_HASHES 4

struct MJWatchedDict;

/* Per-unit watched-dict invalidation flag cell for baked globals/builtins
 * (linked into per-interpreter _PyMJGlobalWatchState while live; owned by
 * MJUnitMeta).  Tracks the 64-bit hashes of exact-str keys baked from the
 * watched dict so mutating unrelated globals does not invalidate this unit. */
typedef struct MJDictCell {
    uint8_t valid;                      /* 1 while no watched key changed */
    uint32_t nhashes;
    uint32_t cap;
    Py_hash_t *hashes;                  /* inline_hashes or raw-malloc'd */
    Py_hash_t inline_hashes[MJ_DICT_CELL_INLINE_HASHES];
    struct MJWatchedDict *watched;      /* owning watched dict, or NULL */
    struct MJDictCell *prev;
    struct MJDictCell *next;
} MJDictCell;

typedef enum {
    MJ_BLK_ROLE_BODY = 0,
    MJ_BLK_ROLE_PROLOGUE,
    MJ_BLK_ROLE_LOOP_HEADER,
    MJ_BLK_ROLE_LOOP_BODY,
    MJ_BLK_ROLE_LOOP_LATCH,
    MJ_BLK_ROLE_GUARD_EXIT,
    MJ_BLK_ROLE_COLD_DEOPT,
    MJ_BLK_ROLE_EPILOGUE,
} MJBlockRole;

typedef struct {
    uint32_t bid;
    uint8_t  is_cold;
    uint8_t  role;          /* MJBlockRole */
    uint8_t  loop_depth;
    uint8_t  wb_mask;
    uint8_t  ncarry_in;
    uint8_t  nsunk_copies;
    uint16_t nguards;
    uint32_t off_start;     /* offset inside hot (if !is_cold) or cold (if is_cold) stream */
    uint32_t off_end;
    uint32_t annot_flags;   /* MJ_ANNOT_F_* */
} MJBlockAnnot;

typedef struct MJUnitAnnot {
    uint32_t nblocks;
    uint32_t nhot_blocks;
    uint32_t ncold_blocks;
    uint8_t  npinned;
    uint8_t  tier;
    uint16_t pinned_slots[MJ_MAX_PINNED_LOCALS];
    uint32_t dead_stores_elided;
    uint32_t const_guards_folded;
    uint32_t sunk_temp_copies;
    uint32_t rc_ops_elided;
    uint32_t pea_tuples_sunk;
    MJBlockAnnot *blocks;   /* PyMem_RawMalloc */
    JitUnitAnnot *shared;   /* shared target/annot.c spans, locs, and code names */
} MJUnitAnnot;

/* Compact runtime descriptor of an expanded virtual iterator loop stored on
 * MJUnitMeta so cold observer-switch fences inside viter loops can materialize
 * only the active virtual iterators on exit to the interpreter. */
typedef struct {
    uint8_t kind;            /* MJVirtualIterKind */
    uint8_t has_const_start;
    uint8_t slice_open_stop;
    uint8_t has_unpack2;
    int16_t it_slot;
    int16_t cur_slot;
    int16_t dst0_slot;
    int16_t dst1_slot;
    int16_t item_slot;
    int64_t const_start;
    int64_t const_stop;
} MJViterDesc;

/* Attached to unit->method_meta for diversion on word specialization changes */
typedef struct {
    uint32_t nwords;
    uint32_t *body_gate_off;    // UINT32_MAX if none
    uint32_t *divert_stub_off;  // UINT32_MAX if none
    uint32_t *gate_word;        // owning EBB head word for body_gate, or UINT32_MAX
    MJDictCell *globals_cell;   // watched f_globals cell (or NULL)
    MJDictCell *builtins_cell;  // watched f_builtins cell (or NULL)
    MJMatChain *mat_chains;     // nested Mode-1 materialization chains (or NULL)
    MJCallPatchSite *call_sites;// outgoing direct call rel32 patch sites (or NULL)
    uint32_t ncall_sites;
    MJViterDesc *viters;        // expanded virtual-iterator descriptors (or NULL)
    uint8_t nviters;
    uint32_t pea_tuples_sunk;   // non-escaping temp tuples sunk by PEA
    uint32_t dead_stores_elided;
    uint32_t const_guards_folded;
    uint32_t sunk_temp_copies;
    uint32_t rc_ops_elided;
    MJUnitAnnot *annot;         // opt-in native compiler annotations (NULL unless PYTHON_JIT_ANNOTATE=1)
} MJUnitMeta;

extern int _PyMethodRuntime_MaterializeViter(PyValue *slots,
                                             const MJViterDesc *vl);

typedef enum {
    MJ_VITER_ROLE_KIND_NONE = 0,
    MJ_VITER_ROLE_KIND_PROLOGUE_HEAD = 1,
    MJ_VITER_ROLE_KIND_PROLOGUE_CONSUMED = 2,
    MJ_VITER_ROLE_KIND_HEADER = 3,
    MJ_VITER_ROLE_KIND_UNPACK_CONSUMED = 4,
} MJViterRoleKind;

/* Strong 1-byte value type for per-word virtual-iterator roles so raw numeric
 * literals (0/1/2/3/4) cannot be assigned to or compared with viter_role. */
typedef struct {
    uint8_t kind; /* MJViterRoleKind */
} MJViterRole;

static_assert(sizeof(MJViterRole) == sizeof(uint8_t),
              "MJViterRole must remain 1 byte inside MJWordInfo");

#define MJ_VITER_ROLE_NONE              ((MJViterRole){MJ_VITER_ROLE_KIND_NONE})
#define MJ_VITER_ROLE_PROLOGUE_HEAD     ((MJViterRole){MJ_VITER_ROLE_KIND_PROLOGUE_HEAD})
#define MJ_VITER_ROLE_PROLOGUE_CONSUMED ((MJViterRole){MJ_VITER_ROLE_KIND_PROLOGUE_CONSUMED})
#define MJ_VITER_ROLE_HEADER            ((MJViterRole){MJ_VITER_ROLE_KIND_HEADER})
#define MJ_VITER_ROLE_UNPACK_CONSUMED   ((MJViterRole){MJ_VITER_ROLE_KIND_UNPACK_CONSUMED})

static inline int
mj_viter_role_eq(MJViterRole a, MJViterRole b)
{
    return a.kind == b.kind;
}

static inline int
mj_viter_role_is_none(MJViterRole r)
{
    return r.kind == MJ_VITER_ROLE_KIND_NONE;
}

/* External entry reasons for each head word in a Method-JIT unit.
 * Hot reasons emit entry trampolines in .hot; cold/recovery/leader-only
 * reasons keep valid exec->jit_entries[w] stubs in .cold (via shared_prologue)
 * so late trace exits, exception unwind, and interpreter handoff stay valid. */
typedef enum {
    MJ_ENTRY_FUNC        = 1u << 0, /* word 0 normal method entry */
    MJ_ENTRY_CALL_CONT   = 1u << 1, /* return after frame-pushing call or unlowered word */
    MJ_ENTRY_GEN_RESUME  = 1u << 2, /* Resume / post-Yield / post-Send / gen completion */
    MJ_ENTRY_OSR_LOOP    = 1u << 3, /* OSR loop header targeted by a Jump.Warm backedge */
    MJ_ENTRY_EXC_HANDLER = 1u << 4, /* exception handler landing pad (cold) */
    MJ_ENTRY_TRACE_EXIT  = 1u << 5, /* leader potentially exited to by a trace (cold) */
    MJ_ENTRY_LEADER_COLD = 1u << 6, /* other internal CFG leader / legal cold entry */
} MJEntryReason;

#define MJ_ENTRY_HOT_MASK \
    (MJ_ENTRY_FUNC | MJ_ENTRY_CALL_CONT | MJ_ENTRY_GEN_RESUME | MJ_ENTRY_OSR_LOOP)

/* Per-word compilation plan (populated once by plan.c) */
typedef struct {
    uint8_t is_head;
    uint8_t is_leader;
    uint8_t is_exc_handler;
    uint8_t lowered;            // 1 if natively lowered by method JIT, 0 if fallback
    uint8_t needs_gate;         // 1 if arm can change via specialization/start/resume
    uint8_t has_body_gate;      // 1 if this EBB head emits a body gate
    uint16_t handler;
    uint16_t miss_generic;      // generic handler for cold miss fallback, or 0
    uint32_t ebb_head;          // owning EBB head word (== w for heads/standalone)
    uint32_t ebb_next;          // next word merged into same EBB, or UINT32_MAX
    int32_t entry_block;        // block id for EBB head start, or -1 if merged/unlowered
    int32_t miss_block;         // cached cold MISS block id for this word, or -1
    int32_t interpret_block;    // cached cold INTERPRET block id for this word, or -1
    uint32_t gate_word;         // owning EBB head word whose body_gate covers this word
    uint32_t site_idx;          // index into unit->sites if Jump.Warm, else UINT32_MAX
    uint32_t tuple2_ret_w;        // paired Return.Empty word for Build.Tuple(2), else UINT32_MAX
    uint32_t tuple2_call_ret_w;   // paired Return.Empty word for Call.Exact/BoundExact, else UINT32_MAX
    uint32_t buf_set2d_w;         // paired SetItem.Generic word for fused Build.Tuple(2)+SetItem, else UINT32_MAX
    uint32_t buf_get2d_w;         // paired GetItem.Generic word for fused Build.Tuple(2)+GetItem, else UINT32_MAX
    uint32_t buf_lease_end_w;     // last SetItem.Generic word in a pure 2D buffer lease window, else UINT32_MAX
    uint8_t is_tuple2_const_ret;  // 1 if Return.Empty returns a constant exact 2-tuple
    uint8_t is_tuple2_unpack_ret; // 1 if Return.Empty needs dynamic 2-tuple unpack on fast_mode==2
    uint8_t buf_set2d_consumed;   // 1 if SetItem.Generic is fused with preceding Build.Tuple(2)
    uint8_t buf_in_lease_win;     // 1 if interior word of an enclosing buffer lease window
    uint8_t buf_2d_opt;           // 1 if expanded with Tier-2 2D buffer/memoryview fast path
    uint8_t in_loop;              // 1 if covered by a backward Jump.Warm loop span
    uint8_t inlined_call;         // 1 if this call word was framelessly inlined into the unit
    MJViterRole viter_role;
    int16_t viter_id;             // index into m->viters[] if !mj_viter_role_is_none(viter_role), else -1
} MJWordInfo;

typedef enum {
    MJ_VITER_NONE = 0,
    MJ_VITER_ENUM = 1,          /* for i, x in enumerate(seq[, start]): */
    MJ_VITER_ZIP2 = 2,          /* for (a, b) | pair in zip(seq1, seq2): */
    MJ_VITER_ADJ_ZIP = 3,       /* for (a, b) | pair in zip(seq[:-1], seq[1:]): */
    MJ_VITER_ENUM_ADJ_ZIP = 4,  /* for i, pair in enumerate(zip(seq[:-1], seq[1:])): */
    MJ_VITER_SLICE = 5,         /* for x in seq[start:stop]: */
} MJVirtualIterKind;

typedef struct {
    uint8_t kind;               /* MJVirtualIterKind */
    uint8_t has_unpack2;        /* 1 if for_w is immediately followed by Unpack(2) */
    uint8_t is_builtin_fn;      /* 1 if outer builtin resolved from builtins */
    uint8_t is_builtin_fn2;     /* 1 if inner builtin resolved from builtins */
    uint8_t has_const_start;    /* 1 if enumerate/slice start is compile-time int64 */
    uint8_t has_const_stop;     /* 1 if slice stop is compile-time int64 */
    uint8_t slice_open_stop;    /* 1 if slice stop is None */
    uint32_t prologue_w;        /* first word of prologue */
    uint32_t open_w;            /* IterOpen word */
    uint32_t for_w;             /* ForIter word */
    uint32_t unpack_w;          /* Unpack(2) word if has_unpack2, else UINT32_MAX */
    uint32_t body_start_w;      /* first word of loop body */
    uint32_t done_w;            /* exhaustion target word of ForIter */
    int16_t it_slot;            /* IterPair receiver slot */
    int16_t cur_slot;           /* IterPair cursor slot */
    int16_t item_slot;          /* ForIter item slot */
    int16_t dst0_slot;          /* Unpack(2) dst0 if has_unpack2, else -1 */
    int16_t dst1_slot;          /* Unpack(2) dst1 if has_unpack2, else -1 */
    int16_t seq1_slot;          /* primary source sequence slot */
    int16_t seq2_slot;          /* second sequence slot (ZIP2), else -1 */
    int16_t start_slot;         /* runtime start slot (2-arg ENUM non-const), else -1 */
    int64_t const_start;        /* compile-time start value (default 0) */
    int64_t const_stop;         /* compile-time stop value (SLICE) */
    int32_t header_bid;         /* entry block of for_w */
    int32_t step_bid;           /* post-tag-check header step entry block */
    int32_t body_entry_bid;     /* entry block of body_start_w */
    int32_t done_bid;           /* entry block of done_w */
    uint8_t expanded;           /* 1 once prologue+header expanded */
    uint8_t owns_seq2_capture;  /* 1 if ZIP2 seq2 is captured in owned it_slot pair */
    uint8_t owns_start_capture; /* 1 if ENUM dynamic start is captured in owned it_slot pair */
} MJVirtualIterLoop;

/* Whole-method compilation state (allocated on stack/zone during compile) */
/* Recognized pure single-class try/except handler for exception elision */
typedef struct {
    uint32_t try_start;
    uint32_t try_end;
    uint32_t target_w;      /* word immediately after ExceptLeave.Restore */
    int16_t  first_clear;   /* entry.slot - entry.lasti (error_clear_slots start) */
    int16_t  copy_dst;      /* >= 0 if single LocalRead.Bound before ExceptLeave */
    int16_t  copy_src;
    uint8_t  is_builtin;    /* 1 if exc_type resolved via builtins, 0 if module globals */
    PyTypeObject *exc_type; /* PyExc_KeyError / PyExc_AttributeError / PyExc_IndexError */
} MJTryHandlerInfo;

/* Pass return status for compile-budget exhaustion (negative so callers
 * propagate bailout cleanly without installing a partial compiled unit). */
#define MJ_PASS_BUDGET (-2)

/* Per-compile work and size budget enforced across expansion, dominator
 * analysis, and optimization passes (including under PYTHON_JIT=always). */
#define MJ_BUDGET_MAX_BLOCKS     8192u
#define MJ_BUDGET_MAX_DOM_BUILDS 48u
#define MJ_BUDGET_BASE_WORK      500000ULL
#define MJ_BUDGET_WORK_PER_WORD  1200ULL
#define MJ_BUDGET_MAX_WORK       4000000ULL

typedef struct {
    uint64_t work_left;
    uint32_t max_blocks;
    uint16_t dom_builds_left;
    uint8_t  exhausted;
    uint8_t  suspended; /* nonzero during debug-only self-checks */
} MJCompileBudget;

typedef struct {
    uint32_t nb;
    uint32_t root;
    uint8_t *reach;
    uint8_t *is_must_ext;
    uint8_t *is_cold_rejoin;
    uint8_t *cold_rejoin_safe;
    uint8_t *cold_rejoin_from_out;
    uint16_t *cold_rejoin_dom_k;
    int32_t *cold_rejoin_dom;
    uint8_t has_cold_dom_k;
    MJSlotSet *cold_kill_slots;
    uint8_t *cold_kill_heap;
    uint8_t *is_jw_hdr;
    uint32_t *pred_off;
    uint32_t *pred_edges;
    int32_t *rpo_idx;
    uint32_t *rpo_order;
    uint32_t nrpo;
    int32_t *idom;
    uint32_t *dom_pre;
    uint32_t *dom_post;
    uint32_t *euler_scratch;
    int32_t *loop_hdr;
    int16_t *loop_id_of_hdr;
    MJSlotSet *blk_writes_slot;
    uint8_t *blk_may_mutate_heap;
    MJSlotSet loop_writes_slot[MJ_DOM_MAX_LOOPS];
    uint8_t loop_may_mutate_heap[MJ_DOM_MAX_LOOPS];
    uint32_t nloops;
} MJDomTree;

/* O(1) dominance check using Euler-tour intervals (dom_pre/dom_post) when
 * populated by _PyMethodOpt_DomComputeIdom, falling back to an idom walk
 * if a caller constructed a minimal MJDomTree without Euler timestamps. */
static inline int
mj_dom_dominates(const MJDomTree *dt, uint32_t a, uint32_t b)
{
    if (a >= dt->nb || b >= dt->nb) {
        return 0;
    }
    if (a == b) {
        return 1;
    }
    if (dt->dom_pre != NULL) {
        uint32_t pa = dt->dom_pre[a];
        uint32_t pb = dt->dom_pre[b];
        return pa != 0 && pb != 0 &&
               pa <= pb && dt->dom_post[b] <= dt->dom_post[a];
    }
    int32_t cur = (int32_t)b;
    while (cur >= 0 && cur != (int32_t)a && cur != (int32_t)dt->root) {
        assert((uint32_t)cur < dt->nb);
        if ((uint32_t)cur >= dt->nb) {
            return 0;
        }
        int32_t next = dt->idom[cur];
        if (next == cur) {
            return 0;
        }
        cur = next;
    }
    return cur == (int32_t)a;
}

/* Explicit active region metadata for virtual iterators (MJ_REGION_VITER) and
 * 2D Py_buffer leases (MJ_REGION_LEASE). Populated by mj_cfg_sync_regions and
 * preserved across CFG mutations by mj_cfg_* so passes cannot accidentally
 * exit an active region without materialization or lease release. */
typedef enum {
    MJ_REGION_VITER = 0,
    MJ_REGION_LEASE = 1,
} MJRegionKind;

enum {
    MJ_REGION_TABLE_CAP = 32,
    MJ_REGION_TRAMP_CAP = 32,
};

typedef struct {
    MJRegionKind kind;
    uint8_t  bit;          /* bit index in block_viter_mask or block_lease_mask */
    int16_t  parent;       /* enclosing region index in regions.items[], or -1 */
    int32_t  entry_bid;    /* viter: header_bid; lease: BufferLeaseAcquire2D block */
    int32_t  done_bid;     /* viter: done_bid; lease: primary release block or -1 */
    uint32_t data;         /* viter: vid; lease: acquire_bid */
    int32_t  tramp_orig[MJ_REGION_TRAMP_CAP];
    int32_t  tramp_bid[MJ_REGION_TRAMP_CAP];
    uint32_t tramp_sealed_mask[MJ_REGION_TRAMP_CAP];
    uint8_t  ntramps;
} MJRegion;

typedef struct {
    MJRegion  items[MJ_REGION_TABLE_CAP];
    uint32_t  nregions;
    uint32_t  nleases;
    uint32_t *block_viter_mask;        /* [block_cap]: active viter bitmask */
    uint32_t *block_lease_mask;        /* [block_cap]: active lease bitmask */
    uint8_t  *block_is_viter_boundary; /* [block_cap]: viter boundary flag */
    uint8_t  *block_is_lease_boundary; /* [block_cap]: acquire/release block flag */
    uint32_t  block_cap;
    uint8_t   synced;
    uint8_t   viter_seal_pending;
    uint8_t   lease_seal_pending;
} MJRegionTable;

/* Epoch-checked analysis cache owned by MJMethod. Reuses MJDomTree across
 * passes and PEA rounds whenever m->cfg_epoch has not changed. */
typedef struct {
    MJDomTree dt;
    uint32_t  dom_epoch;
    int       dom_flags;
    uint8_t   dom_valid;
    uint8_t   dom_has_idom;
#if !defined(NDEBUG) || defined(Py_DEBUG)
    uint64_t  dom_cfg_fp;
#endif
} MJAnalysisCache;

struct MJMethod {
    PyCodeObject *code;
    _PyCodeExec *exec;
    _PyJitUnit *unit;
    const _PyIRWord *words;
    uint32_t nwords;

    _PyJitZone zone;
    MJWordInfo *winfo;

    MJBlock *blocks;
    uint32_t nblocks;
    uint32_t blocks_cap;

    /* Monotonic CFG mutation counter, epoch-checked analysis cache, explicit
     * viter/lease region table, and aggregate compile-work budget. */
    uint32_t cfg_epoch;
    MJAnalysisCache an_cache;
    MJRegionTable regions;
    MJCompileBudget budget;
    MJKeepalive keepalive;

    /* Max cross-block template value slots used by any word */
    uint32_t max_tpl_slots;
    /* Total Jump.Warm sites */
    uint32_t nsites;
    /* Inlined callee word budget spent in this caller */
    uint32_t inline_words_used;
    /* Conservative bitmask of local slots [0..63] read anywhere in m->words */
    uint64_t local_read_mask;
    /* 1 when total lowered Unpack elements exceed MJ_UNPACK_INLINE_BUDGET */
    uint8_t compact_unpack;

    /* Populated by codegen.c for observability dumps */
    uint8_t *reachable;
    uint32_t frame_size;

    /* Set by plan.c when at least one feedback entry has executed. */
    uint8_t has_profile;
    /* Compilation tier (MJ_TIER_BASELINE or MJ_TIER_OPT) */
    uint8_t tier;

    /* Compile-time globals/builtins dict snapshot from triggering frame
     * (borrowed for compile duration) and acquired watch cells. */
    PyObject *compile_globals;
    PyObject *compile_builtins;
    MJDictCell *globals_cell;
    MJDictCell *builtins_cell;
    MJMatChain *mat_chains;

    /* Lazily-computed forward may-be-written masks for inline RetireFixed */
    uint64_t *local_may_write;
    uint8_t *discard_may_write;
    int8_t local_may_write_done;

    /* Hot read-only and mutable locals pinned in callee-saved registers */
    int npinned_locals;
    uint16_t pinned_slot[MJ_MAX_PINNED_LOCALS];
    uint8_t pinned_reg[MJ_MAX_PINNED_LOCALS];
    uint8_t pinned_is_mut[MJ_MAX_PINNED_LOCALS];

    /* Demand-driven saved type_epoch tpl_slot + 1 (0 = unused) */
    uint16_t epoch_tpl_slot_plus1;
    /* Bitmask of tpl_slots holding purely borrowed / reconstructible caches
     * (epoch cache, LICM hoisted pointers/scalars).  These never hold owned
     * references, PEA virtual objects, or inlined vframe state, so they do
     * not block observer-fence transitions to the interpreter. */
    uint64_t cache_tpl_mask;
    /* Planned zero-alloc virtual iterator loops (enumerate, zip, slice). */
    MJVirtualIterLoop viters[MJ_MAX_VITER_LOOPS];
    int nviter_loops;
    /* Compile-time 2D memoryview scalar-format & contiguous-inner-stride hints
     * sampled from evaluating->slots[0..63] (always runtime-guarded). */
    uint8_t mv2d_fmt_hint[64];
    uint8_t mv2d_contig_hint[64];
    /* Compile-time METH_VALUE PyMethodDef* hints sampled from
     * evaluating->slots[0..63] (always runtime-guarded by type and ml). */
    const PyMethodDef *cfunc_ml_hint[64];

    uint32_t pea_tuples_sunk;
    uint32_t dead_stores_elided;
    uint32_t const_guards_folded;
    uint32_t sunk_temp_copies;
    uint32_t rc_ops_elided;
    uint8_t record_annotations;
    /* Compilation-scoped provenance table shared by every block's _PyJitIR. */
    JitLocTable *loctab;

    /* Fast native call/ret ABI (fast_entry & fast_entry_tuple2) */
    uint8_t can_fast_entry;
    uint8_t can_fast_tuple2;
    uint8_t has_fast_entry;
    uint8_t has_fast_tuple2;
    uint32_t fast_saved_mask;
    uint32_t fast_mode_off;

    /* Speculative frameless register-arg leaf_entry ABI */
    uint8_t can_leaf_entry;
    uint8_t has_leaf_entry;
    uint8_t leaf_is_recursive;
    uint8_t leaf_calls_other;
    uint8_t leaf_uses_funcobj;
    uint8_t leaf_self_rejected;
    uint8_t leaf_argc;
    uint8_t leaf_nslots;

    /* Pure try/except handlers eligible for exception elision (plan.c) */
    MJTryHandlerInfo *try_handlers;
    uint16_t ntry_handlers;

    /* Shared Return.Empty completion tails cached during expansion (expand.c).
     * Zero-initialized by MJMethod setup (*_plus1 == 0 means unset). */
    int32_t shared_ret_deliver_bid_plus1;
    int32_t shared_ret_funcobj_bid_plus1;
    int16_t shared_ret_deliver_p0;
    int16_t shared_ret_deliver_p1;
    uint8_t enable_shared_ret_tails;

    int failed;
};

static inline void
mj_cfg_bump_epoch(MJMethod *m)
{
    m->cfg_epoch++;
    m->an_cache.dom_valid = 0;
    m->an_cache.dom_has_idom = 0;
}

static inline void
mj_budget_init(MJCompileBudget *b, uint32_t nwords)
{
    uint64_t scaled = MJ_BUDGET_BASE_WORK +
                      (uint64_t)nwords * MJ_BUDGET_WORK_PER_WORD;
    if (scaled > MJ_BUDGET_MAX_WORK) {
        scaled = MJ_BUDGET_MAX_WORK;
    }
    b->work_left = scaled;
    b->max_blocks = MJ_BUDGET_MAX_BLOCKS;
    b->dom_builds_left = MJ_BUDGET_MAX_DOM_BUILDS;
    b->exhausted = 0;
    b->suspended = 0;
}

/* Charge `n` work units against m->budget. Returns 1 while budget remains,
 * or 0 once exhausted (latching m->budget.exhausted). */
static inline int
mj_work(MJMethod *m, uint64_t n)
{
    MJCompileBudget *b = &m->budget;
    if (b->suspended) {
        return 1;
    }
    if (b->exhausted) {
        return 0;
    }
    if (n >= b->work_left) {
        b->work_left = 0;
        b->exhausted = 1;
        return 0;
    }
    b->work_left -= n;
    return 1;
}

/* Charge one dominator-tree build against m->budget. */
static inline int
mj_budget_take_dom_build(MJMethod *m)
{
    MJCompileBudget *b = &m->budget;
    if (b->suspended) {
        return 1;
    }
    if (b->exhausted || b->dom_builds_left == 0) {
        b->exhausted = 1;
        return 0;
    }
    b->dom_builds_left--;
    return mj_work(m, (uint64_t)m->nblocks * 4u + 1u);
}

/* Intra-EBB value, fact, unbox, and object-field forwarding state
 * (shared between expand.c and inline_vframe.c). */

#define MJ_FACT_INT       (1u << 0)
#define MJ_FACT_FLOAT     (1u << 1)
#define MJ_FACT_NUMBER    (1u << 2)
#define MJ_FACT_OBJECT    (1u << 3)
#define MJ_FACT_UNCOUNTED (1u << 4)

typedef struct {
    uint16_t field;
    _PyJitRef obj;
    int64_t obj_const;
    uint8_t obj_is_const;
    int64_t imm;
    _PyJitRef val;
} MJEbbField;

typedef struct {
    uint16_t op;
    uint8_t rep;
    _PyJitRef a0;
    _PyJitRef a1;
    int64_t c0;
    int64_t c1;
    uint8_t has_c0;
    uint8_t has_c1;
    _PyJitRef val;
} MJEbbExpr;

typedef struct {
    _PyJitRef slot_val[MJ_EBB_MAX_SLOTS];
    _PyJitRef tpl_val[MJ_EBB_MAX_TPL];
    uint8_t flags[MJ_EBB_MAX_REFS];
    uint8_t known_true[MJ_EBB_MAX_REFS];
    _PyJitRef f64_of[MJ_EBB_MAX_REFS];
    _PyJitRef int_of[MJ_EBB_MAX_REFS];
    _PyJitRef as_obj[MJ_EBB_MAX_REFS];
    uint32_t nrefs;

    MJEbbField fields[MJ_EBB_MAX_FIELDS];
    uint16_t nfields;

    MJEbbExpr exprs[MJ_EBB_MAX_EXPRS];
    uint16_t nexprs;

    uint8_t had_effect;
    uint8_t nslots_used;
    uint8_t ntpl_used;
    uint8_t globals_checked;
    uint8_t builtins_checked;
    uint8_t globals_valid_ok;
    uint8_t builtins_valid_ok;
    int32_t baked_cold_bid;
    uint64_t baked_hint_mask;
    int64_t baked_hint_val[MJ_EBB_MAX_SLOTS];
    uint8_t baked_hint_builtin[MJ_EBB_MAX_SLOTS];
    uint64_t cfunc_ml_mask;
    const PyMethodDef *cfunc_ml_val[MJ_EBB_MAX_SLOTS];
} MJEbbState;

typedef struct {
    MJMethod *m;
    int32_t bid;
    _PyJitRef thread;
    _PyJitRef frame;
    MJFramePhase frame_phase;
    uint32_t py_word;
    MJEbbState *ebb;
    JitLocCursor loc;
} MJBlockEmit;

static inline void
_PyMethodJit_BeSetWord(MJBlockEmit *be, uint32_t py_word)
{
    be->py_word = py_word;
    if (py_word < be->m->nwords) {
        _PyJitLoc_SetWord(&be->loc, py_word);
    }
    else {
        be->loc.cur.cw = JIT_LOC_NO_CW;
        be->loc.cur.aux = JIT_LOC_NO_AUX;
        be->loc.cur.tpl = JIT_LOC_NO_TPL;
        be->loc.cur.macro = 0;
        be->loc.cur.kind = (uint8_t)JIT_LOC_SYNTHETIC;
        be->loc.id = JIT_LOC_NONE;
    }
}

/* Walk an inline provenance chain to its root (code == 0) word index. */
static inline uint32_t
mj_loc_root_cw(const JitLocTable *tab, JitLocId id)
{
    JitLocId cur = id;
    for (int depth = 0; depth < 64 && cur != JIT_LOC_NONE; depth++) {
        const JitLocEntry *e = _PyJitLocTable_Get(tab, cur);
        if (e == NULL) {
            return JIT_LOC_NO_CW;
        }
        if (e->code == 0) {
            return e->cw;
        }
        if (e->parent >= cur) {
            return JIT_LOC_NO_CW;
        }
        cur = e->parent;
    }
    return JIT_LOC_NO_CW;
}

/* O(1) lookup of an own.Close instruction's lazy IP-publish and optional
 * post-close resume word via its JitLocId. */
static inline int32_t
mj_close_ip_word(const MJMethod *m, const _PyJitIR *ir, uint32_t ins_idx,
                 uint8_t *out_has_resume, uint32_t *out_resume_word)
{
    if (out_has_resume != NULL) {
        *out_has_resume = 0;
    }
    if (out_resume_word != NULL) {
        *out_resume_word = 0;
    }
    if (m == NULL || m->loctab == NULL || ir == NULL ||
        ir->locs == NULL || ins_idx >= ir->nins)
    {
        return -1;
    }
    JitLocId lid = ir->locs[ins_idx];
    const JitLocEntry *e = _PyJitLocTable_Get(m->loctab, lid);
    if (e == NULL || e->kind != (uint8_t)JIT_LOC_CLOSE_TAIL) {
        return -1;
    }
    uint32_t root_cw = mj_loc_root_cw(m->loctab, lid);
    if (root_cw >= m->nwords) {
        return -1;
    }
    if (e->aux != JIT_LOC_NO_AUX && e->aux < m->nwords) {
        if (out_has_resume != NULL) {
            *out_has_resume = 1;
        }
        if (out_resume_word != NULL) {
            *out_resume_word = e->aux;
        }
    }
    return (int32_t)root_cw;
}

/* Attach an explicit resume word to an already-emitted JIT_LOC_CLOSE_TAIL
 * instruction by appending a new immutable JitLocEntry (never mutating in place). */
static inline void
mj_tag_close_tail_resume(MJMethod *m, MJBlock *b, uint32_t ins_idx,
                         uint32_t py_word, uint32_t resume_word)
{
    if (m->loctab == NULL || b->ir == NULL || b->ir->locs == NULL ||
        ins_idx >= b->ir->nins)
    {
        return;
    }
    JitLocId old_id = b->ir->locs[ins_idx];
    const JitLocEntry *old_e = _PyJitLocTable_Get(m->loctab, old_id);
    JitLocEntry e;
    if (old_e != NULL) {
        e = *old_e;
        if (e.code == 0 && py_word < m->nwords) {
            e.cw = py_word;
        }
    }
    else {
        e = (JitLocEntry){
            .parent = JIT_LOC_NONE,
            .cw = py_word < m->nwords ? py_word : JIT_LOC_NO_CW,
            .aux = JIT_LOC_NO_AUX,
            .code = 0,
            .tpl = JIT_LOC_NO_TPL,
            .macro = 0,
            .kind = (uint8_t)JIT_LOC_CLOSE_TAIL,
            .flags = 0,
        };
    }
    e.kind = (uint8_t)JIT_LOC_CLOSE_TAIL;
    e.aux = resume_word < m->nwords ? resume_word : JIT_LOC_NO_AUX;
    JitLocId nid = _PyJitLocTable_Append(m->loctab, &e);
    if (nid == JIT_LOC_NONE) {
        m->failed = 1;
        return;
    }
    b->ir->locs[ins_idx] = nid;
}

static inline JitLocId
mj_make_drain_loc(MJMethod *m, uint32_t origin_cw, uint32_t resume_cw)
{
    JitLocEntry e = {
        .parent = JIT_LOC_NONE,
        .cw = origin_cw < m->nwords ? origin_cw : JIT_LOC_NO_CW,
        .aux = resume_cw < m->nwords ? resume_cw : JIT_LOC_NO_AUX,
        .code = 0,
        .tpl = JIT_LOC_NO_TPL,
        .macro = 0,
        .kind = (uint8_t)JIT_LOC_DRAIN,
        .flags = 0,
    };
    JitLocId id = _PyJitLocTable_Append(m->loctab, &e);
    if (id == JIT_LOC_NONE) {
        m->failed = 1;
    }
    return id;
}

static inline uint32_t
mj_block_drain_word(const MJMethod *m, const MJBlock *b)
{
    const JitLocEntry *e = _PyJitLocTable_Get(m->loctab, b->term_loc);
    if (e != NULL && e->kind == (uint8_t)JIT_LOC_DRAIN && e->aux < m->nwords) {
        return e->aux;
    }
    return UINT32_MAX;
}

/* Return a valid non-JIT_LOC_NONE location for synthetic instructions emitted
 * into block b outside MJBlockEmit (e.g. pass prepends or cold drain stubs). */
static inline JitLocId
mj_block_default_loc(MJMethod *m, const MJBlock *b)
{
    if (b != NULL && b->ir != NULL && b->ir->nins > 0 &&
        b->ir->locs != NULL && b->ir->locs[0] != JIT_LOC_NONE)
    {
        return b->ir->locs[0];
    }
    if (b != NULL && b->term_loc != JIT_LOC_NONE) {
        return b->term_loc;
    }
    uint32_t cw = (b != NULL && b->py_word >= 0 && (uint32_t)b->py_word < m->nwords)
        ? (uint32_t)b->py_word : JIT_LOC_NO_CW;
    JitLocEntry e = {
        .parent = JIT_LOC_NONE,
        .cw = cw,
        .aux = JIT_LOC_NO_AUX,
        .code = 0,
        .tpl = JIT_LOC_NO_TPL,
        .macro = 0,
        .kind = (uint8_t)(cw != JIT_LOC_NO_CW ? JIT_LOC_BODY : JIT_LOC_SYNTHETIC),
        .flags = 0,
    };
    JitLocId id = _PyJitLocTable_Append(m->loctab, &e);
    if (id == JIT_LOC_NONE) {
        m->failed = 1;
    }
    return id;
}

/* Shared helpers in method/jit.c */
extern const void *_PyMethodJit_CallSiteTarget(const _PyCodeExec *exec,
                                               uint8_t kind);
extern void _PyMethodJit_AttachCallSites(_PyJitUnit *unit,
                                         const _PyCodeExec *self_exec,
                                         int pre_patched);
extern MJDictCell *_PyMethodJit_AcquireDictCell(PyInterpreterState *interp,
                                                PyObject *dict);
extern int _PyMethodJit_DictCellAddKey(MJDictCell *cell, Py_hash_t hash);
extern void _PyMethodJit_ReleaseDictCell(MJDictCell *cell);
extern int32_t _PyMethodJit_NewBlock(MJMethod *m, int32_t py_word, uint8_t is_cold);
extern int _PyMethodJit_AddGuard(MJMethod *m, MJBlock *b, int32_t target_block);
extern int32_t _PyMethodJit_GetMissBlock(MJMethod *m, uint32_t w);
extern int32_t _PyMethodJit_GetInterpretBlock(MJMethod *m, uint32_t w);
static inline int
_PyMethodJit_StaticTarget(const _PyIRWord *words, uint32_t i)
{
    return _PyIR_StaticTarget(words, i);
}

/* Advance *prev_resumes_next across head word w and return whether w can be
 * entered externally via resume/return/post-unlowered dispatch. */
static inline int
_PyMethodJit_WordNeedsExternalEntry(const MJMethod *m, uint32_t w,
                                    int *prev_resumes_next)
{
    const MJWordInfo *wi = &m->winfo[w];
    uint16_t h = wi->handler;
    int fam = _PyIR_HandlerFamily[h];
    int needs = (fam == IR_FAMILY_Resume) || *prev_resumes_next;
    *prev_resumes_next =
        !wi->buf_set2d_consumed &&
        (!wi->lowered ||
         ((_PyIR_FormatOf(h)->effects & _PyIR_PUSHES_FRAME) != 0) ||
         fam == IR_FAMILY_Yield || fam == IR_FAMILY_YieldFrom ||
         fam == IR_FAMILY_Send);
    return needs;
}
/* Typed verification stage passed to _PyMethodJit_VerifyIR so stage checks
 * dispatch on the enum rather than string comparisons. */
typedef enum {
    MJ_VERIFY_EXPAND = 0,
    MJ_VERIFY_PASS,
    MJ_VERIFY_RC,
    MJ_VERIFY_OPT,
    MJ_VERIFY_PRE_CODEGEN,
    MJ_VERIFY_GENERAL,
} MJVerifyStage;

#if !defined(NDEBUG) || defined(Py_DEBUG)
extern void _PyMethodJit_VerifyIR(const MJMethod *m, MJVerifyStage stage,
                                  const char *detail);
extern void _PyMethodJit_VerifyRematSlotV54(const MJMethod *m,
                                            uint32_t dom_bid, uint32_t st_k,
                                            int16_t rslot,
                                            const uint32_t *bids,
                                            const int32_t *clr_ks, int nblks);
#else
static inline void
_PyMethodJit_VerifyIR(const MJMethod *Py_UNUSED(m),
                      MJVerifyStage Py_UNUSED(stage),
                      const char *Py_UNUSED(detail))
{
}
static inline void
_PyMethodJit_VerifyRematSlotV54(const MJMethod *Py_UNUSED(m),
                                uint32_t Py_UNUSED(dom_bid),
                                uint32_t Py_UNUSED(st_k),
                                int16_t Py_UNUSED(rslot),
                                const uint32_t *Py_UNUSED(bids),
                                const int32_t *Py_UNUSED(clr_ks),
                                int Py_UNUSED(nblks))
{
}
#endif

/* Method compilation planning (plan.c): single-owner MJWordInfo builder */
extern MJSpecialHandler _PyMethodPlan_SpecialHandler(uint16_t handler);
#ifdef _PyJIT_TPL_NTEMPLATES
extern const _PyJitTpl *_PyMethodJit_TemplateForWord(const MJMethod *m, uint32_t w,
                                                       int handler);
#endif
extern int _PyMethodPlan_NeedsDrainAfter(int op);
extern int _PyMethodPlan_CanLowerTemplate(const MJMethod *m, uint32_t w, int handler);
extern int _PyMethodPlan_CanLowerWord(const MJMethod *m, uint32_t w);
extern int _PyMethodPlan_Build(MJMethod *m);
extern int _PyMethodPlan_EnsureLocalMayWrite(MJMethod *m);
extern const _PyCodeExec *_PyMethodPlan_ResolveCallExec(const _PyIRWord *words,
                                                        uint32_t call_w);
extern int _PyMethodPlan_CodeCanFastEntry(const _PyCodeExec *exec);
extern int _PyMethodPlan_CodeMayFastTuple2(const _PyCodeExec *exec);

/* Word and EBB expansion (expand.c): lower planned words to CFG & EBBs */
extern int _PyMethodJit_ExpandMethod(MJMethod *m);
extern void _PyMethodJit_BeEmitNodrainClosesPreservingExc(
    MJBlockEmit *be, const _PyJitRef *to_close, int nc, int preserve_exc);
extern int _PyMethodJit_TryInlineIsinstance(MJMethod *m, uint32_t w,
                                            uint16_t *next_slot, MJBlockEmit *be,
                                            const _PyJitRef *args,
                                            const _PyFbHeader *fh,
                                            int32_t ok_bid, int16_t ok_pslot,
                                            int32_t miss_bid);
extern int _PyMethodJit_TryInlineFrozenSetContains(MJMethod *m, uint32_t w,
                                                   uint16_t *next_slot,
                                                   MJBlockEmit *be,
                                                   uint16_t call_op,
                                                   const _PyJitRef *args,
                                                   int32_t yes_bid, int32_t no_bid,
                                                   int32_t err_bid);
extern int _PyMethodJit_TryInlineGetAttrL1(MJMethod *m, uint32_t w,
                                           MJBlockEmit *be,
                                           const _PyJitRef *args,
                                           const _PyFbHeader *fh,
                                           int32_t ok_bid, int16_t ok_pslot,
                                           int32_t err_bid, int16_t err_pslot,
                                           int16_t err_sslot);

/* Shared block-emission & EBB helpers (defined in ebb.c, used by
 * expand.c, special_*.c, and inline_*.c) */
extern void _PyMethodJit_EbbInitRef(MJEbbState *ebb, _PyJitRef r);
extern uint8_t _PyMethodJit_EbbFlags(const MJEbbState *ebb, _PyJitRef r);
extern void _PyMethodJit_BeInit(MJBlockEmit *be, MJMethod *m, int32_t bid,
                                uint32_t py_word, MJFramePhase initial_phase,
                                MJEbbState *ebb);
extern _PyJitRef _PyMethodJit_BeEmit(MJBlockEmit *be, const _PyJitIns *proto,
                                       const _PyJitRef *args);
extern _PyJitRef _PyMethodJit_BeEmitOp(MJBlockEmit *be, uint16_t op, uint8_t rep,
                                         uint16_t field, int64_t imm,
                                         const _PyJitRef *args, int nargs);
extern _PyJitRef _PyMethodJit_BeEmitUnary(MJBlockEmit *be, uint16_t op, uint8_t rep,
                                            _PyJitRef a);
extern _PyJitRef _PyMethodJit_BeConst(MJBlockEmit *be, uint8_t rep, int64_t val);
extern _PyJitRef _PyMethodJit_BeThread(MJBlockEmit *be);
extern _PyJitRef _PyMethodJit_BeFrame(MJBlockEmit *be);
extern _PyJitRef _PyMethodJit_BeLoadTpl(MJBlockEmit *be, uint16_t slot, uint8_t rep);
extern void _PyMethodJit_BeStoreTpl(MJBlockEmit *be, uint16_t slot, _PyJitRef val);
extern _PyJitRef _PyMethodJit_BeLoadHome(MJBlockEmit *be, int slot);
extern void _PyMethodJit_BeStoreHome(MJBlockEmit *be, int slot, _PyJitRef val);
extern _PyJitRef _PyMethodJit_BeDup(MJBlockEmit *be, _PyJitRef v);
extern void _PyMethodJit_BeClose(MJBlockEmit *be, _PyJitRef v);
extern _PyJitRef _PyMethodJit_BeTryFoldOp(MJBlockEmit *be, uint16_t op, uint8_t rep,
                                            uint16_t field, int64_t imm,
                                            const _PyJitRef *args, int nargs);
extern void _PyMethodJit_BeRecordOpResult(MJBlockEmit *be, uint16_t op, uint8_t rep,
                                          uint16_t field, int64_t imm,
                                          const _PyJitRef *args, int nargs,
                                          _PyJitRef r);
extern _PyJitRef _PyMethodJit_BeEmitBinop(MJBlockEmit *be, uint16_t op, uint8_t rep,
                                            _PyJitRef a, _PyJitRef b);
extern _PyJitRef _PyMethodJit_BeMixHash(MJBlockEmit *be, _PyJitRef hash);
extern int _PyMethodJit_BeEmitGuard(MJBlockEmit *be, _PyJitRef cond, int32_t target_bid);
extern int _PyMethodJit_BeEmitFrameSpaceGuard(MJBlockEmit *be, _PyJitRef tstate,
                                              int64_t need_bytes, int32_t fallback_bid);
extern int _PyMethodJit_BeEmitSlotNoObjectCloseGuard(MJBlockEmit *be, int slot,
                                                     int32_t bail_bid);
extern _PyJitRef _PyMethodJit_BeLoadFieldCached(MJBlockEmit *be, _PyJitRef obj,
                                                  uint16_t field, uint8_t rep, int64_t imm);
extern _PyJitRef _PyMethodJit_BeLoadFieldIndexed(MJBlockEmit *be, _PyJitRef obj,
                                                   _PyJitRef idx, uint16_t field, uint8_t rep);
extern void _PyMethodJit_BeLoadCFunctionTarget(MJBlockEmit *be, _PyJitRef cf,
                                               _PyJitRef *meth_out, _PyJitRef *self_out);
extern void _PyMethodJit_BeInitField(MJBlockEmit *be, _PyJitRef obj, uint16_t field,
                                     int64_t imm, _PyJitRef val);
extern void _PyMethodJit_BeInitFieldIndexed(MJBlockEmit *be, _PyJitRef obj, _PyJitRef idx,
                                            uint16_t field, _PyJitRef val);
extern void _PyMethodJit_BeInitChildFrameHeader(MJBlockEmit *be, _PyJitRef child,
                                                _PyJitRef parent, _PyJitRef code_ref,
                                                _PyJitRef words_ref, _PyJitRef func_val,
                                                int borrow_fn);
extern void _PyMethodJit_BeLinkCalleeFrame(MJBlockEmit *be, _PyJitRef tstate,
                                           _PyJitRef parent, _PyJitRef child,
                                           int dst_slot, const _PyIRWord *ret_pc);
extern _PyJitRef _PyMethodJit_BeLoadAtOff(MJBlockEmit *be, _PyJitRef base_ptr,
                                            int64_t byte_off, uint8_t rep);
extern void _PyMethodJit_BeStoreAtOff(MJBlockEmit *be, _PyJitRef base_ptr,
                                      int64_t byte_off, _PyJitRef val);
extern void _PyMethodJit_BeStoreOwnedAtOff(MJBlockEmit *be, _PyJitRef base_ptr,
                                           int64_t byte_off, _PyJitRef val);
extern int32_t _PyMethodJit_TargetWordBlock(MJMethod *m, uint32_t target_w);
#ifdef Py_JIT_IR_API_TEMPLATE_H
extern void _PyMethodJit_ComputePureMiss(const _PyJitTpl *t,
                                         const int64_t *consts,
                                         uint8_t *tb_pure_miss,
                                         int treat_raise_as_miss);
#endif
extern int _PyMethodJit_ExpandTemplateWord(MJMethod *m, uint32_t w, int handler,
                                           int32_t entry_bid, uint8_t force_cold,
                                           int32_t raw_miss_bid, MJBlockEmit *ebb_be,
                                           uint32_t ebb_next_w, int *out_ebb_continued);
extern int32_t _PyMethodJit_EmitTuple2FastReturn(MJMethod *m, uint32_t build_w,
                                                 uint32_t ret_w,
                                                 MJTuple2RetMode mode,
                                                 int16_t s0, int16_t s1);
extern int _PyMethodSpecial_EmitAllocSlotsInit(
    MJMethod *m, uint32_t py_word, MJBlockEmit *be,
    PyTypeObject *tp, _PyJitRef cls_ptr, uint32_t alloc_word,
    int publish_ip_on_slow, int16_t cls_slot, int16_t self_slot,
    int32_t post_alloc_bid, int32_t err_bid);

/* Small-callee inliner (inline_{plan,vframe,call}.c) */
extern int _PyMethodInline_IsCandidateHandler(uint16_t handler);
extern int _PyMethodJit_TryInlineCall(MJMethod *m, uint32_t w, int handler,
                                      MJBlockEmit *ebb_be);
extern int _PyMethodJit_TryInlineCallPoly(MJMethod *m, uint32_t w);

/* CFG/IR optimization & PEA passes (Python/jit/method/passes/) */

/* Epoch-checked dominator cache lookup/build backed by m->an_cache.
 * Returns 1 with *out_dt populated on success, 0 if CFG is too small or
 * idom failed to converge, -1 on OOM, or MJ_PASS_BUDGET on budget exhaustion. */
extern int _PyMethodOpt_DomGetCached(MJMethod *m, int flags,
                                     const MJDomTree **out_dt);
#if !defined(NDEBUG) || defined(Py_DEBUG)
extern uint64_t _PyMethodOpt_CfgFingerprint(const MJMethod *m);
#endif

extern int _PyMethodJit_RefOnlyUsedBy(const MJBlock *b, _PyJitRef r,
                                      uint32_t only_k);
extern void _PyMethodJit_BlockSuccs(const MJBlock *b,
                                    int32_t out[MJ_MAX_CASES], int *nout);

/* Single source of truth for all 6 auxiliary CFG edges on an MJBlock
 * (in addition to b->succ[0..nsucc) and b->guard_targets[0..nguards)).
 * X(enum_id, field_lvalue, active_cond) */
#define MJ_IS_DISPATCH(b) ((b)->term == MJ_TERM_EXIT_DISPATCH)

typedef enum {
    MJ_AUX_FAST_T2 = 0,
    MJ_AUX_RET1    = 1,
    MJ_AUX_RET2    = 2,
    MJ_AUX_TAIL_T2 = 3,
    MJ_AUX_LEAF_FB = 4,
    MJ_AUX_DIVERT  = 5,
    MJ_AUX_COUNT   = 6,
} MJAuxEdgeKind;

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

typedef enum {
    MJ_EDGE_SUCC  = 1u << 0,
    MJ_EDGE_GUARD = 1u << 1,
    MJ_EDGE_AUX   = 1u << 2,
    MJ_EDGE_ALL   = MJ_EDGE_SUCC | MJ_EDGE_GUARD | MJ_EDGE_AUX,
} MJEdgeKind;

/* Unified guard-edge + snapshot coupling descriptor (Consolidation 1).
 * In the method JIT, every guard index gi in [0, b->nguards) pairs one
 * side-exit target block (b->guard_targets[gi]) with its snapshot record
 * (b->ir->snaps[gi], enforcing b->nguards == b->ir->nsnaps). */
typedef struct {
    int32_t  target_bid;
    int      depart_ins; /* exact guard ins index k in b->ir, or -1 if unattached */
    uint16_t snap_idx;
} MJGuard;

static inline int32_t
_PyMethodJit_GuardTarget(const MJBlock *b, uint16_t gi)
{
    assert(b != NULL && b->ir != NULL);
    assert(b->nguards == b->ir->nsnaps);
    assert(gi < b->nguards);
    return b->guard_targets[gi];
}

static inline _PyJitSnap *
_PyMethodJit_GuardSnap(const MJBlock *b, uint16_t gi)
{
    assert(b != NULL && b->ir != NULL);
    assert(b->nguards == b->ir->nsnaps);
    assert(gi < b->nguards && gi < b->ir->nsnaps);
    return &b->ir->snaps[gi];
}

static inline MJGuard
_PyMethodJit_GetGuard(const MJBlock *b, uint16_t gi, int depart_ins)
{
    return (MJGuard){
        .target_bid = _PyMethodJit_GuardTarget(b, gi),
        .depart_ins = depart_ins,
        .snap_idx = gi,
    };
}

/* Unified CFG edge inspection & atomic rewiring (passes/dom.c).
 * Handles terminator successors (b->succ[]), guard side-exit targets
 * (b->guard_targets[]), and all 6 MJ_BLOCK_AUX_EDGES together.
 * For MJ_EDGE_GUARD edges, `depart_ins` is the exact instruction index `k`
 * in b->ir where the guard departs (or -1 if unattached); for MJ_EDGE_SUCC
 * and MJ_EDGE_AUX edges, `depart_ins` is always -1. */
typedef struct {
    int32_t  target;
    int      depart_ins;
    uint8_t  kind;      /* MJ_EDGE_SUCC / MJ_EDGE_GUARD / MJ_EDGE_AUX */
    uint8_t  is_guard;  /* 1 iff kind == MJ_EDGE_GUARD */
    uint16_t idx;       /* succ index, guard index, or MJAuxEdgeKind */
} MJBlockEdge;

extern int _PyMethodOpt_BlockTermNSucc(const MJBlock *b);
extern int _PyMethodOpt_BlockAuxEdges(const MJBlock *b,
                                      int32_t out[MJ_AUX_COUNT]);
extern int _PyMethodOpt_BlockHasAuxEdges(const MJBlock *b);
extern int _PyMethodOpt_BlockVerifyAuxEdges(const MJBlock *b,
                                            const char **out_err);
extern void _PyMethodOpt_BlockSetDispatchRet1(MJMethod *m, uint32_t bid,
                                              int32_t target);
extern void _PyMethodJit_InitExitDispatch(MJBlock *b, _PyJitRef frame,
                                          _PyJitRef pc, uint8_t entry_zero);
extern int _PyMethodOpt_BlockRemapEdges(
    MJBlock *b,
    int32_t (*map_fn)(int32_t target, void *ctx),
    void *ctx);
extern int _PyMethodOpt_BlockRedirectTarget(MJMethod *m, int32_t bid,
                                            int32_t old_target,
                                            int32_t new_target);
extern void _PyMethodOpt_BlockSetTermJump(MJMethod *m, int32_t bid,
                                          int32_t dst);
extern void _PyMethodOpt_BlockSetTermBranch(MJMethod *m, int32_t bid,
                                            _PyJitRef cond,
                                            int32_t t_dst, int32_t f_dst);
extern void _PyMethodOpt_BlockSetTermJumpWarm(MJMethod *m, int32_t bid,
                                              int32_t dst, uint32_t word,
                                              uint32_t target,
                                              uint32_t site_idx);
extern void _PyMethodOpt_BlockSetTermCases2(MJMethod *m, int32_t bid,
                                            uint16_t call_op, _PyJitRef arg0,
                                            int32_t dst0, int32_t dst1);
extern void _PyMethodOpt_BlockForEachEdge(
    const MJBlock *b,
    void (*fn)(const MJBlockEdge *edge, void *ctx),
    void *ctx);

/* Atomic CFG mutation & explicit MJRegion API (passes/cfg.c).
 * All pass-layer mutations to succ[], guard_targets[], entry_block,
 * no_ext_entry, and terminators route through these primitives so cfg_epoch,
 * target bounds, MJRegion membership, and viter/lease exit sealing stay
 * synchronized by construction. */
extern int _PyMethodCfg_SyncRegions(MJMethod *m);
extern uint32_t _PyMethodCfg_BlockViterMask(const MJMethod *m, int32_t bid);
extern uint32_t _PyMethodCfg_BlockLeaseMask(const MJMethod *m, int32_t bid);
extern uint32_t _PyMethodCfg_HeaderOwnViterMask(const MJMethod *m, int32_t bid);
extern int _PyMethodCfg_IsRegionBoundary(const MJMethod *m, int32_t bid);
extern void _PyMethodCfg_MarkLeaseBoundary(MJMethod *m, int32_t bid);
extern void _PyMethodCfg_SetBlockRegions(MJMethod *m, int32_t bid,
                                         uint32_t viter_mask,
                                         uint32_t lease_mask);
extern int32_t _PyMethodCfg_SealExitForMasks(MJMethod *m, int32_t target_bid,
                                             uint32_t viter_mask,
                                             uint32_t lease_mask);
extern int32_t _PyMethodCfg_SealRegionExit(MJMethod *m, int32_t from_bid,
                                           int32_t target_bid);
extern int _PyMethodCfg_SealPending(MJMethod *m);

extern int32_t _PyMethodCfg_AddBlock(MJMethod *m, int32_t py_word,
                                     uint8_t is_cold);
extern int32_t _PyMethodCfg_AddBlockFrom(MJMethod *m, int32_t py_word,
                                         uint8_t is_cold, int32_t parent_bid);
extern int32_t _PyMethodCfg_AddBlockInRegion(MJMethod *m, int32_t py_word,
                                             uint8_t is_cold,
                                             uint32_t viter_mask,
                                             uint32_t lease_mask);
extern int32_t _PyMethodCfg_GetInterpretBlock(MJMethod *m, uint32_t word);
extern int _PyMethodCfg_InheritNewBlocks(MJMethod *m, uint32_t nb_before,
                                         int32_t parent_bid);
extern void _PyMethodCfg_ResetBlockTerm(MJBlock *b, MJTermKind term);
extern void _PyMethodCfg_SetSucc(MJMethod *m, int32_t bid, int idx,
                                 int32_t target);
extern void _PyMethodCfg_SetJump(MJMethod *m, int32_t bid, int32_t target);
extern void _PyMethodCfg_SetBranch(MJMethod *m, int32_t bid, _PyJitRef cond,
                                   int32_t t_bid, int32_t f_bid);
extern void _PyMethodCfg_SetJumpWarm(MJMethod *m, int32_t bid, int32_t target,
                                     uint32_t word, uint32_t target_w,
                                     uint32_t site_idx);
extern void _PyMethodCfg_SetCases(MJMethod *m, int32_t bid, uint16_t call_op,
                                  const _PyJitRef *call_args, uint8_t call_nargs,
                                  _PyJitRef call_out_slot, uint8_t ncases,
                                  uint8_t drain_after, const int32_t *succs,
                                  const int16_t *payload_slots,
                                  const int16_t *second_slots);
extern void _PyMethodCfg_SetCases2(MJMethod *m, int32_t bid, uint16_t call_op,
                                   _PyJitRef arg0, int32_t dst0, int32_t dst1);
extern void _PyMethodCfg_SetExitInterpret(MJMethod *m, int32_t bid,
                                          uint32_t word);
extern void _PyMethodCfg_SetExitRaise(MJMethod *m, int32_t bid, uint32_t word,
                                      uint32_t entry, uint8_t use_frame_ip);
extern void _PyMethodCfg_ClearTerm(MJMethod *m, int32_t bid);
extern void _PyMethodCfg_CopyTerm(MJMethod *m, int32_t dst_bid,
                                  int32_t src_bid);
extern void _PyMethodCfg_SetGuardTarget(MJMethod *m, int32_t bid,
                                        uint16_t gidx, int32_t target);
extern void _PyMethodCfg_RemoveGuard(MJMethod *m, int32_t bid, uint16_t gidx);
extern void _PyMethodCfg_TruncateGuards(MJMethod *m, int32_t bid,
                                        uint32_t keep_nins);
extern int _PyMethodCfg_RedirectEdge(MJMethod *m, int32_t bid,
                                     int32_t old_t, int32_t new_t);
extern int _PyMethodCfg_RemapEdges(MJMethod *m, int32_t bid,
                                   int32_t (*map_fn)(int32_t target, void *ctx),
                                   void *ctx);
extern void _PyMethodCfg_SetEntry(MJMethod *m, uint32_t word, int32_t bid);
extern int _PyMethodCfg_RedirectEntries(MJMethod *m, int32_t old_bid,
                                        int32_t new_bid);
extern int _PyMethodCfg_MarkNoExtEntry(MJMethod *m, int32_t bid);
extern void _PyMethodCfg_TransferViterDivert(MJMethod *m, uint32_t src_bid,
                                             uint32_t dst_bid);

static inline int
mj_cfg_sync_regions(MJMethod *m)
{
    return _PyMethodCfg_SyncRegions(m);
}

static inline uint32_t
mj_cfg_block_viter_mask(const MJMethod *m, int32_t bid)
{
    return _PyMethodCfg_BlockViterMask(m, bid);
}

static inline uint32_t
mj_cfg_block_lease_mask(const MJMethod *m, int32_t bid)
{
    return _PyMethodCfg_BlockLeaseMask(m, bid);
}

static inline uint32_t
mj_cfg_header_own_viter_mask(const MJMethod *m, int32_t bid)
{
    return _PyMethodCfg_HeaderOwnViterMask(m, bid);
}

static inline int
mj_cfg_is_region_boundary(const MJMethod *m, int32_t bid)
{
    return _PyMethodCfg_IsRegionBoundary(m, bid);
}

static inline void
mj_cfg_mark_lease_boundary(MJMethod *m, int32_t bid)
{
    _PyMethodCfg_MarkLeaseBoundary(m, bid);
}

static inline void
mj_cfg_set_block_regions(MJMethod *m, int32_t bid,
                         uint32_t viter_mask, uint32_t lease_mask)
{
    _PyMethodCfg_SetBlockRegions(m, bid, viter_mask, lease_mask);
}

static inline int32_t
mj_cfg_seal_exit_for_masks(MJMethod *m, int32_t target_bid,
                           uint32_t viter_mask, uint32_t lease_mask)
{
    return _PyMethodCfg_SealExitForMasks(m, target_bid, viter_mask, lease_mask);
}

static inline int32_t
mj_cfg_seal_region_exit(MJMethod *m, int32_t from_bid, int32_t target_bid)
{
    return _PyMethodCfg_SealRegionExit(m, from_bid, target_bid);
}

static inline int
mj_cfg_seal_pending(MJMethod *m)
{
    return _PyMethodCfg_SealPending(m);
}

static inline int32_t
mj_cfg_add_block(MJMethod *m, int32_t py_word, uint8_t is_cold)
{
    return _PyMethodCfg_AddBlock(m, py_word, is_cold);
}

static inline int32_t
mj_cfg_add_block_from(MJMethod *m, int32_t py_word, uint8_t is_cold,
                      int32_t parent_bid)
{
    return _PyMethodCfg_AddBlockFrom(m, py_word, is_cold, parent_bid);
}

static inline int32_t
mj_cfg_add_block_in_region(MJMethod *m, int32_t py_word, uint8_t is_cold,
                           uint32_t viter_mask, uint32_t lease_mask)
{
    return _PyMethodCfg_AddBlockInRegion(m, py_word, is_cold,
                                         viter_mask, lease_mask);
}

static inline int32_t
mj_cfg_get_interpret_block(MJMethod *m, uint32_t word)
{
    return _PyMethodCfg_GetInterpretBlock(m, word);
}

static inline int
mj_cfg_inherit_new_blocks(MJMethod *m, uint32_t nb_before, int32_t parent_bid)
{
    return _PyMethodCfg_InheritNewBlocks(m, nb_before, parent_bid);
}

static inline void
mj_cfg_set_succ(MJMethod *m, int32_t bid, int idx, int32_t target)
{
    _PyMethodCfg_SetSucc(m, bid, idx, target);
}

static inline void
mj_cfg_set_jump(MJMethod *m, int32_t bid, int32_t target)
{
    _PyMethodCfg_SetJump(m, bid, target);
}

static inline void
mj_cfg_set_branch(MJMethod *m, int32_t bid, _PyJitRef cond,
                  int32_t t_bid, int32_t f_bid)
{
    _PyMethodCfg_SetBranch(m, bid, cond, t_bid, f_bid);
}

static inline void
mj_cfg_set_jump_warm(MJMethod *m, int32_t bid, int32_t target,
                     uint32_t word, uint32_t target_w, uint32_t site_idx)
{
    _PyMethodCfg_SetJumpWarm(m, bid, target, word, target_w, site_idx);
}

static inline void
mj_cfg_set_cases(MJMethod *m, int32_t bid, uint16_t call_op,
                 const _PyJitRef *call_args, uint8_t call_nargs,
                 _PyJitRef call_out_slot, uint8_t ncases, uint8_t drain_after,
                 const int32_t *succs, const int16_t *payload_slots,
                 const int16_t *second_slots)
{
    _PyMethodCfg_SetCases(m, bid, call_op, call_args, call_nargs,
                          call_out_slot, ncases, drain_after,
                          succs, payload_slots, second_slots);
}

static inline void
mj_cfg_set_cases2(MJMethod *m, int32_t bid, uint16_t call_op, _PyJitRef arg0,
                  int32_t dst0, int32_t dst1)
{
    _PyMethodCfg_SetCases2(m, bid, call_op, arg0, dst0, dst1);
}

static inline void
mj_cfg_set_exit_interpret(MJMethod *m, int32_t bid, uint32_t word)
{
    _PyMethodCfg_SetExitInterpret(m, bid, word);
}

static inline void
mj_cfg_set_exit_raise(MJMethod *m, int32_t bid, uint32_t word, uint32_t entry,
                      uint8_t use_frame_ip)
{
    _PyMethodCfg_SetExitRaise(m, bid, word, entry, use_frame_ip);
}

static inline void
mj_cfg_clear_term(MJMethod *m, int32_t bid)
{
    _PyMethodCfg_ClearTerm(m, bid);
}

static inline void
mj_cfg_copy_term(MJMethod *m, int32_t dst_bid, int32_t src_bid)
{
    _PyMethodCfg_CopyTerm(m, dst_bid, src_bid);
}

static inline void
mj_cfg_set_guard_target(MJMethod *m, int32_t bid, uint16_t gidx,
                        int32_t target)
{
    _PyMethodCfg_SetGuardTarget(m, bid, gidx, target);
}

static inline void
mj_cfg_remove_guard(MJMethod *m, int32_t bid, uint16_t gidx)
{
    _PyMethodCfg_RemoveGuard(m, bid, gidx);
}

static inline void
mj_cfg_truncate_guards(MJMethod *m, int32_t bid, uint32_t keep_nins)
{
    _PyMethodCfg_TruncateGuards(m, bid, keep_nins);
}

static inline int
mj_cfg_redirect_edge(MJMethod *m, int32_t bid, int32_t old_t, int32_t new_t)
{
    return _PyMethodCfg_RedirectEdge(m, bid, old_t, new_t);
}

static inline int
mj_cfg_remap_edges(MJMethod *m, int32_t bid,
                   int32_t (*map_fn)(int32_t target, void *ctx), void *ctx)
{
    return _PyMethodCfg_RemapEdges(m, bid, map_fn, ctx);
}

static inline void
mj_cfg_set_entry(MJMethod *m, uint32_t word, int32_t bid)
{
    _PyMethodCfg_SetEntry(m, word, bid);
}

static inline int
mj_cfg_redirect_entries(MJMethod *m, int32_t old_bid, int32_t new_bid)
{
    return _PyMethodCfg_RedirectEntries(m, old_bid, new_bid);
}

static inline int
mj_cfg_mark_no_ext_entry(MJMethod *m, int32_t bid)
{
    return _PyMethodCfg_MarkNoExtEntry(m, bid);
}

static inline void
mj_cfg_set_dispatch_ret1(MJMethod *m, uint32_t bid, int32_t target)
{
    _PyMethodOpt_BlockSetDispatchRet1(m, bid, target);
}

static inline void
mj_cfg_transfer_viter_divert(MJMethod *m, uint32_t src_bid, uint32_t dst_bid)
{
    _PyMethodCfg_TransferViterDivert(m, src_bid, dst_bid);
}

/* Canonical CFG reachability views and external-entry classification
 * (passes/cfg.c).
 * MJ_REACH_ALL seeds from every external entry (mj_word_is_ext_entry) and
 * traverses all CFG edges (succ, guard, aux).
 * MJ_REACH_HOT seeds from non-cold external entries and traverses non-cold
 * CFG edges (excluding LEAF_FB and DIVERT cold aux edges). */
typedef enum {
    MJ_REACH_ALL = 0,
    MJ_REACH_HOT = 1,
} MJReachView;

typedef enum {
    MJ_ENTRY_INTERNAL         = 0, /* unreachable directly from external word dispatch */
    MJ_ENTRY_EXTERNAL         = 1, /* live external word entry (including synthetic preheaders) */
    MJ_ENTRY_GUARDED_EXTERNAL = 2, /* cold guard adapter wrapping an internal optimized body */
} MJEntryKind;

/* Stack-local edge-transition builder enforcing ordered origin_cw publication,
 * pending-finalizer guard emission, materialization, and active viter/lease
 * exit sealing across inliner and PEA drain paths. */
typedef struct {
    uint32_t viters;
    uint32_t leases;
} MJActiveRegions;

typedef enum {
    MJ_EDGE_CONTINUE    = 0,
    MJ_EDGE_INTERPRET   = 1,
    MJ_EDGE_MATERIALIZE = 2,
    MJ_EDGE_RAISE       = 3,
    MJ_EDGE_OBSERVER    = 4,
} MJTransitionKind;

enum {
    MJ_TR_OBL_NODRAIN_CLOSE = 1u << 0,
    MJ_TR_OBL_CHECK_SWITCH  = 1u << 1,
    MJ_TR_OBL_INLINE_DRAIN  = 1u << 2,
};

typedef struct {
    int32_t          from_bid;
    uint32_t         origin_cw;
    uint32_t         resume_cw;
    MJActiveRegions  active;
    MJTransitionKind kind;
    uint8_t          obligations;
    int32_t          cold_bid;
    int32_t          cont_bid;
} MJTransition;

extern int _PyMethodCfg_WordIsExtEntry(const MJMethod *m, uint32_t w);
extern int32_t _PyMethodCfg_EntryWordOfBlock(const MJMethod *m, uint32_t bid);
extern MJEntryKind _PyMethodCfg_EntryKind(const MJMethod *m, int32_t bid);
extern int _PyMethodCfg_BlockIsExtEntry(const MJMethod *m, uint32_t bid);
extern void _PyMethodCfg_CollectExtEntries(const MJMethod *m, uint8_t *out_ext,
                                           uint32_t nb);
extern void _PyMethodCfg_ComputeReachable(const MJMethod *m, MJReachView view,
                                          uint8_t *out_reach, uint32_t *bfs_q);
extern int _PyMethodCfg_TransitionBegin(const MJMethod *m, int32_t from_bid,
                                        uint32_t origin_cw, uint32_t resume_cw,
                                        MJTransitionKind kind, MJTransition *out);
extern int _PyMethodCfg_TransitionFinish(MJBlockEmit *be, MJTransition *tr);
extern int _PyMethodCfg_EmitDrainGuardIR(_PyJitIR *ir, uint16_t snap,
                                         int check_switch);
extern int _PyMethodCfg_EmitInlineDrainIR(MJMethod *m, _PyJitIR *ir,
                                          uint32_t origin_cw,
                                          uint32_t resume_cw);

static inline int
mj_word_is_ext_entry(const MJMethod *m, uint32_t w)
{
    return _PyMethodCfg_WordIsExtEntry(m, w);
}

static inline int32_t
mj_cfg_entry_word_of_block(const MJMethod *m, uint32_t bid)
{
    return _PyMethodCfg_EntryWordOfBlock(m, bid);
}

static inline MJEntryKind
mj_cfg_entry_kind(const MJMethod *m, int32_t bid)
{
    return _PyMethodCfg_EntryKind(m, bid);
}

static inline int
mj_transition_begin(const MJMethod *m, int32_t from_bid,
                    uint32_t origin_cw, uint32_t resume_cw,
                    MJTransitionKind kind, MJTransition *out)
{
    return _PyMethodCfg_TransitionBegin(m, from_bid, origin_cw, resume_cw,
                                        kind, out);
}

static inline int
mj_transition_finish(MJBlockEmit *be, MJTransition *tr)
{
    return _PyMethodCfg_TransitionFinish(be, tr);
}

static inline int
mj_block_is_ext_entry(const MJMethod *m, uint32_t bid)
{
    return _PyMethodCfg_BlockIsExtEntry(m, bid);
}

static inline void
mj_collect_ext_entries(const MJMethod *m, uint8_t *out_ext, uint32_t nb)
{
    _PyMethodCfg_CollectExtEntries(m, out_ext, nb);
}

static inline int
mj_should_elide_opt_feedback(const MJMethod *m)
{
    if (m->tier != MJ_TIER_OPT) {
        return 0;
    }
    const PyInterpreterState *interp = _PyInterpreterState_GET();
    /* Under default production jit=on (warmup >= _PyJIT_WARMUP), OPT-tier
     * compilation runs after warmup profiling has settled, so inline
     * FbHeader.counter decrements and fb.RecordCallTarget calls are dead
     * profiling overhead. Preserve ticking under jit=always and low custom
     * test warmups so specialization-transition tests keep working. */
    return interp->ceval.jit_config.jit == _PyJIT_ON &&
           interp->ceval.jit_warmup >= _PyJIT_WARMUP;
}

static inline void
mj_compute_reachable(const MJMethod *m, MJReachView view,
                     uint8_t *out_reach, uint32_t *bfs_q)
{
    if (view == MJ_REACH_ALL && m->an_cache.dom_valid &&
        m->an_cache.dom_epoch == m->cfg_epoch &&
        m->an_cache.dt.nb == m->nblocks &&
        m->an_cache.dt.reach != NULL && m->an_cache.dt.reach != out_reach)
    {
        memcpy(out_reach, m->an_cache.dt.reach, (size_t)m->nblocks);
        return;
    }
    _PyMethodCfg_ComputeReachable(m, view, out_reach, bfs_q);
}

/* Provenance-tagged constant helpers (passes/effects.c). */
extern int _PyMethodJit_KeepalivePin(MJMethod *m, PyObject *obj);
extern int _PyMethodJit_KeepaliveContains(const MJMethod *m, PyObject *obj);
extern _PyJitRef _PyMethodJit_BeConstOrigin(MJBlockEmit *be, uint8_t rep,
                                            int64_t val, MJConstOrigin origin);
extern int _PyMethodInline_SnapshotFbFieldOrigin(const _PyFbHeader *fb,
                                                 uint16_t field, int handler,
                                                 int64_t *out_val,
                                                 MJConstOrigin *out_origin);

extern void _PyMethodJit_ComputeReachability(const MJMethod *m,
                                             uint8_t *reachable,
                                             uint32_t *bfs_q);
extern void _PyMethodJit_ThreadAndDedupCFG(MJMethod *m);
extern int _PyMethodJit_OptimizeCFG(MJMethod *m);
extern void _PyMethodJit_HoistBodyGate(MJMethod *m, uint32_t src_bid,
                                       int32_t host_bid);
extern void _PyMethodJit_AnnotateLoops(MJMethod *m);
extern void _PyMethodJit_MarkDeadFrameStores(_PyJitZone *zone,
                                             const _PyJitIR *ir,
                                             uint8_t **skip_ptr);
extern void _PyMethodJit_ComputeTplLiveness(MJMethod *m,
                                            const uint8_t *reachable,
                                            uint64_t *tpl_live_in,
                                            uint64_t *tpl_live_out);

extern const MJTryHandlerInfo *_PyMethodJit_FindTryHandler(
    const MJMethod *m, uint32_t py_word, PyObject *exc_type);
extern int32_t _PyMethodJit_EmitTryElideBlock(
    MJMethod *m, uint32_t py_word, MJFramePhase phase,
    const MJTryHandlerInfo *th, int32_t fallback_bid);

/* Home-storage abstraction unifying outer real-frame template expansion
 * (expand.c: FrameHomeOps) and inlined virtual-frame template expansion
 * (inline_vframe.c: VFrameHomeOps_Owned / VFrameHomeOps_Pure). */
typedef struct MJHomeOps {
    uint8_t owned;           /* 1 = real frame or Mode-1 vframe; 0 = Mode-0 pure */
    uint8_t is_vframe;       /* 0 = real frame; 1 = virtual frame */
    _PyJitRef (*load_slot)(void *ctx, MJBlockEmit *be, int slot);
    void      (*store_slot)(void *ctx, MJBlockEmit *be, int slot, _PyJitRef val);
    void      (*close_val)(void *ctx, MJBlockEmit *be, _PyJitRef val, int track_drain);
    int16_t   (*alloc_tpl)(void *ctx);
    _PyJitRef (*read_name)(void *ctx, MJBlockEmit *be, uint64_t name_idx);
    _PyJitRef (*frame_ref)(void *ctx, MJBlockEmit *be);
    _PyJitRef (*home_addr)(void *ctx, MJBlockEmit *be, int slot);
    const _PyFbHeader *(*fb_entry)(void *ctx);
    _PyJitRef (*read_val)(void *ctx, MJBlockEmit *be, uint16_t v);
    void      (*def_val)(void *ctx, MJBlockEmit *be, uint16_t v, _PyJitRef r);
} MJHomeOps;

#ifdef Py_JIT_IR_API_TEMPLATE_H
typedef struct {
    MJMethod *m;
    const _PyIRWord *words;
    PyCodeObject *code;
    uint32_t w;
    uint32_t wlen;
    const _PyJitTpl *tpl;
    const int64_t *consts;
    uint64_t *opd;
    uint8_t *opd_local;
    _PyJitRef *cur_val;
    int16_t *val_slot;
    uint8_t *val_rep;
    int8_t *val_recipe;
    int16_t *items_old_slot;
    int *nitems_old;
    void *recipes;          /* MJRecipe[MAX_RECIPES] */
    int *nrecipes;
    const MJHomeOps *home;
    void *home_ctx;
} MJTplWalk;

extern void _PyMethodJit_TplDecodeOperands(MJTplWalk *tw,
                                           const _PyFbHeader **out_fb);
extern _PyJitRef _PyMethodJit_TplArgRef(MJTplWalk *tw, MJBlockEmit *be,
                                        const _PyJitTplArg *a, uint8_t rep);
extern _PyJitRef _PyMethodJit_TplStructArg(MJTplWalk *tw, MJBlockEmit *be,
                                           const _PyJitTplArg *a,
                                           uint16_t size);
extern int _PyMethodJit_TplBuildOpArgs(MJTplWalk *tw, MJBlockEmit *be,
                                       const _PyJitTplOp *op,
                                       _PyJitRef *args, int64_t *imm,
                                       _PyJitRef *out_slot);
extern void _PyMethodJit_TplBindEdge(MJTplWalk *tw, MJBlockEmit *be,
                                     int edge_idx, _PyJitRef payload_ref);
extern int _PyMethodJit_TplExpandRecipe(MJTplWalk *tw, MJBlockEmit *be,
                                        const _PyJitTplOp *op);
extern int _PyMethodJit_TplReadRecipeField(MJTplWalk *tw, MJBlockEmit *be,
                                           const _PyJitTplOp *op,
                                           int guarded, int *handled);
extern int _PyMethodJit_TplExpandHomeOp(MJTplWalk *tw, MJBlockEmit *be,
                                        const _PyJitTplOp *op, int *handled);
extern int _PyMethodJit_TplEmitOpCore(MJTplWalk *tw, MJBlockEmit *be,
                                      const _PyJitTplOp *op,
                                      const _PyJitTplOp *next_op,
                                      const _PyJitRef *args, int n, int64_t imm,
                                      int32_t check_bail_bid,
                                      int allow_check_inline);
#endif  /* Py_JIT_IR_API_TEMPLATE_H */

/* Seal all live virtual-iterator regions so every exit edge to the interpreter
 * passes through a guarded materialization trampoline (special_containers.c).
 * Idempotent: safe to re-run after CFG passes add new guard-exit blocks. */
extern int _PyMethodSpecial_FinalizeVirtualIters(MJMethod *m);

/* Exception-free async-generator exhaustion & step helpers (ceval.c,
 * rop_externs_frame.c) used by Method-JIT Send.AsyncGen lowering. */
extern int _PyEval_FastAsyncGenExhaust(PyThreadState *tstate,
                                       _PyInterpreterFrame *frame,
                                       uint32_t expected_handler_w);
extern PyValue _PyMethodJit_SendAsyncGenStep(PyValueBorrow recv,
                                             const PyValue *args,
                                             Py_ssize_t nargs,
                                             PyObject *kwnames);

/* ---- Close-mode accessors and mutators for own.Close instructions ---- */

/* Single Method-JIT gateway for reading and updating own.Close immediate mode
 * flags (nodrain, safe_dealloc, and typed freelist hints). Designed to delegate
 * directly to shared JitCloseMode / _PyJitClose_Mode / _PyJitIR_SetCloseMode. */
typedef enum {
    MJ_CLOSE_DRAINING = 0,
    MJ_CLOSE_NODRAIN  = 1,
} MJCloseMode;

static inline MJCloseMode
mj_ins_close_mode(const _PyJitIns *ins)
{
    assert(ins != NULL && ins->op == _PyJIT_OP_own_Close);
    return (ins->imm & _PyJIT_CLOSE_NODRAIN) != 0
        ? MJ_CLOSE_NODRAIN : MJ_CLOSE_DRAINING;
}

static inline int
mj_ins_close_is_nodrain(const _PyJitIns *ins)
{
    return mj_ins_close_mode(ins) == MJ_CLOSE_NODRAIN;
}

static inline int64_t
mj_close_imm_build(MJCloseMode mode, int safe_dealloc, uint8_t type_hint)
{
    int64_t imm = (mode == MJ_CLOSE_NODRAIN || safe_dealloc)
        ? _PyJIT_CLOSE_NODRAIN : 0;
    if (safe_dealloc) {
        imm |= _PyJIT_CLOSE_SAFE_DEALLOC;
    }
    if (type_hint != 0) {
        imm |= ((int64_t)(type_hint & _PyJIT_CLOSE_TYPE_MASK)
                << _PyJIT_CLOSE_TYPE_SHIFT);
    }
    return imm;
}

static inline void
mj_ins_set_close_mode(_PyJitIns *ins, MJCloseMode mode)
{
    assert(ins != NULL && ins->op == _PyJIT_OP_own_Close);
    if (mode == MJ_CLOSE_NODRAIN) {
        ins->imm |= _PyJIT_CLOSE_NODRAIN;
    }
    else {
        assert((ins->imm & _PyJIT_CLOSE_SAFE_DEALLOC) == 0);
        ins->imm &= ~((int64_t)_PyJIT_CLOSE_NODRAIN);
    }
}

static inline void
mj_ins_set_close_nodrain(_PyJitIns *ins)
{
    mj_ins_set_close_mode(ins, MJ_CLOSE_NODRAIN);
}

static inline int
mj_ins_set_close_safe_dealloc(_PyJitIns *ins)
{
    assert(ins != NULL && ins->op == _PyJIT_OP_own_Close);
    int64_t want = ins->imm | _PyJIT_CLOSE_NODRAIN | _PyJIT_CLOSE_SAFE_DEALLOC;
    if (ins->imm == want) {
        return 0;
    }
    ins->imm = want;
    return 1;
}

static inline int
mj_ins_set_close_type_hint(_PyJitIns *ins, uint8_t type_hint, int safe_dealloc)
{
    assert(ins != NULL && ins->op == _PyJIT_OP_own_Close);
    MJCloseMode mode = (safe_dealloc || mj_ins_close_is_nodrain(ins))
        ? MJ_CLOSE_NODRAIN : MJ_CLOSE_DRAINING;
    int is_safe = safe_dealloc || !_PyJitClose_MayInvokeDealloc(ins);
    int64_t want = mj_close_imm_build(mode, is_safe, type_hint);
    if (ins->imm == want) {
        return 0;
    }
    ins->imm = want;
    return 1;
}

/* Native code generation (method/codegen.c): allocate, lower, place, and seal
 * into unit. Returns 0 on success, -1 on failure. */
extern int _PyMethodJit_EmitMethod(MJMethod *m);

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_INTERNAL_H */
