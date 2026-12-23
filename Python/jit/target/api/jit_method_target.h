/*
 * Architecture-neutral Method-JIT backend emission contract between
 * method/codegen.c and backends/<arch>/method.c, covering word entries,
 * fast/leaf entries, body gates, OSR stubs, terminators, call-patch planning,
 * and shared exit trampolines.
 *
 * Keeps backend method emitters decoupled from Python/jit/method/internal.h:
 * backends depend only on core/api, ir/api, and target/api headers. CFG
 * construction, optimization passes, and generic block lowering live in
 * Python/jit/method/.
 */

#ifndef Py_JIT_TARGET_API_METHOD_TARGET_H
#define Py_JIT_TARGET_API_METHOD_TARGET_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_ceval_jit.h"            // Py_IR_TAIL_CC, Py_IR_TAIL_PARAMS
#include "pycore_interpframe_structs.h"  // _PyInterpreterFrame
#include "pycore_ir.h"                   // _PyCodeExec, _PyIRWord
#include "pycore_jit.h"                  // _PyJitUnit
#include "pycore_jit_config.h"           // _PY_JIT_SUPPORTED
#include "pycore_jit_method.h"           // _PyMethodJit_SuspendGenerator, _PyMethodJit_GenReturn
#include "jit_zone.h"                    // _PyJitZone_Reserve
#include "jit_ir.h"                      // _PyJitIR, _PyJitRef, _PyJIT_MAX_ARGS
#include "jit_osr.h"                     // _PyTraceSlot, _PyTraceSite
#include "jit_target.h"                  // _PyJitCodegen, _PyJitLoc

#include <stdint.h>

#ifdef _PY_JIT_SUPPORTED

/* Maximum cases on a multi-way CASES terminator (all .rop ops have <= 3) */
#define MJ_MAX_CASES 3
/* Maximum native C-stack depth for fast_entry calls (64 * 512 = 32 KiB < 64 KiB headroom) */
#define MJ_FAST_CALL_MAX_DEPTH 64
/* Speculative frameless register-arg leaf_entry limits used by backend lowering */
#define MJ_LEAF_MAX_ARGS   4
#define MJ_LEAF_MAX_DEPTH  64
/* Hot read-only and mutable locals pinned in callee-saved registers */
#define MJ_MAX_PINNED_LOCALS 3
/* Frame-slot range tracked for pinned-local / dead-store queries */
#define MJ_DEAD_STORE_SLOTS 128
/* Maximum local slots scored by the unified callee-saved register budget */
#define MJ_REG_BUDGET_MAX_LOCALS 64

typedef struct {
    uint32_t hot_loads;
    uint32_t hot_stores;
    uint32_t raw_loads;
    uint32_t hot_blocks;
    uint32_t loop_loads;
    uint32_t loop_stores;
    uint8_t eligible;
    uint8_t is_ro;
} MJRegBudgetLocal;

typedef struct {
    int nlocals;
    int capacity;
    int target_wants_owned_mask;
    uint32_t hot_clobbers;
    uint32_t raw_clobbers;
    uint32_t loop_clobbers;
    uint32_t hot_mask_rc_ops;
    uint32_t raw_mask_rc_ops;
    uint32_t hot_mask_dup_ops;
    MJRegBudgetLocal locals[MJ_REG_BUDGET_MAX_LOCALS];
} MJRegBudgetInput;

typedef struct {
    int npinned_locals;
    uint16_t pinned_slot[MJ_MAX_PINNED_LOCALS];
    uint8_t pinned_is_mut[MJ_MAX_PINNED_LOCALS];
    uint8_t pin_owned_mask;
} MJRegBudgetPlan;

/* Cold bailout codes returned when a fast_entry callee exits abnormally */
typedef enum {
    MJ_BAIL_NONE         = 0,
    MJ_BAIL_INTERPRET    = 1,
    MJ_BAIL_MISS         = 2,
    MJ_BAIL_DIVERTED     = 3,
    MJ_BAIL_RAISE        = 4,
    MJ_BAIL_DISPATCH     = 5,
    MJ_BAIL_REDIRECT     = 6,
    MJ_BAIL_OBSERVE      = 7,
    MJ_BAIL_FALLBACK     = 8,
    MJ_BAIL_TRY_FAST1    = 9,
    MJ_BAIL_FAST_DRAIN_1 = 10,
    MJ_BAIL_FAST_DRAIN_2 = 11,
    MJ_BAIL_TRACE        = 12,
} MJFastBailKind;

/* Kind of monomorphic direct-call patch site */
typedef enum {
    MJ_CALL_PATCH_FAST1     = 0,
    MJ_CALL_PATCH_FAST2     = 1,
    MJ_CALL_PATCH_LEAF      = 2,
    MJ_CALL_PATCH_LEAF_PURE = 3,
} MJCallPatchKind;

typedef struct {
    uint32_t call_off;            /* stream offset of direct-call instruction in caller */
    int fb_lbl;                   /* label of cold fallback stub */
    _PyCodeExec *callee;
    uint8_t kind;                 /* MJCallPatchKind */
} MJCallPatchEmit;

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
    uint8_t has_resume;
    uint32_t py_word;
    uint32_t resume_word;
} MJCloseIp;

enum {
    MJ_MAT_F_IS_INIT     = 1u << 0,
    MJ_MAT_F_FN_OWNED    = 1u << 1,
    MJ_MAT_F_BOUND_OWNED = 1u << 2,
    MJ_MAT_F_MISS        = 1u << 3,
    MJ_MAT_F_RAISE       = 1u << 4,
    MJ_MAT_F_DRAIN       = 1u << 5,
    MJ_MAT_F_CHAIN       = 1u << 6,
    MJ_MAT_F_SYNC_CORO   = 1u << 7,
};

typedef struct {
    const _PyCodeExec *callee_exec;
    uint32_t call_w;
    uint32_t ret_w;
    uint32_t origin_cw;
    uint32_t resume_cw;
    uint32_t raise_entry;
    uint16_t return_slot;
    uint16_t nslots;
    uint16_t tpl_base;
    uint16_t tpl_count;
    uint8_t flags;
} MJMatDesc;

/* Maximum uncounted temp-copy stores sunk from a predecessor block into
 * cold guard/divert stubs of a single consumer block. */
#define MJ_MAX_SUNK_COPIES 4

/* Per-block semantic compiler annotation flags (recorded unconditionally at
 * zero cost; serialized only when PYTHON_JIT_ANNOTATE=1). */
enum {
    MJ_ANNOT_F_MV2D_HOISTED     = 1u << 0,
    MJ_ANNOT_F_FIXED_KEY_DICT   = 1u << 1,
    MJ_ANNOT_F_INT_DICT_PROBE   = 1u << 2,
    MJ_ANNOT_F_EDGE_CARRY       = 1u << 3,
    MJ_ANNOT_F_FRAME_WB         = 1u << 4,
    MJ_ANNOT_F_UNBOXED_F64      = 1u << 5,
    MJ_ANNOT_F_BOUNDS_GUARD     = 1u << 6,
    MJ_ANNOT_F_PEA_SUNK         = 1u << 7,
    MJ_ANNOT_F_DEAD_STORE_ELIDED= 1u << 8,
    MJ_ANNOT_F_SUNK_TEMP_COPY   = 1u << 9,
    MJ_ANNOT_F_CONST_SHIFT_DIV  = 1u << 10,
    MJ_ANNOT_F_RC_ELIDED        = 1u << 11,
    MJ_ANNOT_F_CONST_GUARD_FOLD = 1u << 12,
};

typedef struct {
    uint32_t id;
    /* >= 0 if this block is the entry of Python IR word py_word, else -1 */
    int32_t py_word;
    uint8_t is_cold;
    uint8_t has_body_gate;
    uint8_t has_viter_divert;    /* 1 => body-gate diversion routes through viter_divert_bid */
    uint8_t no_ext_entry;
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
    uint32_t fast_drain_word;    /* resume word index after fast_drain_after */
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
            uint32_t slots_tv;       /* > 0 => __slots__ type_version for inline mimalloc lowering */
            _PyJitRef cls;
            int16_t result_slot;
            uint8_t publish_ip;      /* 1 => publish frame->instr_ptr on slow path */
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
            uint8_t discard_ret1;  // 1 => ret1_bid discards RAX; drain1_lbl resumes at ret_w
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
            _PyCodeExec *direct_callee;  // precomputed fast_entry direct-patch callee, or NULL
            int32_t ret1_bid;
            int32_t ret2_bid;
            int32_t tail_t2_bid;
            int32_t leaf_fb_bid;
            int16_t ret_tpl0;
            int16_t ret_tpl1;
        } dispatch;
    } u;

    /* Codegen fields (populated by method/codegen.c) */
    int label;                  // _PyJitCodegen label for block start (preheader entry)
    int loop_body_label;        // >= 0: label after loop-entry counter bump (backedge target)
    _PyTraceSlot *loop_entry_slot; // non-NULL: slot whose entries counter is bumped at label
} MJBlock;

/* Per-word entry descriptor passed to _PyMethodTarget_EmitExternalEntries */
typedef struct {
    uint8_t is_head;
    uint8_t lowered;
    int32_t entry_block;
} _PyJitMethodWordEntry;

/* Narrow arch-neutral Method-JIT emission descriptor passed by method/codegen.c
 * to backends/<arch>/method.c (hides MJMethod, MJWordInfo, MJUnitMeta, zone). */
typedef struct _PyJitMethodEmit {
    _PyCodeExec *exec;
    _PyJitUnit *unit;
    const _PyIRWord *words;
    uint32_t nwords;

    const MJBlock *blocks;
    uint32_t nblocks;
    const _PyJitMethodWordEntry *word_entries;

    int npinned_locals;
    uint16_t pinned_slot[MJ_MAX_PINNED_LOCALS];
    uint8_t pinned_reg[MJ_MAX_PINNED_LOCALS];
    uint8_t pinned_owned_mask_reg; /* 0 = none, else (gpr + 1) holding Py_OWNED_MASK */
    uint16_t epoch_tpl_slot_plus1;

    uint8_t has_fast_entry;
    uint8_t has_fast_tuple2;
    uint32_t fast_saved_mask;
    uint32_t fast_mode_off;

    uint8_t has_leaf_entry;
    uint8_t leaf_is_recursive;
    uint8_t leaf_calls_other;
    uint8_t leaf_uses_funcobj;
    uint8_t leaf_argc;
    uint8_t leaf_nslots;

    uint8_t has_viters;
    const uint32_t *block_viter_mask;
    uint32_t block_viter_cap;
} _PyJitMethodEmit;

/* Pure _PyJitIR frame-slot load/store queries shared by method/ and backend. */
static inline int
mj_is_cur_frame_slot_store(const _PyJitIR *ir, const _PyJitIns *ins, int *out_slot)
{
    if (ins->op != _PyJIT_OP_frame_WriteSlot ||
        ins->rep != _PyJIT_REP_NONE ||
        ins->nargs != 2 || ins->imm < 0 || ins->imm >= MJ_DEAD_STORE_SLOTS) {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    if (a[0] >= ir->nins || ir->ins[a[0]].op != _PyJIT_OP_core_Frame) {
        return 0;
    }
    *out_slot = (int)ins->imm;
    return 1;
}

static inline int
mj_is_cur_frame_slot_load(const _PyJitIR *ir, const _PyJitIns *ins, int *out_slot)
{
    if (ins->op != _PyJIT_OP_frame_LoadSlot ||
        ins->nargs != 1 || ins->imm < 0 || ins->imm >= MJ_DEAD_STORE_SLOTS) {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    if (a[0] >= ir->nins || ir->ins[a[0]].op != _PyJIT_OP_core_Frame) {
        return 0;
    }
    *out_slot = (int)ins->imm;
    return 1;
}

/* Runtime helpers emitted as call targets by method backend
 * (defined in Python/jit/method/jit.c). */
extern void _PyMethodJit_TakeCallArgs(struct _PyInterpreterFrame *caller,
                                      struct _PyInterpreterFrame *child,
                                      const _PyIRWord *head,
                                      int64_t dst_off, int64_t first,
                                      int64_t count);
extern void _PyMethodJit_SpendArgs(struct _PyInterpreterFrame *frame,
                                   const _PyIRWord *head,
                                   int64_t kept_slot);
extern struct _PyInterpreterFrame *_PyMethodJit_MaterializeInlined(
    PyThreadState *tstate, struct _PyInterpreterFrame *caller,
    const _PyCodeExec *callee_exec, uint64_t packed_meta,
    uint64_t packed_resume, uint64_t *vframe);
extern PyObject *_PyMethodJit_AllocInit(PyThreadState *tstate,
                                        struct _PyInterpreterFrame *frame,
                                        PyTypeObject *tp,
                                        const _PyIRWord *head);
extern PyValue _PyMethodJit_BoxTuple2(PyThreadState *tstate,
                                      PyValue v0, PyValue v1);
extern int _PyMethodJit_FastDrain(PyThreadState *tstate,
                                  _PyInterpreterFrame *frame,
                                  const _PyIRWord *resume_pc,
                                  const _PyJitUnit *unit,
                                  uint32_t viter_mask);

/* Proven-null jit_entries handoff into the normal interpreter
 * (defined in Python/ceval_evaluator.h). */
extern Py_IR_TAIL_CC PyValue _PyEval_JitDispatchInterp(Py_IR_TAIL_PARAMS);

/* Target-specific method-JIT codegen hooks (Python/jit/backends/<arch>/method.c) */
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
    uint8_t discard_ret1;
    uint8_t viter_mask;
    int32_t ret1_bid;
    int16_t ret_tpl0;
} MJFastCallStub;

typedef struct {
    int stub_lbl;
    int back_lbl;
    uint32_t resume_w;
    uint8_t viter_mask;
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
    int double_offset_lbl;
    int int_base_lbl;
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

/* Reserve room for one more entry in tramps->drain_stubs using checked
 * capacity arithmetic; latches an assembler OOM error and returns -1 on
 * failure. */
static inline int
mj_reserve_drain_stub(_PyJitCodegen *c, MJTrampolines *tramps)
{
    void *items = tramps->drain_stubs;
    if (_PyJitZone_Reserve(c->a.zone, &items, &tramps->drain_stubs_cap,
                           tramps->ndrain_stubs, 1u,
                           sizeof(MJFastDrainStub)) < 0)
    {
        _PyJitAsm_Error(&c->a, "out of memory");
        return -1;
    }
    tramps->drain_stubs = (MJFastDrainStub *)items;
    return 0;
}

/* Append a direct-call patch site record to tramps->call_patches; the backend
 * owns the architecture-specific branch/call instruction encoding and offset. */
static inline void
mj_record_call_patch(_PyJitCodegen *c, MJTrampolines *tramps,
                     uint32_t call_off, int fb_lbl,
                     _PyCodeExec *callee, MJCallPatchKind kind)
{
    void *items = tramps->call_patches;
    if (_PyJitZone_Reserve(c->a.zone, &items, &tramps->call_patches_cap,
                           tramps->ncall_patches, 1u,
                           sizeof(MJCallPatchEmit)) < 0)
    {
        _PyJitAsm_Error(&c->a, "out of memory");
        return;
    }
    tramps->call_patches = (MJCallPatchEmit *)items;
    tramps->call_patches[tramps->ncall_patches++] = (MJCallPatchEmit){
        .call_off = call_off,
        .fb_lbl = fb_lbl,
        .callee = callee,
        .kind = (uint8_t)kind,
    };
}

/* Shared control-flow plan for MJ_TERM_EXIT_DISPATCH with fast_call == 1.
 *
 * State transitions shared by x86-64 and AArch64 fast-call lowering:
 *   entry -> depth/lltrace guard -> [fallback_lbl]
 *         -> tail_t2 mode: fast_mode == 2 check -> [try_fast1_lbl]
 *                          call fast2 -> zero ret -> [bail_lbl]
 *                          caller still tuple2? -> [box_t2_lbl] -> tail_t2_bid
 *         -> unpack2 mode: call fast2 -> zero ret -> [bail_lbl]
 *                          store 2 results (+ [reload_lbl] if pinned locals) -> ret2_bid
 *         -> fast1 mode:   call fast1 -> zero ret -> [bail_lbl]
 *                          store 1 result (+ [reload_lbl] if pinned locals) -> ret1_bid
 *
 * Allocates all required cold stub labels, appends the MJFastCallStub record,
 * and marks required shared trampolines; backends consume the plan using their
 * own calling conventions. Returns 0 on success, -1 on zone OOM or assembler
 * error. */
typedef struct {
    int has_tail_t2;
    int has_u2;
    _PyCodeExec *direct_callee;
    int fallback_lbl;
    int bail_lbl;
    int try_fast1_lbl;
    int reload_lbl;
    int reload_back_lbl;
    int box_t2_lbl;
} MJFastCallPlan;

static inline int
_PyMethodTarget_PlanFastCall(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                             const MJBlock *b, MJTrampolines *tramps,
                             MJFastCallPlan *out)
{
    if (c->a.failed) {
        return -1;
    }
    void *items = tramps->fast_stubs;
    if (_PyJitZone_Reserve(c->a.zone, &items, &tramps->fast_stubs_cap,
                           tramps->nfast_stubs, 1u,
                           sizeof(MJFastCallStub)) < 0)
    {
        _PyJitAsm_Error(&c->a, "out of memory");
        return -1;
    }
    tramps->fast_stubs = (MJFastCallStub *)items;
    int has_tail_t2 = b->u.dispatch.tail_tuple2 &&
                      b->u.dispatch.tail_t2_bid >= 0 && m->has_fast_tuple2;
    int has_u2 = !has_tail_t2 && b->u.dispatch.has_unpack2 &&
                 b->u.dispatch.ret2_bid >= 0;
    _PyCodeExec *direct_callee = b->u.dispatch.direct_callee;
    int fallback_lbl = _PyJitAsm_Label(&c->a);
    int bail_lbl = _PyJitAsm_Label(&c->a);
    int try_fast1_lbl = (has_u2 || has_tail_t2) ? _PyJitAsm_Label(&c->a) : -1;
    if (direct_callee != NULL) {
        if (tramps->fast1_fb_ret0_lbl < 0) {
            tramps->fast1_fb_ret0_lbl = _PyJitAsm_Label(&c->a);
        }
        if ((has_u2 || has_tail_t2) && tramps->fast2_fb_ret0_lbl < 0) {
            tramps->fast2_fb_ret0_lbl = _PyJitAsm_Label(&c->a);
        }
    }
    int reload_lbl = (!has_tail_t2 && m->npinned_locals > 0)
        ? _PyJitAsm_Label(&c->a) : -1;
    int reload_back_lbl = (reload_lbl >= 0) ? _PyJitAsm_Label(&c->a) : -1;
    int box_t2_lbl = (has_tail_t2 || has_u2) ? _PyJitAsm_Label(&c->a) : -1;
    if (c->a.failed) {
        return -1;
    }
    uint8_t vm = (m->block_viter_mask != NULL && b->id < m->block_viter_cap)
        ? (uint8_t)m->block_viter_mask[b->id] : 0u;
    tramps->fast_stubs[tramps->nfast_stubs++] = (MJFastCallStub){
        .fallback_lbl = fallback_lbl,
        .bail_lbl = bail_lbl,
        .try_fast1_lbl = try_fast1_lbl,
        .reload_lbl = reload_lbl,
        .reload_back_lbl = reload_back_lbl,
        .box_t2_lbl = box_t2_lbl,
        .direct_callee = direct_callee,
        .ret_w = b->u.dispatch.ret_w,
        .dst_slot = b->u.dispatch.dst_slot,
        .direct_ret1 = b->u.dispatch.direct_ret1,
        .discard_ret1 = b->u.dispatch.discard_ret1,
        .viter_mask = vm,
        .ret1_bid = b->u.dispatch.ret1_bid,
        .ret_tpl0 = b->u.dispatch.ret_tpl0,
    };
    tramps->used |= MJ_TRAMP_DISPATCH | MJ_TRAMP_FAST_BAIL |
                    MJ_TRAMP_FAST_DRAIN | MJ_TRAMP_INTERPRET;
    if (vm != 0u) {
        tramps->used |= MJ_TRAMP_RAISE;
    }
    if (box_t2_lbl >= 0) {
        tramps->used |= MJ_TRAMP_RAISE_WORD;
    }
    *out = (MJFastCallPlan){
        .has_tail_t2 = has_tail_t2,
        .has_u2 = has_u2,
        .direct_callee = direct_callee,
        .fallback_lbl = fallback_lbl,
        .bail_lbl = bail_lbl,
        .try_fast1_lbl = try_fast1_lbl,
        .reload_lbl = reload_lbl,
        .reload_back_lbl = reload_back_lbl,
        .box_t2_lbl = box_t2_lbl,
    };
    return 0;
}

typedef struct {
    int poll_lbl;
    int hot_lbl;
    uint32_t gate_off;
    uint32_t bypass_off;
    uint32_t tramp_off;
    uint32_t jump_off;
    uint32_t word;
    uint32_t target;
    int32_t target_bid;
    uint8_t wb_flush;
    uint8_t emitted;
} MJSiteEmit;

typedef enum {
    MJ_ENTRY_BARE = 0,
    MJ_ENTRY_PROLOGUE = 1,
    MJ_ENTRY_MID_PROLOGUE = 2,
} MJInlineEntryMode;

/* Shared Method-JIT runtime helper C signatures (Python/jit/target/backend.c). */
extern const _PyTraceCSig _PyMethodTarget_DrainSig;
extern const _PyTraceCSig _PyMethodTarget_DeallocSig;
extern const _PyTraceCSig _PyMethodTarget_MaterializeSig;
extern const _PyTraceCSig _PyMethodTarget_GenSuspendSig;
extern const _PyTraceCSig _PyMethodTarget_GenReturnSig;
extern const _PyTraceCSig _PyMethodTarget_TraceHotSig;
extern const _PyTraceCSig _PyMethodTarget_BoxTuple2Sig;
extern const _PyTraceCSig _PyMethodTarget_FastDrainSig;

/* Plan inline frame.Allocate zeroing runs (skipping caller-written prefix
 * slots and Start.Frame freevars+consts holes). Writes 0..2 contiguous runs
 * into `runs`, sets *nslots_out, and returns the run count, or -1 if the
 * instruction is not eligible for inline lowering. */
extern int _PyMethodTarget_PlanFrameAllocZeros(const _PyJitIR *ir,
                                               _PyJitRef alloc_ref,
                                               int *nslots_out,
                                               _PyJitZeroRun runs[2]);

extern uint32_t _PyMethodTarget_MinHelperOutBytes(void);
extern int _PyMethodTarget_PinLocalReg(int pin_idx);
extern int _PyMethodTarget_PinOwnedMaskReg(int pin_idx);
extern void _PyMethodTarget_ReloadPinnedLocals(_PyJitCodegen *c,
                                               const _PyJitMethodEmit *m);
extern void _PyMethodTarget_ReloadPinnedLocalsIfDisturbed(_PyJitCodegen *c,
                                                          const _PyJitMethodEmit *m,
                                                          MJTrampolines *tramps,
                                                          int is_cold);
extern void _PyMethodTarget_FlushPinnedLocals(_PyJitCodegen *c,
                                              const _PyJitMethodEmit *m,
                                              uint8_t mask);
extern void _PyMethodTarget_EmitFrameSlotCopy(_PyJitCodegen *c,
                                              uint16_t dst_slot,
                                              uint16_t src_slot);
extern void _PyMethodTarget_EmitFrameSlotStoreLoc(_PyJitCodegen *c,
                                                  uint16_t dst_slot,
                                                  _PyJitLoc src_loc,
                                                  int is_const,
                                                  int64_t const_val);
extern void _PyMethodTarget_LoadPinnedToLoc(_PyJitCodegen *c,
                                            const _PyJitMethodEmit *m,
                                            int pin_idx, _PyJitLoc dst_loc);
extern void _PyMethodTarget_SyncPinnedStore(_PyJitCodegen *c,
                                            const _PyJitMethodEmit *m,
                                            int pin_idx, _PyJitLoc val_loc);
extern int _PyMethodTarget_NeedsSharedPrologue(const _PyJitCodegen *c,
                                               const _PyJitMethodEmit *m);
extern int _PyMethodTarget_CanInlineHotDispatch(const _PyJitCodegen *c,
                                                uint32_t hot_dispatch_count);
extern int _PyMethodTarget_CanInlineRestPrologues(const _PyJitCodegen *c,
                                                  uint32_t above);
extern uint32_t _PyMethodTarget_ComputeFastSavedMask(const _PyJitMethodEmit *m,
                                                     uint32_t used_gpr_mask);
extern uint32_t _PyMethodTarget_EmitW0InlineEntry(_PyJitCodegen *c,
                                                  const _PyJitMethodEmit *m,
                                                  MJInlineEntryMode mode);
extern void _PyMethodTarget_EmitW0FastEntries(_PyJitCodegen *c,
                                              const _PyJitMethodEmit *m,
                                              int b0_label,
                                              MJTrampolines *tramps,
                                              uint32_t *entry0_off,
                                              uint32_t *fast_off,
                                              uint32_t *fast_t2_off);
extern void _PyMethodTarget_EmitLeafOuterPrologue(_PyJitCodegen *c,
                                                  const _PyJitMethodEmit *m,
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
                                             const _PyJitMethodEmit *m,
                                             const MJBlock *b,
                                             int leaf_rec_lbl,
                                             int leaf_bail_lbl,
                                             int tgt_lbl,
                                             int next_lbl);
extern void _PyMethodTarget_EmitLeafOtherCall(_PyJitCodegen *c,
                                              const _PyJitMethodEmit *m,
                                              const MJBlock *b,
                                              MJTrampolines *tramps,
                                              int leaf_bail_lbl,
                                              int tgt_lbl,
                                              int next_lbl);
extern void _PyMethodTarget_EmitLeafEpilogues(_PyJitCodegen *c,
                                              const _PyJitMethodEmit *m,
                                              uint32_t saved_mask,
                                              int npushes,
                                              uint32_t frame_size,
                                              int leaf_ret_lbl,
                                              int leaf_bail_lbl,
                                              int leaf_bail_early_lbl);
extern void _PyMethodTarget_EmitSharedPrologue(_PyJitCodegen *c,
                                               const _PyJitMethodEmit *m,
                                               int label);
extern void _PyMethodTarget_BeginCold(_PyJitCodegen *c,
                                      const _PyJitMethodEmit *m,
                                      int needs_prologue);
extern void _PyMethodTarget_EmitFastReturn(_PyJitCodegen *c,
                                           const _PyJitMethodEmit *m,
                                           const MJBlock *b,
                                           MJTrampolines *tramps);
extern const void *_PyMethodTarget_DirectCallTarget(const void *entry);
extern int _PyMethodTarget_PatchDirectCall(uint8_t *call_at, const void *dest);
extern int _PyMethodTarget_PatchDirectCallUnsealed(uint8_t *call_at,
                                                   const void *dest);
extern void _PyMethodTarget_EmitFastTuple2Branch(_PyJitCodegen *c,
                                                 const _PyJitMethodEmit *m,
                                                 const MJBlock *b);
extern void _PyMethodTarget_EmitFastDrainAndCheck(_PyJitCodegen *c,
                                                  const _PyJitMethodEmit *m,
                                                  uint32_t resume_w,
                                                  uint8_t viter_mask,
                                                  MJTrampolines *tramps);
extern void _PyMethodTarget_EmitBodyGate(_PyJitCodegen *c);
extern void _PyMethodTarget_EmitLoopEntryCount(_PyJitCodegen *c,
                                               _PyTraceSlot *slot);
extern void _PyMethodTarget_StoreTplSlot(_PyJitCodegen *c, int16_t slot,
                                         _PyJitLoc src, int cls, int width,
                                         int is_signed, int deref);
/* Return 1 if lowering instruction j in ir preserves CPU condition flags
 * (EFLAGS on x86-64, NZCV on AArch64), or 0 conservatively otherwise.
 * Generic skip/leaf-mode elision stays in method/codegen.c; target backends
 * own the instruction-selection preservation contract. */
extern int _PyMethodTarget_InsPreservesFlags(const _PyJitCodegen *c,
                                             const _PyJitIR *ir,
                                             uint32_t j);
/* Unified callee-saved register budget solver shared across targets
 * (target/lower_plan.c): jointly ranks candidate pinned locals and the
 * Py_OWNED_MASK register by net loop-weighted dynamic savings. */
extern void _PyMethodTarget_SolveRegBudget(const MJRegBudgetInput *in,
                                           MJRegBudgetPlan *out);

/* Return 1 if constant PyValue bits are statically uncounted (null, inline
 * number/index, immortal-tagged, or immortal heap object pointer). */
extern int _PyMethodTarget_ConstBitsUncounted(uint64_t bits);

/* Plan tag-strip elision for val.AsObject(v):
 *   0 = generic (backend must strip Py_TAG_REFCNT)
 *   1 = v is statically a counted heap pointer (bit 0 already 0; move only)
 *   2 = v is a constant (*const_obj_out receives pre-stripped pointer bits). */
extern int _PyMethodTarget_PlanValAsObject(const _PyJitCodegen *c,
                                           _PyJitRef v,
                                           uint64_t *const_obj_out);

/* Outcome of shared target-neutral Method-JIT lowering preamble
 * (_PyMethodTarget_LowerCommonOp in target/lower_plan.c). */
typedef enum {
    _PyJIT_LOWER_COMMON_UNHANDLED = 0,
    _PyJIT_LOWER_COMMON_DONE = 1,
    _PyJIT_LOWER_COMMON_FUSED_BOOL = 2,
    _PyJIT_LOWER_COMMON_DEFER = 3,
    _PyJIT_LOWER_COMMON_FUSED_GUARD_KEEP = 4,
    _PyJIT_LOWER_COMMON_FUSED_COLD_CALL = 5,
} _PyMethodLowerCommonResult;

/* Shared Method-JIT LowerOp preamble (pinned-local load/store dirty tracking,
 * fused trace.Guard elision / multi-use flag preservation, fused
 * trace.ColdCallIfFalse detection, and bool-constant compare fusion). */
extern _PyMethodLowerCommonResult _PyMethodTarget_LowerCommonOp(
    _PyJitCodegen *c, const _PyJitMethodEmit *m, const MJBlock *b,
    _PyJitRef k, uint8_t *cur_dirty, int keep_fused_guard,
    int *out_fused_neg);

extern int _PyMethodTarget_LowerOp(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                   const MJBlock *b, _PyJitRef k,
                                   MJTrampolines *tramps,
                                   int32_t close_ip_word,
                                   uint8_t *cur_dirty,
                                   int keep_fused_guard);
extern void _PyMethodTarget_EmitDrainCheck(_PyJitCodegen *c,
                                           MJTrampolines *tramps,
                                           int preserve_ret);
extern void _PyMethodTarget_EmitTerminator(_PyJitCodegen *c,
                                           const _PyJitMethodEmit *m,
                                           const MJBlock *b,
                                           MJTrampolines *tramps,
                                           int32_t next_bid,
                                           int inline_hot_dispatch,
                                           MJSiteEmit *site_emits,
                                           uint8_t cur_dirty);
extern void _PyMethodTarget_FiniSharedDealloc(void);
extern void _PyMethodTarget_EmitColdCloses(_PyJitCodegen *c,
                                           const _PyJitMethodEmit *m,
                                           const uint8_t *cold_wb_flush,
                                           MJTrampolines *tramps);
extern void _PyMethodTarget_EmitDispatchTrampoline(_PyJitCodegen *c,
                                                   const _PyJitMethodEmit *m,
                                                   MJTrampolines *tramps);
extern uint32_t _PyMethodTarget_EmitDivertStub(_PyJitCodegen *c,
                                               const _PyJitMethodEmit *m,
                                               uint32_t word,
                                               MJTrampolines *tramps,
                                               uint8_t wb_flush);
extern uint32_t _PyMethodTarget_EmitDivertToLabel(_PyJitCodegen *c,
                                                  const _PyJitMethodEmit *m,
                                                  int target_label,
                                                  uint8_t wb_flush);
extern void _PyMethodTarget_EmitOsrSiteStubs(_PyJitCodegen *c,
                                             const _PyJitMethodEmit *m,
                                             uint32_t site_idx, MJSiteEmit *se,
                                             MJTrampolines *tramps);
extern void _PyMethodTarget_EmitTrampolines(_PyJitCodegen *c,
                                            const _PyJitMethodEmit *m,
                                            MJTrampolines *tramps,
                                            uint32_t above, int emit_dispatch);
extern void _PyMethodTarget_EmitExternalEntries(_PyJitCodegen *c,
                                                const _PyJitMethodEmit *m,
                                                const MJTrampolines *tramps,
                                                int needs_prologue,
                                                int w0_inline,
                                                int inline_rest_prologues,
                                                uint32_t above,
                                                const uint8_t *hot_entry,
                                                int hot_pass,
                                                int *shared_prologue_emitted,
                                                uint32_t *entry_off);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_TARGET_API_METHOD_TARGET_H */
