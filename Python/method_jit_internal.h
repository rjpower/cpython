/* Private internal definitions for the direct-lowering flat-CFG SSA
 * method JIT (Python/method_jit.c, Python/method_plan.c, Python/method_ebb.c,
 * Python/method_special.c, Python/method_tpl_analyze.c, Python/method_expand.c,
 * Python/method_inline_plan.c, Python/method_inline_vframe.c,
 * Python/method_inline_call.c, Python/jit/passes/method/{dom,licm,rc,opt,pea,verify}.c,
 * Python/method_codegen.c, Python/method_x64.c). */

#ifndef Py_METHOD_JIT_INTERNAL_H
#define Py_METHOD_JIT_INTERNAL_H

#include "pycore_fb_poly.h"
#include "pycore_ir.h"
#include "pycore_jit.h"
#include "pycore_jit_log.h"
#include "pycore_method_jit.h"
#include "pycore_trace.h"
#include "pycore_jit_ir.h"
#include "pycore_jit_target.h"
#include "pycore_jit_zone.h"

#ifdef _PY_JIT_SUPPORTED

/* Maximum guard/checked-op side exits inside one MJBlock */
#define MJ_MAX_BLOCK_GUARDS 128
/* Maximum cases on a multi-way CASES terminator (all .rop ops have <= 3) */
#define MJ_MAX_CASES 3
/* Maximum template blocks supported by the method-JIT template expander */
#define MJ_MAX_TPL_BLOCKS 128
/* Maximum native C-stack depth for fast_entry calls (64 * 512 = 32 KiB < 64 KiB headroom) */
#define MJ_FAST_CALL_MAX_DEPTH 64
/* Maximum C-stack frame bytes (above + frame_size) for a fast_entry callee */
#define MJ_FAST_ENTRY_MAX_FRAME 512
/* Maximum IR words for a fast_entry callee */
#define MJ_FAST_ENTRY_MAX_WORDS 1024
/* Speculative frameless register-arg leaf_entry limits */
#define MJ_LEAF_MAX_WORDS  96
#define MJ_LEAF_MAX_LOCALS 12
#define MJ_LEAF_MAX_SLOTS  20
#define MJ_LEAF_MAX_ARGS   4
#define MJ_LEAF_MAX_BLOCKS 32
#define MJ_LEAF_MAX_DEPTH  64
#define MJ_LEAF_MAX_FRAME  256

/* Cold bailout codes returned when a fast_entry callee exits abnormally */
typedef enum {
    MJ_BAIL_NONE      = 0,
    MJ_BAIL_INTERPRET = 1,
    MJ_BAIL_MISS      = 2,
    MJ_BAIL_DIVERTED  = 3,
    MJ_BAIL_RAISE     = 4,
    MJ_BAIL_DISPATCH  = 5,
    MJ_BAIL_REDIRECT  = 6,
    MJ_BAIL_OBSERVE   = 7,
    MJ_BAIL_FALLBACK  = 8,
    MJ_BAIL_TRY_FAST1 = 9,
} MJFastBailKind;

/* Kind of monomorphic direct call rel32 patch site */
typedef enum {
    MJ_CALL_PATCH_FAST1     = 0,
    MJ_CALL_PATCH_FAST2     = 1,
    MJ_CALL_PATCH_LEAF      = 2,
    MJ_CALL_PATCH_LEAF_PURE = 3,
} MJCallPatchKind;

typedef struct MJCallPatchSite {
    uint8_t *call_at;             /* 5-byte 0xE8 rel32 site in caller code */
    const void *fallback;         /* cold fallback stub in caller cold_code */
    _PyCodeExec *callee;          /* non-owning; NULL once detached/unlinked */
    struct MJCallPatchSite *prev;
    struct MJCallPatchSite *next;
    uint8_t kind;                 /* MJCallPatchKind */
    uint8_t linked;               /* 1 iff linked in callee->jit_call_sites */
} MJCallPatchSite;

typedef struct {
    uint32_t call_off;            /* stream offset of 0xE8 in caller */
    int fb_lbl;                   /* label of cold fallback stub */
    _PyCodeExec *callee;
    uint8_t kind;                 /* MJCallPatchKind */
} MJCallPatchEmit;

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

/* Special hand-lowered handlers (single table in Python/method_plan.c). */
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
    MJ_SPECIAL_GETATTR_POINTER_SLOT,
    MJ_SPECIAL_FOR_ITER_GEN,
    MJ_SPECIAL_SEND_GEN,
    MJ_SPECIAL_YIELD,
    MJ_SPECIAL_RETURN_GENERATOR,
} MJSpecialHandler;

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

#define MJ_DEAD_STORE_SLOTS 128

static inline int
mj_call_may_write_slots(uint16_t op)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->reentry >= _PyJIT_REENTRY_PYTHON ||
        info->binds_args || info->dead_frame ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame)) != 0) {
        return 1;
    }
    return (info->effects & _PyJIT_EFFECT_writes) != 0 &&
           _PyJitOp_WritesField(op, _PyJIT_FIELD_Frame_slots);
}

static inline int
mj_is_cur_frame_slot_store(const _PyJitIR *ir, const _PyJitIns *ins, int *out_slot)
{
    if (!_PyJitOp_IsFieldOp(ins->op) || !_PyJitOp_IsStore(ins->op) ||
        ins->rep != _PyJIT_REP_NONE ||
        ins->field != _PyJIT_FIELD_Frame_slots ||
        ins->nargs != 2 || ins->imm < 0 || ins->imm >= MJ_DEAD_STORE_SLOTS) {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    if (a[0] >= ir->nins || ir->ins[a[0]].op != _PyJIT_OP_trace_Frame) {
        return 0;
    }
    *out_slot = (int)ins->imm;
    return 1;
}

static inline int
mj_is_cur_frame_slot_load(const _PyJitIR *ir, const _PyJitIns *ins, int *out_slot)
{
    if (ins->op != _PyJIT_OP_obj_LoadField ||
        ins->field != _PyJIT_FIELD_Frame_slots ||
        ins->nargs != 1 || ins->imm < 0 || ins->imm >= MJ_DEAD_STORE_SLOTS) {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    if (a[0] >= ir->nins || ir->ins[a[0]].op != _PyJIT_OP_trace_Frame) {
        return 0;
    }
    *out_slot = (int)ins->imm;
    return 1;
}

typedef enum {
    MJ_TERM_NONE = 0,
    MJ_TERM_JUMP,            // unconditional jump to succ[0]
    MJ_TERM_BRANCH,          // conditional branch on cond: true->succ[0], false->succ[1]
    MJ_TERM_CASES,           // multi-way C call (1..3 cases), optional drain_after
    MJ_TERM_JUMP_WARM,       // Jump.Warm OSR backedge (poll + gate + counter + jump)
    MJ_TERM_TAKE_ARGS,       // _PyMethodJit_TakeCallArgs(...) -> succ[0]
    MJ_TERM_SPEND_ARGS,      // _PyMethodJit_SpendArgs(...) -> succ[0]
    MJ_TERM_ALLOC_INIT,      // _PyMethodJit_AllocInit(...) -> ok succ[0][payload_slot[0]] | err succ[1]
    MJ_TERM_MATERIALIZE,     // _PyMethodJit_MaterializeInlined(...) -> tail interpret/miss/raise
    MJ_TERM_GEN_SUSPEND,     // _PyMethodJit_SuspendGenerator(...) -> direct dispatch to consumer
    MJ_TERM_GEN_RETURN,      // _PyMethodJit_GenReturn(...) -> direct dispatch or process_error
    MJ_TERM_EXIT_INTERPRET,  // tail-call _PyEval_JitInterpret at word
    MJ_TERM_EXIT_MISS,       // tail-call _PyEval_JitMiss at word
    MJ_TERM_EXIT_RAISE,      // tail-call _PyEval_JitProcessError(origin, entry)
    MJ_TERM_EXIT_REDIRECT,   // tail-call _PyEval_JitInterpret at frame->return_pc
    MJ_TERM_EXIT_DISPATCH,   // tail-call _PyEval_JitDispatch(target_frame, target_pc)
} MJTermKind;

typedef struct {
    uint16_t ins_idx;
    uint32_t py_word;
} MJCloseIp;

enum {
    MJ_MAT_F_IS_INIT     = 1u << 0,
    MJ_MAT_F_FN_OWNED    = 1u << 1,
    MJ_MAT_F_BOUND_OWNED = 1u << 2,
    MJ_MAT_F_MISS        = 1u << 3,
    MJ_MAT_F_RAISE       = 1u << 4,
    MJ_MAT_F_DRAIN       = 1u << 5,
    MJ_MAT_F_CHAIN       = 1u << 6,
};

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
} MJMatChain;

typedef struct {
    const _PyCodeExec *callee_exec;
    uint32_t call_w;
    uint32_t ret_w;
    uint32_t resume_cw;
    uint32_t raise_entry;
    uint16_t return_slot;
    uint16_t nslots;
    uint16_t tpl_base;
    uint16_t tpl_count;
    uint8_t flags;
} MJMatDesc;

typedef struct {
    uint32_t id;
    /* >= 0 if this block is the entry of Python IR word py_word, else -1 */
    int32_t py_word;
    uint8_t is_cold;
    uint8_t has_body_gate;
    uint8_t no_ext_entry;
    uint8_t loop_depth;
    int16_t loop_id;
    uint8_t wb_mask;
    uint8_t wb_uncounted_mask;
    uint8_t has_fast_ret;        /* 0=none, 1=single value, 2=2-tuple */
    uint8_t fast_drain_after;    /* 1 => emit post-fast-call drain & check */
    int16_t fast_ret_slot0;      /* tpl_slot for fast return value 0, or -1 */
    int16_t fast_ret_slot1;      /* tpl_slot for fast return value 1, or -1 */
    int32_t fast_t2_bid;         /* >= 0 => branch here on fast_mode == 2 */
    uint32_t fast_drain_word;    /* resume word index after fast_drain_after */
    uint64_t always_uncounted_slots;

    /* Block-local linear SSA IR (allocated in MJMethod.zone) */
    _PyJitIR *ir;

    /* Side-exit targets for trace.Guard / checked MACHINE ops inside ir,
     * indexed by ins->snap (each entry is a block id in MJMethod.blocks) */
    int32_t *guard_targets;
    uint16_t nguards;
    uint16_t guards_cap;

    /* Lazy frame->instr_ptr word indices for own.Close ops emitted while
     * frame_phase == MJ_FRAME_LIVE (published only in the cold close stub). */
    MJCloseIp *close_ips;
    uint16_t nclose_ips;
    uint16_t close_ips_cap;

    /* Terminator */
    MJTermKind term;
    int32_t succ[MJ_MAX_CASES];

    union {
        /* MJ_TERM_BRANCH */
        struct {
            _PyJitRef cond;
        } branch;

        /* MJ_TERM_CASES */
        struct {
            uint16_t call_op;
            uint8_t call_nargs;
            uint8_t ncases;
            uint8_t drain_after;
            _PyJitRef call_args[_PyJIT_MAX_ARGS + 1];
            _PyJitRef call_out_slot;
            int16_t payload_slot[MJ_MAX_CASES];  // >= 0: tpl_slot index, -1: none
            int16_t second_slot[MJ_MAX_CASES];   // >= 0: tpl_slot for 2nd payload word, -1: none
        } cases;

        /* MJ_TERM_JUMP_WARM */
        struct {
            uint32_t word;
            uint32_t target;
            uint32_t site_idx;
        } jump_warm;

        /* MJ_TERM_TAKE_ARGS */
        struct {
            uint32_t word;
            _PyJitRef child;
            _PyJitRef dst_off;
            _PyJitRef first;
            _PyJitRef count;
        } take_args;

        /* MJ_TERM_SPEND_ARGS */
        struct {
            uint32_t word;
            int64_t kept_slot;
        } spend_args;

        /* MJ_TERM_ALLOC_INIT */
        struct {
            uint32_t word;
            _PyJitRef cls;
            int16_t result_slot;
        } alloc_init;

        /* MJ_TERM_MATERIALIZE */
        struct {
            const MJMatDesc *desc;
        } materialize;

        /* MJ_TERM_GEN_SUSPEND */
        struct {
            uint32_t word;
            _PyJitRef value;
            uint16_t resume_slot;
            uint16_t state;
        } gen_suspend;

        /* MJ_TERM_GEN_RETURN */
        struct {
            uint32_t word;
            _PyJitRef value;
            uint8_t is_empty;
        } gen_return;

        /* MJ_TERM_EXIT_INTERPRET / MJ_TERM_EXIT_MISS */
        struct {
            uint32_t word;
        } exit;

        /* MJ_TERM_EXIT_RAISE */
        struct {
            uint32_t word;
            uint32_t entry;
            uint8_t use_frame_ip;
        } exit_raise;

        /* MJ_TERM_EXIT_DISPATCH */
        struct {
            _PyJitRef frame;
            _PyJitRef pc;          // _PyJIT_NO_REF => load frame->instr_ptr
            uint8_t entry_zero;    // 1 => pc == frame->ir_words (word 0)
            uint8_t fast_call;     // 1 => native fast_entry call site
            uint8_t leaf_call;     // 1 => speculative frameless leaf_entry call site
            uint8_t leaf_argc;     // 0..MJ_LEAF_MAX_ARGS
            uint8_t leaf_is_bound; // 1 => arg0 in pc (receiver), rest from leaf_arg_slots
            uint8_t leaf_is_self;  // 1 => callee_exec == m->exec
            uint8_t leaf_direct_ret; // 1 => store RAX directly to temp dst_slot
            uint8_t has_unpack2;   // 1 => followed by 2-element Unpack of dst_slot
            uint8_t direct_ret1;   // 1 => store RAX directly to temp dst_slot
            uint8_t direct_ret2;   // 1 => store RAX/RDX directly to temp unpack slots
            uint8_t tail_tuple2;   // 1 => followed by Return.Empty of dst_slot (fast_mode==2 fwd)
            uint32_t call_w;
            uint32_t ret_w;
            uint32_t after_unpack_w;
            uint16_t dst_slot;
            uint16_t unpack_slot0;
            uint16_t unpack_slot1;
            uint16_t leaf_arg_slots[MJ_LEAF_MAX_ARGS];
            const _PyCodeExec *leaf_callee_exec;
            int32_t ret1_bid;
            int32_t ret2_bid;
            int32_t tail_t2_bid;
            int32_t leaf_fb_bid;
            int16_t ret_tpl0;
            int16_t ret_tpl1;
        } dispatch;
    } u;

    /* Codegen fields (populated by method_codegen.c) */
    int label;                  // _PyJitCodegen label for block start
} MJBlock;

#define MJ_MAX_TERM_REFS (_PyJIT_MAX_ARGS + 2)

/* Collect pointers to every live SSA _PyJitRef slot owned by b's terminator.
 * Single source of truth across method_opt.c and method_pea.c so no pass can
 * silently omit a terminator kind (such as MJ_TERM_ALLOC_INIT). */
static inline int
mj_block_term_refs(MJBlock *b, _PyJitRef **out)
{
    int n = 0;
    switch (b->term) {
        case MJ_TERM_BRANCH:
            out[n++] = &b->u.branch.cond;
            break;
        case MJ_TERM_CASES:
            for (int i = 0; i < b->u.cases.call_nargs; i++) {
                out[n++] = &b->u.cases.call_args[i];
            }
            if (b->u.cases.call_out_slot != _PyJIT_NO_REF) {
                out[n++] = &b->u.cases.call_out_slot;
            }
            break;
        case MJ_TERM_TAKE_ARGS:
            out[n++] = &b->u.take_args.child;
            out[n++] = &b->u.take_args.dst_off;
            out[n++] = &b->u.take_args.first;
            out[n++] = &b->u.take_args.count;
            break;
        case MJ_TERM_ALLOC_INIT:
            out[n++] = &b->u.alloc_init.cls;
            break;
        case MJ_TERM_GEN_SUSPEND:
            out[n++] = &b->u.gen_suspend.value;
            break;
        case MJ_TERM_GEN_RETURN:
            out[n++] = &b->u.gen_return.value;
            break;
        case MJ_TERM_EXIT_DISPATCH:
            out[n++] = &b->u.dispatch.frame;
            if (b->u.dispatch.pc != _PyJIT_NO_REF) {
                out[n++] = &b->u.dispatch.pc;
            }
            break;
        default:
            break;
    }
    return n;
}

static inline void
mj_erase_ins(_PyJitIR *ir, uint32_t k)
{
    ir->ins[k] = (_PyJitIns){
        .op = _PyJIT_OP_trace_Const,
        .rep = _PyJIT_REP_I64,
        .nargs = 0,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .imm = 0,
    };
}

static inline int
mj_ref_used_by_term(const MJBlock *b, _PyJitRef r)
{
    _PyJitRef *refs[MJ_MAX_TERM_REFS];
    int n = mj_block_term_refs((MJBlock *)b, refs);
    for (int i = 0; i < n; i++) {
        if (*refs[i] == r) {
            return 1;
        }
    }
    return 0;
}

static inline void
mj_replace_ref(MJBlock *b, _PyJitRef old_r, _PyJitRef new_r)
{
    _PyJitIR *ir = b->ir;
    for (uint32_t k = (uint32_t)old_r + 1; k < ir->nins; k++) {
        _PyJitIns *ins = &ir->ins[k];
        _PyJitRef *args = &ir->operands[ins->args];
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] == old_r) {
                args[i] = new_r;
            }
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
    uint32_t pea_tuples_sunk;   // non-escaping temp tuples sunk by PEA
} MJUnitMeta;

/* Per-word compilation plan (populated once by Python/method_plan.c) */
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
    uint8_t is_tuple2_const_ret;  // 1 if Return.Empty returns a constant exact 2-tuple
    uint8_t is_tuple2_unpack_ret; // 1 if Return.Empty needs dynamic 2-tuple unpack on fast_mode==2
} MJWordInfo;

/* Whole-method compilation state (allocated on stack/zone during compile) */
typedef struct {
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

    /* Max cross-block template value slots used by any word */
    uint32_t max_tpl_slots;
    /* Total Jump.Warm sites */
    uint32_t nsites;
    /* Inlined callee word budget spent in this caller */
    uint32_t inline_words_used;

    /* Populated by method_codegen.c for observability dumps */
    uint8_t *reachable;
    uint32_t frame_size;

    /* Set by method_plan.c when at least one feedback entry has executed. */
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
#define MJ_MAX_PINNED_LOCALS 3
    int npinned_locals;
    uint16_t pinned_slot[MJ_MAX_PINNED_LOCALS];
    uint8_t pinned_reg[MJ_MAX_PINNED_LOCALS];
    uint8_t pinned_is_mut[MJ_MAX_PINNED_LOCALS];

    uint32_t pea_tuples_sunk;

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

    int failed;
} MJMethod;

/* Intra-EBB value, fact, unbox, and object-field forwarding state
 * (shared between method_expand.c and method_inline.c). */

#define MJ_EBB_MAX_SLOTS  64
#define MJ_EBB_MAX_TPL    64
#define MJ_EBB_MAX_REFS   1024
#define MJ_EBB_MAX_FIELDS 128
#define MJ_EBB_MAX_EXPRS  128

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
} MJEbbState;

typedef struct {
    MJMethod *m;
    int32_t bid;
    _PyJitRef thread;
    _PyJitRef frame;
    MJFramePhase frame_phase;
    uint32_t py_word;
    MJEbbState *ebb;
} MJBlockEmit;

/* Shared helpers in method_jit.c */
extern PyValue _PyMethodJit_BoxTuple2(PyThreadState *tstate,
                                      PyValue v0, PyValue v1);
extern int _PyMethodJit_FastDrain(PyThreadState *tstate,
                                  _PyInterpreterFrame *frame,
                                  const _PyIRWord *resume_pc);
extern void _PyMethodJit_DemoteFastEntry(_PyCodeExec *exec, _PyJitUnit *unit);
extern void _PyMethodJit_AttachCallSites(_PyJitUnit *unit,
                                         const _PyCodeExec *self_exec);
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
        !wi->lowered ||
        ((_PyIR_FormatOf(h)->effects & _PyIR_PUSHES_FRAME) != 0) ||
        fam == IR_FAMILY_Yield || fam == IR_FAMILY_YieldFrom ||
        fam == IR_FAMILY_Send;
    return needs;
}
#if !defined(NDEBUG) || defined(Py_DEBUG)
extern void _PyMethodJit_VerifyIR(const MJMethod *m, const char *stage);
static inline void
_PyMethodJit_Verify(const MJMethod *m)
{
    _PyMethodJit_VerifyIR(m, "verify");
}
#else
static inline void
_PyMethodJit_VerifyIR(const MJMethod *Py_UNUSED(m),
                      const char *Py_UNUSED(stage))
{
}
static inline void
_PyMethodJit_Verify(const MJMethod *Py_UNUSED(m))
{
}
#endif

/* Stage 0 (method_plan.c): single-owner method compilation planner */
extern MJSpecialHandler _PyMethodPlan_SpecialHandler(uint16_t handler);
extern int _PyMethodPlan_NeedsDrainAfter(int op);
extern int _PyMethodPlan_CanLowerTemplate(const MJMethod *m, uint32_t w, int handler);
extern int _PyMethodPlan_CanLowerWord(const MJMethod *m, uint32_t w);
extern int _PyMethodPlan_Build(MJMethod *m);
extern int _PyMethodPlan_EnsureLocalMayWrite(MJMethod *m);
extern const _PyCodeExec *_PyMethodPlan_ResolveCallExec(const _PyIRWord *words,
                                                        uint32_t call_w);
extern int _PyMethodPlan_CodeCanFastEntry(const _PyCodeExec *exec);
extern int _PyMethodPlan_CodeMayFastTuple2(const _PyCodeExec *exec);

/* Stage 1 (method_expand.c): expand CFG & EBBs */
extern int _PyMethodJit_ExpandMethod(MJMethod *m);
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

/* Shared block-emission & EBB helpers (defined in method_ebb.c, used by
 * method_expand.c, method_special.c, and method_inline.c) */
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
extern int _PyMethodJit_BeEmitGuard(MJBlockEmit *be, _PyJitRef cond, int32_t target_bid);
extern _PyJitRef _PyMethodJit_BeLoadFieldCached(MJBlockEmit *be, _PyJitRef obj,
                                                  uint16_t field, uint8_t rep, int64_t imm);
extern void _PyMethodJit_BeInitField(MJBlockEmit *be, _PyJitRef obj, uint16_t field,
                                     int64_t imm, _PyJitRef val);
extern _PyJitRef _PyMethodJit_BeLoadAtOff(MJBlockEmit *be, _PyJitRef base_ptr,
                                            int64_t byte_off, uint8_t rep);
extern void _PyMethodJit_BeStoreAtOff(MJBlockEmit *be, _PyJitRef base_ptr,
                                      int64_t byte_off, _PyJitRef val);
extern int32_t _PyMethodJit_TargetWordBlock(MJMethod *m, uint32_t target_w);
#ifdef Py_TRACE_TEMPLATE_H
extern void _PyMethodJit_ComputePureMiss(const _PyTraceTpl *t,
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

/* Small-callee inliner (method_inline_{plan,vframe,call}.c) */
extern int _PyMethodInline_IsCandidateHandler(uint16_t handler);
extern int _PyMethodJit_TryInlineCall(MJMethod *m, uint32_t w, int handler,
                                      MJBlockEmit *ebb_be);
extern int _PyMethodJit_TryInlineCallPoly(MJMethod *m, uint32_t w);

/* Stage 1.5 (Python/jit/passes/method/): CFG/IR optimization & PEA passes */
#define MJ_MAX_GUARD_FIXUPS 64
#define MJ_DOM_MAX_SLOTS    64
#define MJ_DOM_MAX_LOOPS    64

typedef struct {
    uint32_t nb;
    uint32_t root;
    uint8_t *reach;
    uint8_t *is_must_ext;
    uint8_t *is_cold_rejoin;
    uint8_t *cold_rejoin_safe;
    uint8_t *cold_rejoin_from_out;
    uint64_t *cold_kill_slots;
    uint8_t *cold_kill_heap;
    uint8_t *is_jw_hdr;
    uint32_t *pred_off;
    uint32_t *pred_edges;
    int32_t *rpo_idx;
    uint32_t *rpo_order;
    uint32_t nrpo;
    int32_t *idom;
    int32_t *loop_hdr;
    int16_t *loop_id_of_hdr;
    uint64_t *blk_writes_slot;
    uint8_t *blk_may_mutate_heap;
    uint64_t loop_writes_slot[MJ_DOM_MAX_LOOPS];
    uint8_t loop_may_mutate_heap[MJ_DOM_MAX_LOOPS];
    uint32_t nloops;
} MJDomTree;

static inline int
mj_dom_dominates(const MJDomTree *dt, uint32_t a, uint32_t b)
{
    int32_t cur = (int32_t)b;
    while (cur >= 0 && cur != (int32_t)a && cur != (int32_t)dt->root) {
        int32_t next = dt->idom[cur];
        if (next == cur) {
            return 0;
        }
        cur = next;
    }
    return cur == (int32_t)a;
}

extern int _PyMethodJit_DomBuild(MJMethod *m, MJDomTree *dt, int need_idom);
extern int _PyMethodJit_OpCanWriteFrameSlots(const _PyJitIns *ins);
extern int _PyMethodJit_InsCanObserveFrameSlots(const _PyJitIR *ir,
                                                const _PyJitIns *ins);
extern int _PyMethodJit_RefOnlyUsedBy(const MJBlock *b, _PyJitRef r,
                                      uint32_t only_k);
extern int _PyMethodJit_SinkNonEscapingTuples(MJMethod *m,
                                              const MJDomTree *in_dt);
extern void _PyMethodJit_BlockSuccs(const MJBlock *b,
                                    int32_t out[MJ_MAX_CASES], int *nout);
extern void _PyMethodJit_ComputeReachability(const MJMethod *m,
                                             uint8_t *reachable,
                                             uint32_t *bfs_q);
extern void _PyMethodJit_ThreadAndDedupCFG(MJMethod *m);
extern int _PyMethodJit_OptimizeCFG(MJMethod *m);
extern int _PyMethodJit_LowerInlineTupleOps(MJMethod *m);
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

/* Stage 2 (method_codegen.c): allocate, lower, place, and seal into unit.
 * Returns 0 on success, -1 on failure. */
extern int _PyMethodJit_EmitMethod(MJMethod *m);

/* Target-specific method-JIT codegen hooks (Python/method_x64.c) */
enum {
    MJ_TRAMP_INTERPRET      = 1u << 0,
    MJ_TRAMP_DIVERTED       = 1u << 1,
    MJ_TRAMP_MISS           = 1u << 2,
    MJ_TRAMP_DISPATCH       = 1u << 3,
    MJ_TRAMP_TRACE_HOT      = 1u << 4,
    MJ_TRAMP_REDIRECT       = 1u << 5,
    MJ_TRAMP_RAISE          = 1u << 6,
    MJ_TRAMP_RAISE_WORD     = 1u << 7,
    MJ_TRAMP_DRAIN          = 1u << 8,
    MJ_TRAMP_DRAIN_PRESERVE = 1u << 9,
    MJ_TRAMP_FAST_BAIL      = 1u << 10,
    MJ_TRAMP_FAST_DRAIN     = 1u << 11,
    MJ_TRAMP_FAST_RET_BAIL  = 1u << 12,
};

typedef struct {
    int fallback_lbl;
    int bail_lbl;
    int try_fast1_lbl;
    int reload_lbl;
    int reload_back_lbl;
    int box_t2_lbl;
    _PyCodeExec *direct_callee;
    uint32_t ret_w;
    uint16_t dst_slot;
    uint8_t direct_ret1;
    int32_t ret1_bid;
    int16_t ret_tpl0;
} MJFastCallStub;

typedef struct {
    int stub_lbl;
    int back_lbl;
    uint32_t resume_w;
} MJFastDrainStub;

typedef struct {
    int shared_prologue;
    int tramp_interpret;
    int tramp_diverted;
    int tramp_miss;
    int tramp_dispatch;
    int tramp_trace_hot;
    int tramp_redirect;
    int tramp_raise;
    int tramp_raise_word;
    int tramp_drain;
    int tramp_drain_preserve;
    int tramp_fast_bail;
    int tramp_fast_drain;
    int tramp_fast_ret_bail;
    int fast1_fb_ret0_lbl;
    int fast2_fb_ret0_lbl;
    int leaf_fb_ret0_lbl;
    int fast_entry_lbl;
    int fast_entry_body_lbl;
    int fast_entry_t2_lbl;
    int fast_entry_t2_body_lbl;
    int leaf_entry_lbl;
    int leaf_entry_body_lbl;
    uint32_t used;
    uint8_t hot_dispatch_used;
    MJFastCallStub *fast_stubs;
    uint32_t nfast_stubs;
    uint32_t fast_stubs_cap;
    MJFastDrainStub *drain_stubs;
    uint32_t ndrain_stubs;
    uint32_t drain_stubs_cap;
    MJCallPatchEmit *call_patches;
    uint32_t ncall_patches;
    uint32_t call_patches_cap;
} MJTrampolines;

typedef struct {
    int poll_lbl;
    int hot_lbl;
    uint32_t gate_off;
    uint32_t tramp_off;
    uint32_t jump_off;
    uint32_t word;
    uint32_t target;
    int32_t target_bid;
    uint8_t wb_flush;
} MJSiteEmit;

extern uint32_t _PyMethodTarget_MinHelperOutBytes(void);
extern int _PyMethodTarget_PinLocalReg(int pin_idx);
extern void _PyMethodTarget_ReloadPinnedLocals(_PyJitCodegen *c,
                                               const MJMethod *m);
extern void _PyMethodTarget_FlushPinnedLocals(_PyJitCodegen *c,
                                              const MJMethod *m,
                                              uint8_t mask);
extern void _PyMethodTarget_LoadPinnedToLoc(_PyJitCodegen *c,
                                            const MJMethod *m,
                                            int pin_idx, _PyJitLoc dst_loc);
extern void _PyMethodTarget_SyncPinnedStore(_PyJitCodegen *c,
                                            const MJMethod *m,
                                            int pin_idx, _PyJitLoc val_loc);
extern int _PyMethodTarget_NeedsSharedPrologue(const _PyJitCodegen *c,
                                               const MJMethod *m);
extern int _PyMethodTarget_CanInlineHotDispatch(const _PyJitCodegen *c,
                                                uint32_t hot_dispatch_count);
extern int _PyMethodTarget_CanInlineRestPrologues(const _PyJitCodegen *c,
                                                  uint32_t above);
typedef enum {
    MJ_ENTRY_BARE = 0,
    MJ_ENTRY_PROLOGUE = 1,
    MJ_ENTRY_MID_PROLOGUE = 2,
} MJInlineEntryMode;

extern uint32_t _PyMethodTarget_ComputeFastSavedMask(const MJMethod *m,
                                                     uint32_t used_gpr_mask);
extern uint32_t _PyMethodTarget_EmitW0InlineEntry(_PyJitCodegen *c,
                                                  const MJMethod *m,
                                                  MJInlineEntryMode mode);
extern void _PyMethodTarget_EmitW0FastEntries(_PyJitCodegen *c,
                                              const MJMethod *m,
                                              int b0_label,
                                              MJTrampolines *tramps,
                                              uint32_t *entry0_off,
                                              uint32_t *fast_off,
                                              uint32_t *fast_t2_off);
extern void _PyMethodTarget_EmitLeafOuterPrologue(_PyJitCodegen *c,
                                                  const MJMethod *m,
                                                  MJTrampolines *tramps,
                                                  int restore_cie,
                                                  uint32_t saved_mask,
                                                  int npushes,
                                                  uint32_t frame_size,
                                                  int32_t r13_disp,
                                                  uint32_t read_slots,
                                                  int leaf_rec_lbl,
                                                  int leaf_bail_early_lbl,
                                                  uint32_t *leaf_entry_off);
extern void _PyMethodTarget_EmitLeafReturnBlock(_PyJitCodegen *c,
                                                uint16_t ret_slot,
                                                int leaf_ret_lbl,
                                                int is_last);
extern void _PyMethodTarget_EmitLeafPollJump(_PyJitCodegen *c,
                                             int leaf_bail_lbl,
                                             int tgt_lbl,
                                             int next_lbl);
extern void _PyMethodTarget_EmitLeafSelfCall(_PyJitCodegen *c,
                                             const MJMethod *m,
                                             const MJBlock *b,
                                             int leaf_rec_lbl,
                                             int leaf_bail_lbl,
                                             int tgt_lbl,
                                             int next_lbl);
extern void _PyMethodTarget_EmitLeafOtherCall(_PyJitCodegen *c,
                                              const MJMethod *m,
                                              const MJBlock *b,
                                              MJTrampolines *tramps,
                                              int leaf_bail_lbl,
                                              int tgt_lbl,
                                              int next_lbl);
extern void _PyMethodTarget_EmitLeafEpilogues(_PyJitCodegen *c,
                                              const MJMethod *m,
                                              uint32_t saved_mask,
                                              int npushes,
                                              uint32_t frame_size,
                                              int leaf_ret_lbl,
                                              int leaf_bail_lbl,
                                              int leaf_bail_early_lbl);
extern void _PyMethodTarget_EmitSharedPrologue(_PyJitCodegen *c,
                                               const MJMethod *m, int label);
extern void _PyMethodTarget_BeginCold(_PyJitCodegen *c, const MJMethod *m,
                                      int needs_prologue);
extern void _PyMethodTarget_EmitFastReturn(_PyJitCodegen *c,
                                           const MJMethod *m,
                                           const MJBlock *b,
                                           MJTrampolines *tramps);
extern const void *_PyMethodTarget_DirectCallTarget(const void *entry);
extern int _PyMethodTarget_PatchCall5(uint8_t *call_at, const void *dest);
extern int _PyMethodTarget_PatchCall5Unsealed(uint8_t *call_at,
                                              const void *dest);
extern void _PyMethodTarget_EmitFastTuple2Branch(_PyJitCodegen *c,
                                                 const MJMethod *m,
                                                 const MJBlock *b);
extern void _PyMethodTarget_EmitFastDrainAndCheck(_PyJitCodegen *c,
                                                  const MJMethod *m,
                                                  uint32_t resume_w,
                                                  MJTrampolines *tramps);
extern void _PyMethodTarget_EmitBodyGate(_PyJitCodegen *c);
extern void _PyMethodTarget_StoreTplSlot(_PyJitCodegen *c, int16_t slot,
                                         _PyJitLoc src, int cls, int width,
                                         int is_signed, int deref);
extern int _PyMethodTarget_LowerOp(_PyJitCodegen *c, const MJMethod *m,
                                   const MJBlock *b, _PyJitRef k,
                                   MJTrampolines *tramps,
                                   int32_t close_ip_word,
                                   uint8_t *cur_dirty);
extern void _PyMethodTarget_EmitDrainCheck(_PyJitCodegen *c,
                                           MJTrampolines *tramps,
                                           int preserve_ret);
extern void _PyMethodTarget_EmitTerminator(_PyJitCodegen *c, const MJMethod *m,
                                           const MJBlock *b, MJTrampolines *tramps,
                                           int32_t next_bid, int inline_hot_dispatch,
                                           MJSiteEmit *site_emits,
                                           uint8_t cur_dirty);
extern void _PyMethodTarget_FiniSharedDealloc(void);
extern void _PyMethodTarget_EmitColdCloses(_PyJitCodegen *c, const MJMethod *m,
                                           const uint8_t *cold_wb_flush);
extern void _PyMethodTarget_EmitDispatchTrampoline(_PyJitCodegen *c,
                                                   const MJMethod *m,
                                                   MJTrampolines *tramps);
extern uint32_t _PyMethodTarget_EmitDivertStub(_PyJitCodegen *c, const MJMethod *m,
                                               uint32_t word, MJTrampolines *tramps,
                                               uint8_t wb_flush);
extern void _PyMethodTarget_EmitOsrSiteStubs(_PyJitCodegen *c, const MJMethod *m,
                                             uint32_t site_idx, MJSiteEmit *se,
                                             MJTrampolines *tramps);
extern void _PyMethodTarget_EmitTrampolines(_PyJitCodegen *c,
                                            const MJMethod *m,
                                            MJTrampolines *tramps,
                                            uint32_t above, int emit_dispatch);
extern void _PyMethodTarget_EmitExternalEntries(_PyJitCodegen *c,
                                                const MJMethod *m,
                                                const MJTrampolines *tramps,
                                                int needs_prologue, int w0_inline,
                                                int inline_rest_prologues,
                                                uint32_t above,
                                                const uint8_t *hot_entry,
                                                int hot_pass,
                                                int *shared_prologue_emitted,
                                                uint32_t *entry_off);

#endif  /* _PY_JIT_SUPPORTED */
#endif  /* !Py_METHOD_JIT_INTERNAL_H */
