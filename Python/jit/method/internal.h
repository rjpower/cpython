/*
 * Shared CFG, IR-builder, and unit-metadata types bridging Method JIT planning,
 * template/inline expansion, optimization passes, and codegen. Defines
 * JitBlockId, MJMethod, MJEbbState, MJBlockEmit, MJWordInfo, and the sole
 * _PyMethodCfg_* CFG API (concrete MJBlock layout lives privately in
 * method/cfg_impl.h).
 *
 * Guard indices stay paired 1:1 with block IR snapshots and every CFG read or
 * mutation routes through _PyMethodCfg_* and cfg_iter.h so cfg_epoch, region
 * sealing, and auxiliary cold/resume edges stay synchronized by construction.
 * Public JIT-core entry points live in api/jit_method.h.
 */

#ifndef Py_JIT_METHOD_INTERNAL_H
#define Py_JIT_METHOD_INTERNAL_H

#include "pycore_fb_poly.h"
#include "pycore_ir.h"
#include "pycore_jit.h"
#include "jit_ir.h"
#include "jit_facts.h"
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

/* Strong 4-byte value handle for a block index in MJCfgStore.blocks[].
 * Prevents silent mixing of block IDs, bytecode word indices, and SSA refs. */
typedef struct {
    int32_t v;
} JitBlockId;

static_assert(sizeof(JitBlockId) == sizeof(int32_t),
              "JitBlockId must remain a 4-byte register value");

#define JIT_BLOCK_NONE ((JitBlockId){-1})

static inline JitBlockId
jit_block_id(int32_t v)
{
    return (JitBlockId){v};
}

static inline int
jit_block_is_valid(JitBlockId b)
{
    return b.v >= 0;
}

static inline int
jit_block_eq(JitBlockId a, JitBlockId b)
{
    return a.v == b.v;
}

/* Strong handle for an outlined empty terminal exit stored in MJExitTable
 * inside MJCfgStore (cfg_impl.h). Eliminates zero-instruction terminal
 * MJBlock allocations from the SSA CFG while preserving exact V65-V68
 * verifier soundness and deduplicated cold-stub emission in codegen.c. */
typedef struct {
    uint32_t v;
} MJExitId;
static_assert(sizeof(MJExitId) == sizeof(uint32_t),
              "MJExitId must remain a 4-byte register value");

#define MJ_EXIT_NONE ((MJExitId){UINT32_MAX})

typedef enum {
    MJ_EXIT_INTERPRET = 0,
    MJ_EXIT_MISS      = 1,
    MJ_EXIT_RAISE     = 2,
    MJ_EXIT_REDIRECT  = 3,
} MJExitKind;

typedef struct {
    uint32_t word;
    uint32_t entry;        /* exit_entry for MJ_EXIT_RAISE */
    uint8_t  kind;         /* MJExitKind */
    uint8_t  use_frame_ip; /* for MJ_EXIT_RAISE */
} MJExitAction;

/* Strong target handle for CFG edges that may target either a real MJBlock
 * (raw >= 0) or an outlined leaf exit in MJExitTable (raw <= -2).
 * raw == -1 is MJ_TARGET_NONE (matches JIT_BLOCK_NONE). */
typedef struct {
    int32_t raw;
} MJTarget;
static_assert(sizeof(MJTarget) == sizeof(int32_t),
              "MJTarget must remain a 4-byte register value");

#define MJ_TARGET_NONE ((MJTarget){-1})

static inline int
mj_raw_is_exit(int32_t raw)
{
    return raw <= -2;
}

static inline MJExitId
mj_raw_to_exit(int32_t raw)
{
    assert(raw <= -2);
    return (MJExitId){(uint32_t)(-(raw + 2))};
}

static inline int32_t
mj_exit_to_raw(MJExitId eid)
{
    assert(eid.v < (uint32_t)INT32_MAX - 2u);
    return -(int32_t)(eid.v + 2u);
}

static inline MJTarget
mj_target_from_raw(int32_t raw)
{
    return (MJTarget){raw};
}

static inline MJTarget
mj_target_from_block(JitBlockId b)
{
    assert(b.v >= -1);
    return (MJTarget){b.v};
}

static inline MJTarget
mj_target_from_exit(MJExitId eid)
{
    return (MJTarget){mj_exit_to_raw(eid)};
}

static inline int
mj_target_is_valid(MJTarget t)
{
    return t.raw != -1;
}

static inline int
mj_target_is_block(MJTarget t)
{
    return t.raw >= 0;
}

static inline int
mj_target_is_exit(MJTarget t)
{
    return t.raw <= -2;
}

static inline JitBlockId
mj_target_block(MJTarget t)
{
    assert(t.raw >= 0);
    return jit_block_id(t.raw);
}

static inline MJExitId
mj_target_exit(MJTarget t)
{
    return mj_raw_to_exit(t.raw);
}

static inline int
mj_target_eq(MJTarget a, MJTarget b)
{
    return a.raw == b.raw;
}

/* Method-only terminator payload descriptors (backend-visible payloads live in
 * target/api/jit_method_target.h). */
typedef struct {
    _PyJitRef cond;
} MJTermBranch;

typedef struct {
    uint16_t call_op;
    uint8_t call_nargs;
    uint8_t ncases;
    uint8_t drain_after;
    uint8_t writes_slots_direct;
    _PyJitRef call_args[_PyJIT_MAX_ARGS + 1];
    _PyJitRef call_out_slot;
    int16_t payload_slot[MJ_MAX_CASES];  // >= 0: tpl_slot index, -1: none
    int16_t second_slot[MJ_MAX_CASES];   // >= 0: tpl_slot for 2nd payload word, -1: none
} MJTermCases;

typedef struct {
    uint32_t word;
    _PyJitRef child;
    _PyJitRef dst_off;
    _PyJitRef first;
    _PyJitRef count;
} MJTermTakeArgs;

typedef struct {
    uint32_t word;
    int64_t kept_slot;
} MJTermSpendArgs;

typedef struct {
    uint32_t word;
    uint32_t slots_tv;       /* > 0 => __slots__ type_version for inline mimalloc lowering */
    _PyJitRef cls;
    int16_t result_slot;
    uint8_t publish_ip;      /* 1 => publish frame->instr_ptr on slow path */
    uint8_t retire_operands; /* 1 => pass &m->words[word] so AllocInit retires root call operands on OOM */
} MJTermAllocInit;

/* Read-only aggregate views returned by _PyMethodCfg_* accessors. */
typedef struct {
    uint8_t kind;            /* 0=none, 1=single value, 2=2-tuple */
    int16_t slot0;           /* tpl_slot for fast return value 0, or -1 */
    int16_t slot1;           /* tpl_slot for fast return value 1, or -1 */
} MJFastRetInfo;

typedef struct {
    uint64_t uncounted;
    uint64_t ints;
    uint64_t floats;
} MJBlockSlotMasks;

typedef struct MJMethod MJMethod;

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
extern void _PyMethodEffects_SummarizeTerm(const MJMethod *m, JitBlockId bid,
                                           MJTermEffects *out);
extern uint64_t _PyMethodEffects_TermEdgeTplDefs(const MJMethod *m,
                                                 JitBlockId bid, int succ_idx);
extern int _PyMethodEffects_TermEdgeTplDefSlots(const MJMethod *m,
                                                JitBlockId bid, int succ_idx,
                                                int16_t out[2]);
extern int _PyMethodCfg_TermNSucc(const MJMethod *m, JitBlockId bid);

static inline const MJTermSpec *
mj_term_spec(MJTermKind term)
{
    assert((unsigned)term < (unsigned)MJ_TERM_COUNT);
    return &_PyMethodTermSpec[(unsigned)term];
}

static inline void
mj_term_effects(const MJMethod *m, JitBlockId bid, MJTermEffects *out)
{
    _PyMethodEffects_SummarizeTerm(m, bid, out);
}

static inline uint64_t
mj_term_edge_tpl_defs(const MJMethod *m, JitBlockId bid, int succ_idx)
{
    return _PyMethodEffects_TermEdgeTplDefs(m, bid, succ_idx);
}

static inline int
mj_term_nsucc(const MJMethod *m, JitBlockId bid)
{
    return _PyMethodCfg_TermNSucc(m, bid);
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

/* Declarative compilation profile computed once from (tier, effort) so
 * passes/pass.c, snap.c, and codegen.c agree on enabled optimization and
 * codegen features without split-brain between COMPACT and TIER_BASELINE. */
typedef struct {
    uint32_t pass_mask;         /* Enabled optional passes in mj_passes[] */
    uint8_t  run_opt_cfg;       /* 1 = run _PyMethodJit_OptimizeCFG */
    uint8_t  enable_snap;       /* Deferred temp-slot guard snapshots */
    uint8_t  enable_carries;    /* Cross-block register carries & validation */
    uint8_t  enable_pinned;     /* Callee-saved pinned locals & writeback */
    uint8_t  enable_known_zero; /* Known-zero temp-slot dataflow analysis */
} MJCompileProfile;

/* Cold fallback expansion policy categories gated by
 * mj_should_expand_rich_fallback(). */
typedef enum {
    MJ_FALLBACK_ATTR_SET_L1    = 0, /* AttrWrite.ShapeAdd cold L1 + dict-probe tree */
    MJ_FALLBACK_BAKED_GLOBAL   = 1, /* GlobalRead watched-dict cold template copy */
    MJ_FALLBACK_MI_HEAP        = 2, /* Secondary inline mi_heap pop behind freelist */
    MJ_FALLBACK_ISINSTANCE_TUP = 3, /* Dynamic isinstance 2-tuple cold slow path */
    MJ_FALLBACK_DICT_SIBLING   = 4, /* Monomorphic u8 dict u16/u32 cold sibling */
} MJFallbackKind;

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
    MJ_SPECIAL_SEND_ASYNC_GEN,
    MJ_SPECIAL_SEND_GENERIC,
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

/* Const-correct pull iterator over the SSA _PyJitRef values read by a block's
 * terminator (initialized by _PyMethodCfg_TermUses in passes/cfg.c). */
typedef struct {
    _PyJitRef refs[MJ_MAX_TERM_REFS];
    uint8_t   index;
    uint8_t   count;
} MJTermUseIter;

extern MJTermUseIter _PyMethodCfg_TermUses(const MJMethod *m, JitBlockId bid);

static inline MJTermUseIter
mj_term_uses(const MJMethod *m, JitBlockId bid)
{
    return _PyMethodCfg_TermUses(m, bid);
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

/* Unified IR rewriter entry point for Method-JIT blocks (defined in cfg.c):
 * opens a JIT_RW_EDIT (in-place, auto-dirtying, keeper+terminator aware) or
 * JIT_RW_REBUILD (streaming fresh IR with snaps/frames and boundary commit)
 * JitRewriter bound to block `bid`. */
extern JitRewriter *_PyMethodCfg_BeginRewrite(MJMethod *m, JitBlockId bid,
                                              JitRwMode mode);
extern void _PyMethodCfg_RemapTermRefs(MJMethod *m, JitBlockId bid,
                                       const JitRemap *remap);
extern int _PyMethodCfg_CompactBlockIR(MJMethod *m, JitBlockId bid);

static inline int
mj_ref_used_by_term(const MJMethod *m, JitBlockId bid, _PyJitRef r)
{
    MJTermUseIter it = _PyMethodCfg_TermUses(m, bid);
    _PyJitRef tr;
    while (mj_term_use_next(&it, &tr)) {
        if (tr == r) {
            return 1;
        }
    }
    return 0;
}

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
    const void *shared_interpret_stub; // shared cold interpret entry stub (or NULL)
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
 * Hot reasons emit entry trampolines in .hot; EXC_HANDLER and CALL_CONT_COLD
 * emit compact cold stubs in .cold; all other non-enterable words omit cold
 * stubs and point entries[w] directly to _PyEval_JitInterpret. */
typedef enum {
    MJ_ENTRY_FUNC           = 1u << 0, /* word 0 normal method entry */
    MJ_ENTRY_CALL_CONT      = 1u << 1, /* return after frame-pushing call or unlowered word */
    MJ_ENTRY_GEN_RESUME     = 1u << 2, /* Resume / post-Yield / post-Send / gen completion */
    MJ_ENTRY_OSR_LOOP       = 1u << 3, /* OSR / loop header targeted by a backward jump */
    MJ_ENTRY_EXC_HANDLER    = 1u << 4, /* exception handler landing pad (cold) */
    MJ_ENTRY_TRACE_EXIT     = 1u << 5, /* leader in looping unit (pruned unless enterable) */
    MJ_ENTRY_LEADER_COLD    = 1u << 6, /* other internal CFG leader (pruned) */
    MJ_ENTRY_CALL_CONT_COLD = 1u << 7, /* cold return after fast_call/inlined fallback */
} MJEntryReason;

#define MJ_ENTRY_HOT_MASK \
    (MJ_ENTRY_FUNC | MJ_ENTRY_CALL_CONT | MJ_ENTRY_GEN_RESUME | MJ_ENTRY_OSR_LOOP)

#define MJ_ENTRY_KEEP_MASK \
    (MJ_ENTRY_HOT_MASK | MJ_ENTRY_EXC_HANDLER | MJ_ENTRY_CALL_CONT_COLD | \
     MJ_ENTRY_TRACE_EXIT)

/* Authoritative per-word external entry plan computed once in codegen right
 * after CFG simplification, dead-OSR elision, and Jump.Warm adapter fixups.
 * Drives carry planning (E6), external entry emission, unit dispatch tables,
 * and unit->rejoin_bits from a single source of truth. */
typedef struct {
    uint8_t entry_reasons;      /* MJEntryReason bitmask */
    uint8_t want_ext_entry;     /* 1 iff a compiled external entry is emitted */
    uint8_t can_rejoin;         /* 1 iff unit->rejoin_bits[w] is set */
    uint8_t is_hot;             /* hot MJ_ENTRY_HOT_MASK bits (layout only) */
    uint8_t is_guarded_adapter; /* 1 iff cold guarded adapter on Jump.Warm */
    uint8_t is_uncond_bail;     /* 1 iff entry_bid unconditionally bails */
    int32_t entry_bid;          /* target block id for compiled entry, or -1 */
} MJWordEntryPlan;

/* Carry-in kind per block passed to post-codegen verifier (E6). */
typedef enum {
    MJ_CARRY_IN_NONE    = 0, /* no incoming register carries */
    MJ_CARRY_IN_UNIFORM = 1, /* block->label expects live carried registers */
    MJ_CARRY_IN_SPLIT   = 2, /* block->label is a zero-carry reload stub */
} MJCarryInKind;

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
} MJMethodBudget;

typedef MJMethodBudget MJCompileBudget;

typedef struct {
    uint32_t nb;
    uint32_t root;
    uint32_t cfg_epoch;
#if !defined(NDEBUG) || defined(Py_DEBUG)
    const MJMethod *owner;
#endif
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

/* Opaque CFG storage owned by passes/{cfg,dom,verify}.c (concrete layout in
 * private method/cfg_impl.h: blocks[], nblocks, blocks_cap, cfg_epoch, and
 * MJRegionTable). */
typedef struct MJCfgStore MJCfgStore;

/* Opaque epoch-checked analysis cache owned by passes/{pass,dom}.c (concrete
 * layout in private method/pass_impl.h). */
typedef struct MJAnalysisCache MJAnalysisCache;

/* Structured region descriptors: planned zero-alloc virtual-iterator loops,
 * pure try/except elision handlers, and nested Mode-1 materialization chains. */
typedef struct {
    MJVirtualIterLoop viters[MJ_MAX_VITER_LOOPS];
    int               nviter_loops;
    MJTryHandlerInfo *try_handlers;
    uint16_t          ntry_handlers;
    MJMatChain       *mat_chains;
} MJMethodRegions;

/* Planning, specialization hints, watched dict cells, ABI eligibility, and
 * codegen layout state shared across plan.c, expand.c, passes/, and codegen.c. */
typedef struct {
    /* Max cross-block template value slots used by any word */
    uint32_t max_tpl_slots;
    /* Total Jump.Warm sites */
    uint32_t nsites;
    /* 1 if unit originally had >= 1 Jump.Warm OSR site before dead-site elision */
    uint8_t  had_osr_sites;
    /* Inlined callee word budget spent in this caller */
    uint32_t inline_words_used;
    /* Conservative bitmask of local slots [0..63] read anywhere in m->words */
    uint64_t local_read_mask;
    /* 1 when total lowered Unpack elements exceed MJ_UNPACK_INLINE_BUDGET */
    uint8_t  compact_unpack;
    /* Set by plan.c when at least one feedback entry has executed */
    uint8_t  has_profile;
    /* Demand-driven saved type_epoch tpl_slot + 1 (0 = unused) */
    uint16_t epoch_tpl_slot_plus1;
    /* Bitmask of tpl_slots holding purely borrowed / reconstructible caches
     * (epoch cache, LICM hoisted pointers/scalars). These never hold owned
     * references, PEA virtual objects, or inlined vframe state, so they do
     * not block observer-fence transitions to the interpreter. */
    uint64_t cache_tpl_mask;

    /* Compile-time globals/builtins dict snapshot from triggering frame
     * (borrowed for compile duration) and acquired watch cells. */
    PyObject   *compile_globals;
    PyObject   *compile_builtins;
    MJDictCell *globals_cell;
    MJDictCell *builtins_cell;

    /* Lazily-computed forward may-be-written masks for inline RetireFixed */
    uint64_t *local_may_write;
    uint8_t  *discard_may_write;
    int8_t    local_may_write_done;

    /* Compile-time 2D memoryview scalar-format & contiguous-inner-stride hints
     * sampled from evaluating->slots[0..63] (always runtime-guarded). */
    uint8_t            mv2d_fmt_hint[64];
    uint8_t            mv2d_contig_hint[64];
    /* Compile-time METH_VALUE PyMethodDef* hints sampled from
     * evaluating->slots[0..63] (always runtime-guarded by type and ml). */
    const PyMethodDef *cfunc_ml_hint[64];

    /* Shared Return.Empty completion tails cached during expansion (expand.c).
     * Zero-initialized by MJMethod setup (*_plus1 == 0 means unset). */
    int32_t shared_ret_deliver_bid_plus1;
    int32_t shared_ret_funcobj_bid_plus1;
    int16_t shared_ret_deliver_p0;
    int16_t shared_ret_deliver_p1;
    uint8_t enable_shared_ret_tails;

    /* Fast native call/ret ABI (fast_entry & fast_entry_tuple2) */
    uint8_t  can_fast_entry;
    uint8_t  can_fast_tuple2;
    uint8_t  has_fast_entry;
    uint8_t  has_fast_tuple2;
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

    /* Populated by codegen.c for observability dumps and frame layout */
    uint8_t *reachable;
    uint32_t frame_size;

    /* Hot read-only and mutable locals pinned in callee-saved registers */
    int      npinned_locals;
    uint16_t pinned_slot[MJ_MAX_PINNED_LOCALS];
    uint8_t  pinned_reg[MJ_MAX_PINNED_LOCALS];
    uint8_t  pinned_is_mut[MJ_MAX_PINNED_LOCALS];
} MJMethodPlan;

/* Optimization telemetry counters and annotation recording toggle. */
typedef struct {
    uint32_t pea_tuples_sunk;
    uint32_t dead_stores_elided;
    uint32_t const_guards_folded;
    uint32_t sunk_temp_copies;
    uint32_t rc_ops_elided;
    uint8_t  record_annotations;
} MJMethodStats;

struct MJMethod {
    /* Compilation input, word plan, provenance, and scratch arena */
    PyCodeObject    *code;
    _PyCodeExec     *exec;
    _PyJitUnit      *unit;
    const _PyIRWord *words;
    uint32_t         nwords;
    _PyJitZone       zone;
    JitLocTable     *loctab;
    MJWordInfo      *winfo;

    /* Sealed CFG storage (cfg_impl.h), analysis cache (pass_impl.h), and
     * unit-scoped LIFO value-fact scratch pool (ir/facts.c). */
    MJCfgStore          *cfg;
    MJAnalysisCache     *an_cache;
    _PyJitFactsScratch  *facts_scratch;

    /* Cohesive compilation facets */
    MJMethodRegions  regions;
    MJMethodPlan     plan;
    MJMethodStats    stats;
    MJMethodBudget   budget;
    MJKeepalive      keepalive;

    uint8_t          tier;
    int              failed;
};

/* Forward declarations for inline freshness & budget helpers below. */
extern int _PyMethodCfg_Init(MJMethod *m);
extern uint32_t _PyMethodCfg_NumBlocks(const MJMethod *m);
extern uint32_t _PyMethodCfg_Epoch(const MJMethod *m);

/* Verify that an epoch-stamped MJDomTree handle still matches its owning
 * MJMethod's live cfg_epoch and block count (no-op in release builds). */
static inline void
mj_dom_assert_fresh(const MJDomTree *dt)
{
#if !defined(NDEBUG) || defined(Py_DEBUG)
    assert(dt != NULL);
    if (dt->owner != NULL) {
        assert(dt->cfg_epoch == _PyMethodCfg_Epoch(dt->owner));
        assert(dt->nb == _PyMethodCfg_NumBlocks(dt->owner));
    }
#else
    (void)dt;
#endif
}

/* O(1) dominance check using Euler-tour intervals (dom_pre/dom_post) when
 * populated by _PyMethodOpt_DomComputeIdom, falling back to an idom walk
 * if a caller constructed a minimal MJDomTree without Euler timestamps. */
static inline int
mj_dom_dominates(const MJDomTree *dt, uint32_t a, uint32_t b)
{
    mj_dom_assert_fresh(dt);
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
    return mj_work(m, (uint64_t)_PyMethodCfg_NumBlocks(m) * 4u + 1u);
}

/* Intra-EBB value, fact, unbox, and object-field forwarding state
 * (shared between expand.c and inline_vframe.c).
 *
 * MJ_FACT_INT / MJ_FACT_FLOAT / MJ_FACT_NUMBER denote INLINE tagged values
 * (int51 / non-NaN inline float / inline number), never heap PyLongObject or
 * heap PyFloatObject; MJ_FACT_UNCOUNTED denotes inline, NULL, or immortal. */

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
        !_PyJitIR_HasLocs(ir) || ins_idx >= _PyJitIR_NIns(ir))
    {
        return -1;
    }
    JitLocId lid = _PyJitIR_InsLoc(ir, ins_idx);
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

/* Forward declarations for inline loc helpers below. */
extern const _PyJitIR *_PyMethodCfg_BlockIR(const MJMethod *m, JitBlockId bid);
extern _PyJitIR *_PyMethodCfg_BlockIRMut(MJMethod *m, JitBlockId bid);
extern int32_t _PyMethodCfg_PyWord(const MJMethod *m, JitBlockId bid);
extern JitLocId _PyMethodCfg_TermLoc(const MJMethod *m, JitBlockId bid);

/* Attach an explicit resume word to an already-emitted JIT_LOC_CLOSE_TAIL
 * instruction by appending a new immutable JitLocEntry (never mutating in place). */
static inline void
mj_tag_close_tail_resume(MJMethod *m, JitBlockId bid, uint32_t ins_idx,
                         uint32_t py_word, uint32_t resume_word)
{
    _PyJitIR *ir = _PyMethodCfg_BlockIRMut(m, bid);
    if (m->loctab == NULL || ir == NULL || !_PyJitIR_HasLocs(ir) ||
        ins_idx >= _PyJitIR_NIns(ir))
    {
        return;
    }
    JitLocId old_id = _PyJitIR_InsLoc(ir, ins_idx);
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
    _PyJitIR_SetInsLoc(ir, ins_idx, nid);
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
mj_block_drain_word(const MJMethod *m, JitBlockId bid)
{
    const JitLocEntry *e = _PyJitLocTable_Get(
        m->loctab, _PyMethodCfg_TermLoc(m, bid));
    if (e != NULL && e->kind == (uint8_t)JIT_LOC_DRAIN && e->aux < m->nwords) {
        return e->aux;
    }
    return UINT32_MAX;
}

/* Return a valid non-JIT_LOC_NONE location for synthetic instructions emitted
 * into block bid outside MJBlockEmit (e.g. pass prepends or cold drain stubs). */
static inline JitLocId
mj_block_default_loc(MJMethod *m, JitBlockId bid)
{
    if (jit_block_is_valid(bid)) {
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        if (ir != NULL && _PyJitIR_NIns(ir) > 0) {
            JitLocId l0 = _PyJitIR_InsLoc(ir, 0);
            if (l0 != JIT_LOC_NONE) {
                return l0;
            }
        }
        JitLocId tloc = _PyMethodCfg_TermLoc(m, bid);
        if (tloc != JIT_LOC_NONE) {
            return tloc;
        }
    }
    int32_t pw = jit_block_is_valid(bid) ? _PyMethodCfg_PyWord(m, bid) : -1;
    uint32_t cw = (pw >= 0 && (uint32_t)pw < m->nwords)
        ? (uint32_t)pw : JIT_LOC_NO_CW;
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

/* Return the root Python word index for instructions originating from block bid
 * (last instruction loc -> term_loc -> block py_word), or JIT_LOC_NO_CW when
 * the block is purely synthetic. */
static inline uint32_t
mj_block_origin_word(const MJMethod *m, JitBlockId bid)
{
    if (jit_block_is_valid(bid)) {
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        if (m->loctab != NULL && ir != NULL && _PyJitIR_HasLocs(ir)) {
            uint32_t nins = _PyJitIR_NIns(ir);
            for (uint32_t k = nins; k-- > 0; ) {
                JitLocId lid = _PyJitIR_InsLoc(ir, k);
                if (lid != JIT_LOC_NONE) {
                    uint32_t cw = mj_loc_root_cw(m->loctab, lid);
                    if (cw < m->nwords) {
                        return cw;
                    }
                }
            }
        }
        if (m->loctab != NULL) {
            JitLocId tloc = _PyMethodCfg_TermLoc(m, bid);
            if (tloc != JIT_LOC_NONE) {
                uint32_t cw = mj_loc_root_cw(m->loctab, tloc);
                if (cw < m->nwords) {
                    return cw;
                }
            }
        }
        int32_t pw = _PyMethodCfg_PyWord(m, bid);
        if (pw >= 0 && (uint32_t)pw < m->nwords) {
            return (uint32_t)pw;
        }
    }
    return JIT_LOC_NO_CW;
}

/* Return the root Python word index for guard_idx inside block bid, falling
 * back to mj_block_origin_word(m, bid). */
static inline uint32_t
mj_guard_origin_word(const MJMethod *m, JitBlockId bid, uint16_t guard_idx)
{
    if (jit_block_is_valid(bid) && m->loctab != NULL) {
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        if (ir != NULL && _PyJitIR_HasLocs(ir)) {
            JitInsSpan sp = _PyJitIR_Span(ir);
            for (uint32_t k = 0; k < sp.n; k++) {
                if (sp.ins[k].snap == guard_idx) {
                    JitLocId lid = _PyJitIR_InsLoc(ir, k);
                    if (lid != JIT_LOC_NONE) {
                        uint32_t cw = mj_loc_root_cw(m->loctab, lid);
                        if (cw < m->nwords) {
                            return cw;
                        }
                    }
                    break;
                }
            }
        }
    }
    return mj_block_origin_word(m, bid);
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
    MJ_VERIFY_POST_CODEGEN,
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
extern void _PyMethodJit_VerifyPublishedUnit(const MJMethod *m,
                                             const MJWordEntryPlan *entry_plan,
                                             const uint8_t *reachable,
                                             const uint8_t *block_carry_in,
                                             const int32_t *block_hot_word,
                                             int32_t w0_entry_block);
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
static inline void
_PyMethodJit_VerifyPublishedUnit(const MJMethod *Py_UNUSED(m),
                                 const MJWordEntryPlan *Py_UNUSED(entry_plan),
                                 const uint8_t *Py_UNUSED(reachable),
                                 const uint8_t *Py_UNUSED(block_carry_in),
                                 const int32_t *Py_UNUSED(block_hot_word),
                                 int32_t Py_UNUSED(w0_entry_block))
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
extern int _PyMethodRuntime_IsSelfDivertingCallFn(const void *fn);
extern int _PyMethodPlan_CanLowerTemplate(const MJMethod *m, uint32_t w, int handler);
extern int _PyMethodPlan_CanLowerWord(const MJMethod *m, uint32_t w);
extern int _PyMethodPlan_Build(MJMethod *m);
extern int _PyMethodPlan_EnsureLocalMayWrite(MJMethod *m);
extern const _PyCodeExec *_PyMethodPlan_ResolveCallExec(const _PyIRWord *words,
                                                        uint32_t call_w);
static inline bool
mj_callee_exec_is_stable(const _PyCodeExec *exec)
{
    return _PyCodeExec_IsStable(exec);
}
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
/* ---- Strongly typed template-slot handle (JitTplSlot) ---- */

/* Zero-cost uint16_t newtype separating template slot indices from SSA
 * _PyJitRef values and raw ints so crossing the template-slot boundary
 * with a raw int is a C11 compile error. */
typedef struct {
    uint16_t idx;
} JitTplSlot;

static_assert(sizeof(JitTplSlot) == sizeof(uint16_t),
              "JitTplSlot must stay a zero-overhead uint16_t newtype");

#define JIT_TPL_SLOT(i) ((JitTplSlot){ .idx = (uint16_t)(i) })
#define JIT_TPL_SLOT_NONE ((JitTplSlot){ .idx = UINT16_MAX })

static inline JitTplSlot
jit_tpl_slot(uint16_t idx)
{
    assert(idx < MJ_EBB_MAX_TPL);
    return (JitTplSlot){ .idx = idx };
}

static inline int
jit_tpl_slot_valid(JitTplSlot slot)
{
    return slot.idx < MJ_EBB_MAX_TPL;
}

static inline JitTplSlot
jit_tpl_slot_add(JitTplSlot base, uint16_t offset)
{
    assert((uint32_t)base.idx + (uint32_t)offset < (uint32_t)MJ_EBB_MAX_TPL);
    return JIT_TPL_SLOT(base.idx + offset);
}

extern _PyJitRef _PyMethodJit_BeLoadTpl(MJBlockEmit *be, JitTplSlot slot, uint8_t rep);
extern void _PyMethodJit_BeStoreTpl(MJBlockEmit *be, JitTplSlot slot, _PyJitRef val);
extern _PyJitRef _PyMethodJit_BeLoadHome(MJBlockEmit *be, int slot);
extern void _PyMethodJit_BeStoreHome(MJBlockEmit *be, int slot, _PyJitRef val);
extern _PyJitRef _PyMethodJit_BeDup(MJBlockEmit *be, _PyJitRef v);
extern void _PyMethodJit_BeClose(MJBlockEmit *be, _PyJitRef v);
extern void _PyMethodJit_BeCloseEx(MJBlockEmit *be, _PyJitRef v, int nodrain);
extern int _PyMethodLower_TryExpandCallGenericFastPy(MJMethod *m, uint32_t w,
                                                     MJBlockEmit *ebb_be);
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
extern int _PyMethodJit_BeEmitDrainFence(MJBlockEmit *be, int32_t target_bid,
                                         int check_switch);
extern int _PyMethodJit_BeEmitFrameSpaceGuard(MJBlockEmit *be, _PyJitRef tstate,
                                              int64_t need_bytes, int32_t fallback_bid);
extern int _PyMethodJit_BeEmitSlotNoObjectCloseGuard(MJBlockEmit *be, int slot,
                                                     int32_t bail_bid);
extern _PyJitRef _PyMethodJit_BeLoadFieldCached(MJBlockEmit *be, _PyJitRef obj,
                                                  _PyJitFieldId field, uint8_t rep, int64_t imm);
extern _PyJitRef _PyMethodJit_BeLoadFieldIndexed(MJBlockEmit *be, _PyJitRef obj,
                                                   _PyJitRef idx, _PyJitFieldId field, uint8_t rep);
extern void _PyMethodJit_BeStoreField(MJBlockEmit *be, _PyJitRef obj,
                                      _PyJitFieldId field, int64_t imm,
                                      _PyJitRef val);
extern void _PyMethodJit_BeLoadCFunctionTarget(MJBlockEmit *be, _PyJitRef cf,
                                               _PyJitRef *meth_out, _PyJitRef *self_out);
extern void _PyMethodJit_BeInitField(MJBlockEmit *be, _PyJitRef obj, _PyJitFieldId field,
                                     int64_t imm, _PyJitRef val);
extern void _PyMethodJit_BeInitFieldIndexed(MJBlockEmit *be, _PyJitRef obj, _PyJitRef idx,
                                            _PyJitFieldId field, _PyJitRef val);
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
    int publish_ip_on_slow, int retire_operands, int16_t cls_slot,
    int16_t self_slot, int32_t post_alloc_bid, int32_t err_bid);

/* Small-callee inliner (inline_{plan,vframe,call}.c) */
extern int _PyMethodInline_IsCandidateHandler(uint16_t handler);
extern int _PyMethodJit_TryInlineCall(MJMethod *m, uint32_t w, int handler,
                                      MJBlockEmit *ebb_be);
extern int _PyMethodJit_TryInlineCallPoly(MJMethod *m, uint32_t w);

/* CFG/IR optimization & PEA passes (Python/jit/method/passes/) */

/* Copy cached reachability from m->an_cache when valid for the current
 * cfg_epoch (implemented in passes/dom.c). Returns 1 on hit, 0 on miss. */
extern int _PyMethodAn_TryCopyReach(const MJMethod *m, uint8_t *out_reach);
#if !defined(NDEBUG) || defined(Py_DEBUG)
extern uint64_t _PyMethodOpt_CfgFingerprint(const MJMethod *m);
#endif

/* Auxiliary edge identifiers (concrete fields live in method/cfg_impl.h). */
typedef enum {
    MJ_AUX_FAST_T2 = 0,
    MJ_AUX_RET1    = 1,
    MJ_AUX_RET2    = 2,
    MJ_AUX_TAIL_T2 = 3,
    MJ_AUX_LEAF_FB = 4,
    MJ_AUX_DIVERT  = 5,
    MJ_AUX_COUNT   = 6,
} MJAuxEdgeKind;

typedef enum {
    MJ_EDGE_SUCC  = 1u << 0,
    MJ_EDGE_GUARD = 1u << 1,
    MJ_EDGE_AUX   = 1u << 2,
    MJ_EDGE_ALL   = MJ_EDGE_SUCC | MJ_EDGE_GUARD | MJ_EDGE_AUX,
} MJEdgeKind;

/* Pull-iterator storage (populated by _PyMethodCfg_SuccIter / EdgeIter). */
typedef struct {
    int32_t succ[MJ_MAX_CASES];
    int     pos;
    int     nsucc;
    int     idx; /* successor slot index of the last yielded target, or -1 */
} MJSuccIter;

typedef struct {
    const int32_t *guard_targets;
    int32_t        succ[MJ_MAX_CASES];
    int32_t        aux[MJ_AUX_COUNT];
    uint16_t       pos;
    uint16_t       nsucc;
    uint16_t       nguards;
    uint8_t        phase; /* 0=succ, 1=guard, 2=aux, 3=done */
    uint8_t        kinds; /* bitmask of MJ_EDGE_* */
    uint8_t        kind;  /* MJ_EDGE_* of the last yielded edge */
    uint16_t       idx;   /* succ index, guard index, or MJAuxEdgeKind */
} MJEdgeIter;

/* Unified guard-edge + snapshot coupling descriptor.
 * Every guard index gi in [0, nguards) pairs one side-exit target block with
 * its snapshot record (ir->snaps[gi], enforcing nguards == ir->nsnaps). */
typedef struct {
    int32_t  target_bid;
    int      depart_ins; /* exact guard ins index k in block IR, or -1 if unattached */
    uint16_t snap_idx;
} MJGuard;

/* Unified CFG edge inspection descriptor (passes/dom.c).
 * Handles terminator successors, guard side-exit targets, and all 6 auxiliary
 * edges together. For MJ_EDGE_GUARD edges, `depart_ins` is the exact
 * instruction index `k` in block IR where the guard departs (or -1 if
 * unattached); for MJ_EDGE_SUCC and MJ_EDGE_AUX edges, `depart_ins` is -1. */
typedef struct {
    int32_t  target;
    int      depart_ins;
    uint8_t  kind;      /* MJ_EDGE_SUCC / MJ_EDGE_GUARD / MJ_EDGE_AUX */
    uint8_t  is_guard;  /* 1 iff kind == MJ_EDGE_GUARD */
    uint16_t idx;       /* succ index, guard index, or MJAuxEdgeKind */
} MJBlockEdge;

/* ---- Sole Method-JIT CFG read & mutation API (passes/cfg.c, passes/dom.c) ---- */

/* Region tracking & exit sealing */
extern int _PyMethodCfg_SyncRegions(MJMethod *m);
extern uint32_t _PyMethodCfg_BlockViterMask(const MJMethod *m, JitBlockId bid);
extern uint32_t _PyMethodCfg_BlockLeaseMask(const MJMethod *m, JitBlockId bid);
extern uint32_t _PyMethodCfg_HeaderOwnViterMask(const MJMethod *m,
                                                JitBlockId bid);
extern int _PyMethodCfg_IsRegionBoundary(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_MarkLeaseBoundary(MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_SetBlockRegions(MJMethod *m, JitBlockId bid,
                                         uint32_t viter_mask,
                                         uint32_t lease_mask);
extern JitBlockId _PyMethodCfg_SealExitForMasks(MJMethod *m,
                                                JitBlockId target_bid,
                                                uint32_t viter_mask,
                                                uint32_t lease_mask);
extern JitBlockId _PyMethodCfg_SealRegionExit(MJMethod *m, JitBlockId from_bid,
                                              JitBlockId target_bid);
extern int _PyMethodCfg_SealPending(MJMethod *m);
extern int _PyMethodCfg_HasPendingSeals(const MJMethod *m);
extern const uint32_t *_PyMethodCfg_ViterMaskTable(const MJMethod *m,
                                                   uint32_t *out_cap);

/* Block lifecycle */
extern JitBlockId _PyMethodCfg_AddBlock(MJMethod *m, int32_t py_word,
                                        uint8_t is_cold);
extern JitBlockId _PyMethodCfg_AddBlockFrom(MJMethod *m, int32_t py_word,
                                            uint8_t is_cold,
                                            JitBlockId parent_bid);
extern JitBlockId _PyMethodCfg_AddBlockInRegion(MJMethod *m, int32_t py_word,
                                                uint8_t is_cold,
                                                uint32_t viter_mask,
                                                uint32_t lease_mask);
extern JitBlockId _PyMethodCfg_GetMissBlock(MJMethod *m, uint32_t word);
extern JitBlockId _PyMethodCfg_GetInterpretBlock(MJMethod *m, uint32_t word);
extern int _PyMethodCfg_InheritNewBlocks(MJMethod *m, uint32_t nb_before,
                                         JitBlockId parent_bid);
extern int _PyMethodCfg_MoveBodyTo(MJMethod *m, JitBlockId src_bid,
                                   JitBlockId dst_bid);

/* Block IR & dirty state */
extern void _PyMethodCfg_ReplaceIR(MJMethod *m, JitBlockId bid,
                                   _PyJitIR *new_ir);
extern int _PyMethodCfg_IsIRDirty(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_MarkIRDirty(MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_ClearIRDirty(MJMethod *m, JitBlockId bid);
extern int _PyMethodCfg_RefOnlyUsedBy(const MJMethod *m, JitBlockId bid,
                                      _PyJitRef r, uint32_t only_k);

/* Block metadata & flags */
extern void _PyMethodCfg_SetPyWord(MJMethod *m, JitBlockId bid,
                                   int32_t py_word);
extern int _PyMethodCfg_IsCold(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_SetCold(MJMethod *m, JitBlockId bid, uint8_t is_cold);
extern int _PyMethodCfg_HasBodyGate(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_SetBodyGate(MJMethod *m, JitBlockId bid,
                                     uint8_t has_body_gate);
extern int _PyMethodCfg_NoExtEntry(const MJMethod *m, JitBlockId bid);
extern int _PyMethodCfg_MarkNoExtEntry(MJMethod *m, JitBlockId bid);
extern int _PyMethodCfg_HasViterDivert(const MJMethod *m, JitBlockId bid);
extern JitBlockId _PyMethodCfg_ViterDivertBid(const MJMethod *m,
                                              JitBlockId bid);
extern void _PyMethodCfg_SetViterDivert(MJMethod *m, JitBlockId bid,
                                        JitBlockId divert_bid);
extern void _PyMethodCfg_ClearViterDivert(MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_TransferViterDivert(MJMethod *m, JitBlockId src_bid,
                                             JitBlockId dst_bid);
extern int8_t _PyMethodCfg_ViterMatId(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_SetViterMatId(MJMethod *m, JitBlockId bid, int8_t vid);
extern int8_t _PyMethodCfg_ViterHdrId(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_SetViterHdrId(MJMethod *m, JitBlockId bid, int8_t vid);
extern uint8_t _PyMethodCfg_LoopDepth(const MJMethod *m, JitBlockId bid);
extern int16_t _PyMethodCfg_LoopId(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_SetTermLoc(MJMethod *m, JitBlockId bid, JitLocId loc);
extern MJFastRetInfo _PyMethodCfg_FastRet(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_SetFastRet(MJMethod *m, JitBlockId bid, uint8_t kind,
                                    int16_t slot0, int16_t slot1);
extern uint8_t _PyMethodCfg_FastDrainAfter(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_SetFastDrainAfter(MJMethod *m, JitBlockId bid,
                                           uint8_t flag);
extern JitBlockId _PyMethodCfg_FastT2Bid(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_SetFastT2Bid(MJMethod *m, JitBlockId bid,
                                      JitBlockId target);
extern MJBlockSlotMasks _PyMethodCfg_SlotMasks(const MJMethod *m,
                                               JitBlockId bid);
extern void _PyMethodCfg_SetSlotMasks(MJMethod *m, JitBlockId bid,
                                      MJBlockSlotMasks masks);
extern uint8_t _PyMethodCfg_WbMask(const MJMethod *m, JitBlockId bid);
extern uint8_t _PyMethodCfg_WbUncountedMask(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_SetWbMasks(MJMethod *m, JitBlockId bid,
                                    uint8_t wb_mask,
                                    uint8_t wb_uncounted_mask);
extern uint32_t _PyMethodCfg_AnnotFlags(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_OrAnnotFlags(MJMethod *m, JitBlockId bid,
                                      uint32_t flags);
extern uint8_t _PyMethodCfg_NumSunkCopies(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_GetSunkCopy(const MJMethod *m, JitBlockId bid,
                                     uint8_t idx, uint16_t *out_dst,
                                     uint16_t *out_src);
extern void _PyMethodCfg_AddSunkCopy(MJMethod *m, JitBlockId bid,
                                     uint16_t dst, uint16_t src);
extern void _PyMethodCfg_ClearSunkCopies(MJMethod *m, JitBlockId bid);

/* Outlined empty terminal exit table (stored opaquely in MJCfgStore) */
extern MJExitId _PyMethodCfg_InternExit(MJMethod *m, const MJExitAction *act);
extern uint32_t _PyMethodCfg_NumExits(const MJMethod *m);
extern const MJExitAction *_PyMethodCfg_ExitAction(const MJMethod *m,
                                                   MJExitId eid);
extern int _PyMethodCfg_OutlineEmptyExits(MJMethod *m);

/* Guards */
extern int _PyMethodCfg_AddGuard(MJMethod *m, JitBlockId bid,
                                 JitBlockId target);
extern int _PyMethodCfg_AddGuardTarget(MJMethod *m, JitBlockId bid,
                                       MJTarget target);
extern uint16_t _PyMethodCfg_NumGuards(const MJMethod *m, JitBlockId bid);
extern JitBlockId _PyMethodCfg_GuardTarget(const MJMethod *m, JitBlockId bid,
                                           uint16_t gi);
extern MJTarget _PyMethodCfg_GuardTargetEx(const MJMethod *m, JitBlockId bid,
                                           uint16_t gi);
extern _PyJitSnap *_PyMethodCfg_GuardSnap(const MJMethod *m, JitBlockId bid,
                                          uint16_t gi);
extern MJGuard _PyMethodCfg_GetGuard(const MJMethod *m, JitBlockId bid,
                                     uint16_t gi, int depart_ins);
extern void _PyMethodCfg_SetGuardTarget(MJMethod *m, JitBlockId bid,
                                        uint16_t gidx, JitBlockId target);
extern void _PyMethodCfg_SetGuardTargetEx(MJMethod *m, JitBlockId bid,
                                          uint16_t gidx, MJTarget target);
extern void _PyMethodCfg_RemoveGuard(MJMethod *m, JitBlockId bid,
                                     uint16_t gidx);
extern void _PyMethodCfg_TruncateGuards(MJMethod *m, JitBlockId bid,
                                        uint32_t keep_nins);

/* Terminator & edge queries */
extern MJTermKind _PyMethodCfg_TermKind(const MJMethod *m, JitBlockId bid);
extern JitBlockId _PyMethodCfg_Succ(const MJMethod *m, JitBlockId bid, int idx);
extern MJTarget _PyMethodCfg_SuccTarget(const MJMethod *m, JitBlockId bid,
                                        int idx);
extern void _PyMethodCfg_SetSuccTarget(MJMethod *m, JitBlockId bid, int idx,
                                       MJTarget target);
extern void _PyMethodCfg_SetJumpTarget(MJMethod *m, JitBlockId bid,
                                       MJTarget target);
extern void _PyMethodCfg_BlockSuccs(const MJMethod *m, JitBlockId bid,
                                    int32_t out[MJ_MAX_CASES], int *nout);
extern int _PyMethodCfg_AuxEdges(const MJMethod *m, JitBlockId bid,
                                 int32_t out[MJ_AUX_COUNT]);
extern int _PyMethodCfg_HasAuxEdges(const MJMethod *m, JitBlockId bid);
extern int _PyMethodCfg_VerifyAuxEdges(const MJMethod *m, JitBlockId bid,
                                       const char **out_err);
extern MJSuccIter _PyMethodCfg_SuccIter(const MJMethod *m, JitBlockId bid);
extern MJEdgeIter _PyMethodCfg_EdgeIter(const MJMethod *m, JitBlockId bid,
                                        uint8_t kinds);
extern void _PyMethodCfg_ForEachEdge(
    const MJMethod *m, JitBlockId bid,
    void (*fn)(const MJBlockEdge *edge, void *ctx), void *ctx);

/* Read-only per-kind terminator payload views */
extern const MJTermBranch *_PyMethodCfg_TermBranch(const MJMethod *m,
                                                   JitBlockId bid);
extern const MJTermCases *_PyMethodCfg_TermCases(const MJMethod *m,
                                                 JitBlockId bid);
extern const MJTermJumpWarm *_PyMethodCfg_TermJumpWarm(const MJMethod *m,
                                                       JitBlockId bid);
extern const MJTermTakeArgs *_PyMethodCfg_TermTakeArgs(const MJMethod *m,
                                                       JitBlockId bid);
extern const MJTermSpendArgs *_PyMethodCfg_TermSpendArgs(const MJMethod *m,
                                                         JitBlockId bid);
extern const MJTermAllocInit *_PyMethodCfg_TermAllocInit(const MJMethod *m,
                                                         JitBlockId bid);
extern const MJTermMaterialize *_PyMethodCfg_TermMaterialize(const MJMethod *m,
                                                             JitBlockId bid);
extern uint32_t _PyMethodCfg_MatBorrowedParamMask(const MJMethod *m,
                                                  JitBlockId bid);
extern const MJTermGenSuspend *_PyMethodCfg_TermGenSuspend(const MJMethod *m,
                                                           JitBlockId bid);
extern const MJTermGenReturn *_PyMethodCfg_TermGenReturn(const MJMethod *m,
                                                         JitBlockId bid);
extern const MJTermExit *_PyMethodCfg_TermExit(const MJMethod *m,
                                               JitBlockId bid);
extern const MJTermExitRaise *_PyMethodCfg_TermExitRaise(const MJMethod *m,
                                                         JitBlockId bid);
extern const MJTermDispatch *_PyMethodCfg_TermDispatch(const MJMethod *m,
                                                       JitBlockId bid);

/* Atomic terminator & edge mutators */
extern void _PyMethodCfg_SetSucc(MJMethod *m, JitBlockId bid, int idx,
                                 JitBlockId target);
extern void _PyMethodCfg_SetJump(MJMethod *m, JitBlockId bid,
                                 JitBlockId target);
extern void _PyMethodCfg_SetBranch(MJMethod *m, JitBlockId bid, _PyJitRef cond,
                                   JitBlockId t_bid, JitBlockId f_bid);
extern void _PyMethodCfg_SetBranchTarget(MJMethod *m, JitBlockId bid,
                                         _PyJitRef cond, MJTarget t_tgt,
                                         MJTarget f_tgt);
extern void _PyMethodCfg_SetJumpWarm(MJMethod *m, JitBlockId bid,
                                     JitBlockId target, uint32_t word,
                                     uint32_t target_w, uint32_t site_idx);
extern void _PyMethodCfg_SetCases(MJMethod *m, JitBlockId bid, uint16_t call_op,
                                  const _PyJitRef *call_args, uint8_t call_nargs,
                                  _PyJitRef call_out_slot, uint8_t ncases,
                                  uint8_t drain_after, const int32_t *succs,
                                  const int16_t *payload_slots,
                                  const int16_t *second_slots);
extern void _PyMethodCfg_SetCases2(MJMethod *m, JitBlockId bid,
                                   uint16_t call_op, _PyJitRef arg0,
                                   JitBlockId dst0, JitBlockId dst1);
extern void _PyMethodCfg_MarkCasesWritesSlotsDirect(MJMethod *m,
                                                    JitBlockId bid);
extern void _PyMethodCfg_SetTakeArgs(MJMethod *m, JitBlockId bid,
                                     JitBlockId target,
                                     const MJTermTakeArgs *spec);
extern void _PyMethodCfg_SetSpendArgs(MJMethod *m, JitBlockId bid,
                                      JitBlockId target, uint32_t word,
                                      int64_t kept_slot);
extern void _PyMethodCfg_SetAllocInit(MJMethod *m, JitBlockId bid,
                                      JitBlockId ok_bid, JitBlockId err_bid,
                                      const MJTermAllocInit *spec);
extern void _PyMethodCfg_SetMaterialize(MJMethod *m, JitBlockId bid,
                                        const MJMatDesc *desc,
                                        uint32_t borrowed_param_mask);
extern void _PyMethodCfg_SetGenSuspend(MJMethod *m, JitBlockId bid,
                                       const MJTermGenSuspend *spec);
extern void _PyMethodCfg_SetGenReturn(MJMethod *m, JitBlockId bid,
                                      const MJTermGenReturn *spec);
extern void _PyMethodCfg_SetExitInterpret(MJMethod *m, JitBlockId bid,
                                          uint32_t word);
extern void _PyMethodCfg_SetExitMiss(MJMethod *m, JitBlockId bid,
                                     uint32_t word);
extern void _PyMethodCfg_SetExitRaise(MJMethod *m, JitBlockId bid,
                                      uint32_t word, uint32_t entry,
                                      uint8_t use_frame_ip);
extern void _PyMethodCfg_SetExitRedirect(MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_SetExitDispatch(MJMethod *m, JitBlockId bid,
                                         _PyJitRef frame, _PyJitRef pc,
                                         uint8_t entry_zero);
extern void _PyMethodCfg_UpdateDispatch(MJMethod *m, JitBlockId bid,
                                        const MJTermDispatch *spec);
extern void _PyMethodCfg_SetDispatchRet1(MJMethod *m, JitBlockId bid,
                                         JitBlockId target);
extern void _PyMethodCfg_ClearTerm(MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_CopyTerm(MJMethod *m, JitBlockId dst_bid,
                                  JitBlockId src_bid);
extern int _PyMethodCfg_RedirectEdge(MJMethod *m, JitBlockId bid,
                                     JitBlockId old_t, JitBlockId new_t);
extern int _PyMethodCfg_RemapEdges(MJMethod *m, JitBlockId bid,
                                   int32_t (*map_fn)(int32_t target, void *ctx),
                                   void *ctx);
extern void _PyMethodCfg_SetEntry(MJMethod *m, uint32_t word, JitBlockId bid);
extern int _PyMethodCfg_RedirectEntries(MJMethod *m, JitBlockId old_bid,
                                        JitBlockId new_bid);

/* Backend emission view population (called once per block in codegen.c) */
extern void _PyMethodCfg_FillBlockEmit(const MJMethod *m, JitBlockId bid,
                                       int label, int loop_body_label,
                                       _PyJitMethodBlockEmit *out);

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
extern int32_t _PyMethodCfg_EntryWordOfBlock(const MJMethod *m, JitBlockId bid);
extern MJEntryKind _PyMethodCfg_EntryKind(const MJMethod *m, JitBlockId bid);
extern int _PyMethodCfg_BlockIsExtEntry(const MJMethod *m, JitBlockId bid);
extern void _PyMethodCfg_CollectExtEntries(const MJMethod *m, uint8_t *out_ext,
                                           uint32_t nb);
extern void _PyMethodCfg_ComputeReachable(const MJMethod *m, MJReachView view,
                                          uint8_t *out_reach, uint32_t *bfs_q);
extern int _PyMethodCfg_TransitionBegin(const MJMethod *m, JitBlockId from_bid,
                                        uint32_t origin_cw, uint32_t resume_cw,
                                        MJTransitionKind kind, MJTransition *out);
extern int _PyMethodCfg_TransitionFinish(MJBlockEmit *be, MJTransition *tr);
extern int _PyMethodCfg_EmitDrainGuardIR(_PyJitIR *ir, uint16_t snap,
                                         int check_switch);
extern int _PyMethodCfg_EmitCloseGroup(MJMethod *m, JitBlockId bid,
                                       JitRewriter *rw,
                                       const JitCloseGroup *g,
                                       uint16_t *guard_idx);
extern int _PyMethodCfg_EmitInlineDrainIR(MJMethod *m, _PyJitIR *ir,
                                          uint32_t origin_cw,
                                          uint32_t resume_cw);

static inline int
mj_word_is_ext_entry(const MJMethod *m, uint32_t w)
{
    return _PyMethodCfg_WordIsExtEntry(m, w);
}

static inline int
mj_transition_begin(const MJMethod *m, JitBlockId from_bid,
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
mj_block_is_ext_entry(const MJMethod *m, JitBlockId bid)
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
    if (view == MJ_REACH_ALL && _PyMethodAn_TryCopyReach(m, out_reach)) {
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
extern MJCompileProfile _PyMethodJit_CompileProfile(const MJMethod *m);
extern MJCompileProfile _PyMethodJit_CompileProfileFor(const MJMethod *m,
                                                       uint8_t tier,
                                                       MJCompileEffort effort);

/* Gate large multi-block cold fallback trees to hot active loops at OPT tier
 * (and FULL effort when effort is known) so cold-miss and straight-line paths
 * bail cleanly to existing C helpers / exit_miss. */
static inline int
mj_should_expand_rich_fallback(const MJMethod *m, uint32_t py_word,
                               int is_cold_block)
{
    if (m == NULL || m->tier == MJ_TIER_BASELINE || is_cold_block) {
        return 0;
    }
    if (m->unit != NULL && m->unit->effort != 0 &&
        (MJCompileEffort)m->unit->effort != MJ_EFFORT_FULL)
    {
        return 0;
    }
    return (py_word < m->nwords && m->winfo != NULL &&
            m->winfo[py_word].in_loop != 0);
}

/* Unit-scoped LIFO _PyJitFacts scratch lease helpers. */
static inline _PyJitFacts *
mj_facts_acquire(MJMethod *m, const _PyJitIR *ir)
{
    if (m == NULL) {
        return _PyJitFacts_BuildNew(ir);
    }
    if (m->facts_scratch == NULL) {
        m->facts_scratch = _PyJitFactsScratch_New(&m->zone);
    }
    return _PyJitFactsScratch_Build(m->facts_scratch, ir);
}

static inline void
mj_facts_release(MJMethod *m, _PyJitFacts *f)
{
    if (m != NULL && m->facts_scratch != NULL) {
        _PyJitFactsScratch_Release(m->facts_scratch, f);
    }
}

/* Epoch-stamped cached known-zero temp-slot analysis (passes/pass.c). */
struct MJPassCtx;
extern const uint64_t (*_PyMethodAn_KnownZero(
    struct MJPassCtx *ctx, const uint8_t *reachable, uint32_t nb,
    int32_t w0_entry_block, const MJDomTree *dt_opt,
    int nfixed, int nslots))[2];
extern const uint64_t (*_PyMethodAn_KnownZeroMethod(
    MJMethod *m, const uint8_t *reachable, uint32_t nb,
    int32_t w0_entry_block, int nfixed, int nslots))[2];
extern void _PyMethodAn_InvalidateKnownZero(MJMethod *m);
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

/* ---- Close-mode accessors and mutators for own.Close instructions ---- */

/* Single Method-JIT gateway for reading and updating own.Close immediate mode
 * flags (nodrain, safe_dealloc, and typed freelist hints), delegating directly
 * to shared JitCloseMode / _PyJitClose_Mode / _PyJitClose_EncodeImm. */
typedef JitCloseMode MJCloseMode;
#define MJ_CLOSE_DRAINING     JIT_CLOSE_DRAINING
#define MJ_CLOSE_NODRAIN      JIT_CLOSE_NODRAIN
#define MJ_CLOSE_SAFE_DEALLOC JIT_CLOSE_SAFE_DEALLOC

static inline JitCloseMode
mj_ins_close_mode(const _PyJitIns *ins)
{
    return _PyJitClose_Mode(ins);
}

static inline int
mj_ins_close_is_nodrain(const _PyJitIns *ins)
{
    return !_PyJitClose_ModeDrains(_PyJitClose_Mode(ins));
}

static inline int64_t
mj_close_imm_build(JitCloseMode mode, int safe_dealloc, uint8_t type_hint)
{
    JitCloseMode eff_mode = safe_dealloc ? JIT_CLOSE_SAFE_DEALLOC : mode;
    return _PyJitClose_EncodeImm(eff_mode, type_hint);
}

static inline void
mj_proto_set_close_nodrain(_PyJitIns *proto)
{
    JitCloseMode cur = _PyJitClose_Mode(proto);
    if (cur == JIT_CLOSE_DRAINING) {
        proto->imm = _PyJitClose_EncodeImm(JIT_CLOSE_NODRAIN,
                                           _PyJitClose_TypeHint(proto->imm));
    }
}

static inline int
mj_rw_set_close_nodrain(JitRewriter *rw, uint32_t k)
{
    JitInsSpan sp = _PyJitRw_Input(rw);
    const _PyJitIns *ins = &sp.ins[k];
    if (_PyJitClose_Mode(ins) == JIT_CLOSE_DRAINING) {
        _PyJitRw_SetCloseMode(rw, k, JIT_CLOSE_NODRAIN);
        return 1;
    }
    return 0;
}

static inline int
mj_rw_set_close_safe_dealloc(JitRewriter *rw, uint32_t k)
{
    JitInsSpan sp = _PyJitRw_Input(rw);
    const _PyJitIns *ins = &sp.ins[k];
    if (_PyJitClose_Mode(ins) == JIT_CLOSE_SAFE_DEALLOC) {
        return 0;
    }
    _PyJitRw_SetCloseMode(rw, k, JIT_CLOSE_SAFE_DEALLOC);
    return 1;
}

static inline int
mj_rw_set_close_type_hint(JitRewriter *rw, uint32_t k,
                          uint8_t type_hint, int safe_dealloc)
{
    JitInsSpan sp = _PyJitRw_Input(rw);
    const _PyJitIns *ins = &sp.ins[k];
    JitCloseMode cur = _PyJitClose_Mode(ins);
    JitCloseMode next = (safe_dealloc || cur == JIT_CLOSE_SAFE_DEALLOC)
        ? JIT_CLOSE_SAFE_DEALLOC : cur;
    int64_t want = _PyJitClose_EncodeImm(next, type_hint);
    if (ins->imm == want) {
        return 0;
    }
    if (next != cur) {
        _PyJitRw_SetCloseMode(rw, k, next);
    }
    if (_PyJitClose_TypeHint(ins->imm) != type_hint) {
        _PyJitRw_SetCloseTypeHint(rw, k, type_hint);
    }
    return 1;
}

/* Native code generation (method/codegen.c): allocate, lower, place, and seal
 * into unit. Returns 0 on success, -1 on failure. */
extern int _PyMethodJit_EmitMethod(MJMethod *m);

#include "jit_pass_poison.h"

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_INTERNAL_H */
