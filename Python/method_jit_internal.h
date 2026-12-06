/* Private internal definitions for the direct-lowering flat-CFG SSA
 * method JIT (Python/method_jit.c, Python/method_plan.c,
 * Python/method_expand.c, Python/method_inline.c, Python/method_codegen.c,
 * Python/method_x64.c). */

#ifndef Py_METHOD_JIT_INTERNAL_H
#define Py_METHOD_JIT_INTERNAL_H

#include "pycore_ir.h"
#include "pycore_jit.h"
#include "pycore_jit_log.h"
#include "pycore_method_jit.h"
#include "pycore_trace.h"
#include "pycore_trace_ir.h"
#include "pycore_trace_target.h"
#include "pycore_trace_zone.h"

#ifdef _PY_JIT_SUPPORTED

/* Maximum guard/checked-op side exits inside one MJBlock */
#define MJ_MAX_BLOCK_GUARDS 128
/* Maximum cases on a multi-way CASES terminator (all .rop ops have <= 3) */
#define MJ_MAX_CASES 3
/* Maximum template blocks supported by the method-JIT template expander */
#define MJ_MAX_TPL_BLOCKS 128

/* Special hand-lowered handlers (single table in Python/method_plan.c). */
typedef enum {
    MJ_SPECIAL_NONE = 0,
    MJ_SPECIAL_JUMP_WARM,
    MJ_SPECIAL_START_FRAME,
    MJ_SPECIAL_RESUME_POLL,
    MJ_SPECIAL_CALL_POLY_EXACT,
    MJ_SPECIAL_UNPACK_TUPLE,
    MJ_SPECIAL_UNPACK_LIST,
} MJSpecialHandler;

/* Frame lifecycle phase inside an MJBlockEmit. */
typedef enum {
    MJ_FRAME_LIVE = 0,          // frame is live; instr_ptr may be stale
    MJ_FRAME_IP_PUBLISHED,      // frame->instr_ptr == &words[py_word]
    MJ_FRAME_RETIRED,           // frame popped/retired; must not write instr_ptr
} MJFramePhase;

static inline int
mj_is_poly_shape_op(uint16_t op)
{
#ifdef Py_SHAPES
    return op == _PyTRACE_OP_fb_PolyShape;
#else
    (void)op;
    return 0;
#endif
}

typedef enum {
    MJ_TERM_NONE = 0,
    MJ_TERM_JUMP,            // unconditional jump to succ[0]
    MJ_TERM_BRANCH,          // conditional branch on cond: true->succ[0], false->succ[1]
    MJ_TERM_CASES,           // multi-way C call (1..3 cases), optional drain_after
    MJ_TERM_JUMP_WARM,       // Jump.Warm OSR backedge (poll + gate + counter + jump)
    MJ_TERM_TAKE_ARGS,       // _PyMethodJit_TakeCallArgs(...) -> succ[0]
    MJ_TERM_SPEND_ARGS,      // _PyMethodJit_SpendArgs(...) -> succ[0]
    MJ_TERM_EXIT_INTERPRET,  // tail-call _PyEval_JitInterpret at word
    MJ_TERM_EXIT_MISS,       // tail-call _PyEval_JitMiss at word
    MJ_TERM_EXIT_RAISE,      // tail-call _PyEval_JitProcessError(origin, entry)
    MJ_TERM_EXIT_REDIRECT,   // tail-call _PyEval_JitInterpret at frame->return_pc
    MJ_TERM_EXIT_DISPATCH,   // tail-call _PyEval_JitDispatch(target_frame, target_pc)
} MJTermKind;

typedef struct {
    uint32_t id;
    /* >= 0 if this block is the entry of Python IR word py_word, else -1 */
    int32_t py_word;
    uint8_t is_cold;
    uint8_t has_body_gate;

    /* Block-local linear SSA IR (allocated in MJMethod.zone) */
    _PyTraceIR *ir;

    /* Side-exit targets for trace.Guard / checked MACHINE ops inside ir,
     * indexed by ins->snap (each entry is a block id in MJMethod.blocks) */
    int32_t *guard_targets;
    uint16_t nguards;
    uint16_t guards_cap;

    /* Terminator */
    MJTermKind term;
    int32_t succ[MJ_MAX_CASES];

    /* MJ_TERM_BRANCH */
    _PyTraceRef cond;

    /* MJ_TERM_CASES */
    uint16_t call_op;
    uint8_t call_nargs;
    uint8_t ncases;
    uint8_t drain_after;
    _PyTraceRef call_args[_PyTRACE_MAX_ARGS + 1];
    _PyTraceRef call_out_slot;
    int16_t payload_slot[MJ_MAX_CASES];  // >= 0: tpl_slot index, -1: none
    int16_t second_slot[MJ_MAX_CASES];   // >= 0: tpl_slot for 2nd payload word, -1: none

    /* MJ_TERM_JUMP_WARM */
    uint32_t warm_word;
    uint32_t warm_target;
    uint32_t site_idx;

    /* MJ_TERM_TAKE_ARGS / MJ_TERM_SPEND_ARGS */
    uint32_t helper_word;
    _PyTraceRef helper_child;
    _PyTraceRef helper_dst_off;
    _PyTraceRef helper_first;
    _PyTraceRef helper_count;
    int64_t helper_kept_slot;

    /* MJ_TERM_EXIT_INTERPRET / MJ_TERM_EXIT_MISS / MJ_TERM_EXIT_RAISE */
    uint32_t exit_word;
    uint32_t raise_entry;
    uint8_t raise_use_frame_ip;

    /* MJ_TERM_EXIT_DISPATCH */
    _PyTraceRef disp_frame;
    _PyTraceRef disp_pc;        // _PyTRACE_NO_REF => load disp_frame->instr_ptr

    /* Codegen fields (populated by method_codegen.c) */
    int label;                  // _PyTraceCodegen label for block start
} MJBlock;

/* Attached to unit->method_meta for diversion on word specialization changes */
typedef struct {
    uint32_t nwords;
    uint32_t *body_gate_off;    // UINT32_MAX if none
    uint32_t *divert_stub_off;  // UINT32_MAX if none
} MJUnitMeta;

/* Per-word compilation plan (populated once by Python/method_plan.c) */
typedef struct {
    uint8_t is_head;
    uint8_t is_leader;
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
} MJWordInfo;

/* Whole-method compilation state (allocated on stack/zone during compile) */
typedef struct {
    PyCodeObject *code;
    _PyCodeExec *exec;
    _PyJitUnit *unit;
    const _PyIRWord *words;
    uint32_t nwords;

    _PyTraceZone zone;
    MJWordInfo *winfo;

    MJBlock *blocks;
    uint32_t nblocks;
    uint32_t blocks_cap;

    /* Max cross-block template value slots used by any word */
    uint32_t max_tpl_slots;
    /* Total Jump.Warm sites */
    uint32_t nsites;

    /* Populated by method_codegen.c for observability dumps */
    uint8_t *reachable;
    uint32_t frame_size;

    int failed;
} MJMethod;

/* Intra-EBB value, fact, unbox, and object-field forwarding state
 * (shared between method_expand.c and method_inline.c). */

#define MJ_EBB_MAX_SLOTS  64
#define MJ_EBB_MAX_TPL    32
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
    _PyTraceRef obj;
    int64_t obj_const;
    uint8_t obj_is_const;
    int64_t imm;
    _PyTraceRef val;
} MJEbbField;

typedef struct {
    uint16_t op;
    uint8_t rep;
    _PyTraceRef a0;
    _PyTraceRef a1;
    int64_t c0;
    int64_t c1;
    uint8_t has_c0;
    uint8_t has_c1;
    _PyTraceRef val;
} MJEbbExpr;

typedef struct {
    _PyTraceRef slot_val[MJ_EBB_MAX_SLOTS];
    _PyTraceRef tpl_val[MJ_EBB_MAX_TPL];
    uint8_t flags[MJ_EBB_MAX_REFS];
    uint8_t known_true[MJ_EBB_MAX_REFS];
    _PyTraceRef f64_of[MJ_EBB_MAX_REFS];
    _PyTraceRef int_of[MJ_EBB_MAX_REFS];
    _PyTraceRef as_obj[MJ_EBB_MAX_REFS];
    uint32_t nrefs;

    MJEbbField fields[MJ_EBB_MAX_FIELDS];
    uint16_t nfields;

    MJEbbExpr exprs[MJ_EBB_MAX_EXPRS];
    uint16_t nexprs;

    uint8_t had_effect;
    uint8_t nslots_used;
    uint8_t ntpl_used;
} MJEbbState;

typedef struct {
    MJMethod *m;
    int32_t bid;
    _PyTraceRef thread;
    _PyTraceRef frame;
    MJFramePhase frame_phase;
    uint32_t py_word;
    MJEbbState *ebb;
} MJBlockEmit;

/* Shared helpers in method_jit.c */
extern int32_t _PyMethodJit_NewBlock(MJMethod *m, int32_t py_word, uint8_t is_cold);
extern int _PyMethodJit_AddGuard(MJMethod *m, MJBlock *b, int32_t target_block);
extern int32_t _PyMethodJit_GetMissBlock(MJMethod *m, uint32_t w);
extern int32_t _PyMethodJit_GetInterpretBlock(MJMethod *m, uint32_t w);
extern int _PyMethodJit_StaticTarget(const _PyIRWord *words, uint32_t i);
#ifndef NDEBUG
extern void _PyMethodJit_Verify(const MJMethod *m);
#else
static inline void _PyMethodJit_Verify(const MJMethod *Py_UNUSED(m)) {}
#endif

/* Stage 0 (method_plan.c): single-owner method compilation planner */
extern MJSpecialHandler _PyMethodPlan_SpecialHandler(uint16_t handler);
extern int _PyMethodPlan_NeedsDrainAfter(int op);
extern int _PyMethodPlan_CanLowerTemplate(const MJMethod *m, uint32_t w, int handler);
extern int _PyMethodPlan_CanLowerWord(const MJMethod *m, uint32_t w);
extern int _PyMethodPlan_Build(MJMethod *m);

/* Stage 1 (method_expand.c): expand CFG & EBBs */
extern int _PyMethodJit_ExpandMethod(MJMethod *m);

/* Shared block-emission & EBB helpers (defined in method_expand.c, used by method_inline.c) */
extern void _PyMethodJit_EbbInitRef(MJEbbState *ebb, _PyTraceRef r);
extern uint8_t _PyMethodJit_EbbFlags(const MJEbbState *ebb, _PyTraceRef r);
extern void _PyMethodJit_BeInit(MJBlockEmit *be, MJMethod *m, int32_t bid,
                                uint32_t py_word, MJFramePhase initial_phase,
                                MJEbbState *ebb);
extern _PyTraceRef _PyMethodJit_BeEmit(MJBlockEmit *be, const _PyTraceIns *proto,
                                       const _PyTraceRef *args);
extern _PyTraceRef _PyMethodJit_BeEmitOp(MJBlockEmit *be, uint16_t op, uint8_t rep,
                                         uint16_t field, int64_t imm,
                                         const _PyTraceRef *args, int nargs);
extern _PyTraceRef _PyMethodJit_BeEmitUnary(MJBlockEmit *be, uint16_t op, uint8_t rep,
                                            _PyTraceRef a);
extern _PyTraceRef _PyMethodJit_BeConst(MJBlockEmit *be, uint8_t rep, int64_t val);
extern _PyTraceRef _PyMethodJit_BeThread(MJBlockEmit *be);
extern _PyTraceRef _PyMethodJit_BeFrame(MJBlockEmit *be);
extern _PyTraceRef _PyMethodJit_BeLoadTpl(MJBlockEmit *be, uint16_t slot, uint8_t rep);
extern void _PyMethodJit_BeStoreTpl(MJBlockEmit *be, uint16_t slot, _PyTraceRef val);
extern _PyTraceRef _PyMethodJit_BeLoadHome(MJBlockEmit *be, int slot);
extern void _PyMethodJit_BeStoreHome(MJBlockEmit *be, int slot, _PyTraceRef val);
extern _PyTraceRef _PyMethodJit_BeDup(MJBlockEmit *be, _PyTraceRef v);
extern void _PyMethodJit_BeClose(MJBlockEmit *be, _PyTraceRef v);
extern _PyTraceRef _PyMethodJit_BeTryFoldOp(MJBlockEmit *be, uint16_t op, uint8_t rep,
                                            uint16_t field, int64_t imm,
                                            const _PyTraceRef *args, int nargs);
extern void _PyMethodJit_BeRecordOpResult(MJBlockEmit *be, uint16_t op, uint8_t rep,
                                          uint16_t field, int64_t imm,
                                          const _PyTraceRef *args, int nargs,
                                          _PyTraceRef r);
extern _PyTraceRef _PyMethodJit_BeEmitBinop(MJBlockEmit *be, uint16_t op, uint8_t rep,
                                            _PyTraceRef a, _PyTraceRef b);
extern int _PyMethodJit_BeEmitGuard(MJBlockEmit *be, _PyTraceRef cond, int32_t target_bid);
extern _PyTraceRef _PyMethodJit_BeLoadFieldCached(MJBlockEmit *be, _PyTraceRef obj,
                                                  uint16_t field, uint8_t rep, int64_t imm);
extern void _PyMethodJit_BeInitField(MJBlockEmit *be, _PyTraceRef obj, uint16_t field,
                                     int64_t imm, _PyTraceRef val);
extern _PyTraceRef _PyMethodJit_BeLoadAtOff(MJBlockEmit *be, _PyTraceRef base_ptr,
                                            int64_t byte_off, uint8_t rep);
extern void _PyMethodJit_BeStoreAtOff(MJBlockEmit *be, _PyTraceRef base_ptr,
                                      int64_t byte_off, _PyTraceRef val);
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

/* Small-callee inliner (method_inline.c) */
extern int _PyMethodJit_TryInlineCall(MJMethod *m, uint32_t w, int handler,
                                      MJBlockEmit *ebb_be);

/* Stage 2 (method_codegen.c): allocate, lower, place, and seal into unit */
extern size_t _PyMethodJit_EmitMethod(MJMethod *m);

/* Target-specific method-JIT codegen hooks (Python/method_x64.c) */
enum {
    MJ_TRAMP_INTERPRET = 1u << 0,
    MJ_TRAMP_DIVERTED  = 1u << 1,
    MJ_TRAMP_MISS      = 1u << 2,
    MJ_TRAMP_DISPATCH  = 1u << 3,
    MJ_TRAMP_TRACE_HOT = 1u << 4,
    MJ_TRAMP_REDIRECT  = 1u << 5,
    MJ_TRAMP_RAISE     = 1u << 6,
};

typedef struct {
    int shared_prologue;
    int tramp_interpret;
    int tramp_diverted;
    int tramp_miss;
    int tramp_dispatch;
    int tramp_trace_hot;
    int tramp_redirect;
    int tramp_raise;
    uint32_t used;
} MJTrampolines;

typedef struct {
    int poll_lbl;
    int hot_lbl;
    uint32_t gate_off;
    uint32_t tramp_off;
    uint32_t jump_off;
    uint32_t word;
    uint32_t target;
} MJSiteEmit;

extern uint32_t _PyMethodTarget_MinHelperOutBytes(void);
extern int _PyMethodTarget_NeedsSharedPrologue(const _PyTraceCodegen *c);
extern int _PyMethodTarget_CanInlineRestPrologues(const _PyTraceCodegen *c,
                                                  uint32_t above);
extern uint32_t _PyMethodTarget_EmitW0InlineEntry(_PyTraceCodegen *c,
                                                  int needs_prologue);
extern void _PyMethodTarget_EmitSharedPrologue(_PyTraceCodegen *c, int label);
extern void _PyMethodTarget_EmitBodyGate(_PyTraceCodegen *c);
extern void _PyMethodTarget_StoreTplSlot(_PyTraceCodegen *c, int16_t slot,
                                         _PyTraceLoc src, int cls, int width,
                                         int is_signed, int deref);
extern void _PyMethodTarget_EmitDrainCheck(_PyTraceCodegen *c);
extern void _PyMethodTarget_EmitTerminator(_PyTraceCodegen *c, const MJMethod *m,
                                           const MJBlock *b, MJTrampolines *tramps,
                                           int32_t next_bid, int inline_hot_dispatch,
                                           MJSiteEmit *site_emits);
extern void _PyMethodTarget_EmitColdCloses(_PyTraceCodegen *c);
extern uint32_t _PyMethodTarget_EmitDivertStub(_PyTraceCodegen *c, uint32_t word,
                                               MJTrampolines *tramps);
extern void _PyMethodTarget_EmitOsrSiteStubs(_PyTraceCodegen *c, const MJMethod *m,
                                             uint32_t site_idx, MJSiteEmit *se,
                                             MJTrampolines *tramps);
extern void _PyMethodTarget_EmitTrampolines(_PyTraceCodegen *c,
                                            const MJTrampolines *tramps);
extern void _PyMethodTarget_EmitExternalEntries(_PyTraceCodegen *c,
                                                const MJMethod *m,
                                                const MJTrampolines *tramps,
                                                int needs_prologue, int w0_inline,
                                                int inline_rest_prologues,
                                                uint32_t above,
                                                uint32_t *entry_off);

#endif  /* _PY_JIT_SUPPORTED */
#endif  /* !Py_METHOD_JIT_INTERNAL_H */
