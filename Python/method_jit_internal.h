/* Private internal definitions for the M8 direct-lowering flat-CFG SSA
 * method JIT (Python/method_jit.c, Python/method_expand.c,
 * Python/method_codegen.c). */

#ifndef Py_METHOD_JIT_INTERNAL_H
#define Py_METHOD_JIT_INTERNAL_H

#include "pycore_ir.h"
#include "pycore_jit.h"
#include "pycore_method_jit.h"
#include "pycore_trace.h"
#include "pycore_trace_ir.h"
#include "pycore_trace_target.h"
#include "pycore_trace_zone.h"

#ifdef _PY_JIT_SUPPORTED

/* Maximum guard/checked-op side exits inside one M8Block */
#define M8_MAX_BLOCK_GUARDS 128
/* Maximum cases on a multi-way CASES terminator (all .rop ops have <= 3) */
#define M8_MAX_CASES 3

typedef enum {
    M8_TERM_NONE = 0,
    M8_TERM_JUMP,            // unconditional jump to succ[0]
    M8_TERM_BRANCH,          // conditional branch on cond: true->succ[0], false->succ[1]
    M8_TERM_CASES,           // multi-way C call (1..3 cases), optional drain_after
    M8_TERM_JUMP_WARM,       // Jump.Warm OSR backedge (poll + gate + counter + jump)
    M8_TERM_TAKE_ARGS,       // _PyMethodJit_TakeCallArgs(...) -> succ[0]
    M8_TERM_SPEND_ARGS,      // _PyMethodJit_SpendArgs(...) -> succ[0]
    M8_TERM_EXIT_INTERPRET,  // tail-call _PyEval_JitInterpret at word
    M8_TERM_EXIT_MISS,       // tail-call _PyEval_JitMiss at word
    M8_TERM_EXIT_RAISE,      // tail-call _PyEval_JitProcessError(origin, entry)
    M8_TERM_EXIT_REDIRECT,   // tail-call _PyEval_JitInterpret at frame->return_pc
    M8_TERM_EXIT_DISPATCH,   // tail-call _PyEval_JitDispatch(target_frame, target_pc)
} M8TermKind;

typedef struct {
    uint32_t id;
    /* >= 0 if this block is the entry of Python IR word py_word, else -1 */
    int32_t py_word;
    uint8_t is_cold;
    uint8_t has_body_gate;

    /* Block-local linear SSA IR (allocated in M8Method.zone) */
    _PyTraceIR *ir;

    /* Side-exit targets for trace.Guard / checked MACHINE ops inside ir,
     * indexed by ins->snap (each entry is a block id in M8Method.blocks) */
    int32_t *guard_targets;
    uint16_t nguards;
    uint16_t guards_cap;

    /* Terminator */
    M8TermKind term;
    int32_t succ[M8_MAX_CASES];

    /* M8_TERM_BRANCH */
    _PyTraceRef cond;

    /* M8_TERM_CASES */
    uint16_t call_op;
    uint8_t call_nargs;
    uint8_t ncases;
    uint8_t drain_after;
    _PyTraceRef call_args[_PyTRACE_MAX_ARGS + 1];
    _PyTraceRef call_out_slot;
    int16_t payload_slot[M8_MAX_CASES];  // >= 0: tpl_slot index, -1: none
    int16_t second_slot[M8_MAX_CASES];   // >= 0: tpl_slot for 2nd payload word, -1: none

    /* M8_TERM_JUMP_WARM */
    uint32_t warm_word;
    uint32_t warm_target;
    uint32_t site_idx;

    /* M8_TERM_TAKE_ARGS / M8_TERM_SPEND_ARGS */
    uint32_t helper_word;
    _PyTraceRef helper_child;
    _PyTraceRef helper_dst_off;
    _PyTraceRef helper_first;
    _PyTraceRef helper_count;
    int64_t helper_kept_slot;

    /* M8_TERM_EXIT_INTERPRET / M8_TERM_EXIT_MISS / M8_TERM_EXIT_RAISE */
    uint32_t exit_word;
    uint32_t raise_entry;
    uint8_t raise_use_frame_ip;

    /* M8_TERM_EXIT_DISPATCH */
    _PyTraceRef disp_frame;
    _PyTraceRef disp_pc;        // _PyTRACE_NO_REF => load disp_frame->instr_ptr

    /* Codegen fields (populated by method_codegen.c) */
    int label;                  // _PyTraceCodegen label for block start
} M8Block;

/* Attached to unit->method_meta for diversion on word specialization changes */
typedef struct {
    uint32_t nwords;
    uint32_t *body_gate_off;    // UINT32_MAX if none
    uint32_t *divert_stub_off;  // UINT32_MAX if none
} M8UnitMeta;

/* Per-word compilation info */
typedef struct {
    uint8_t is_head;
    uint8_t is_leader;
    uint8_t lowered;            // 1 if natively lowered by M8, 0 if fallback
    uint8_t needs_gate;         // 1 if arm can change via specialization/start/resume
    uint16_t handler;
    int32_t entry_block;        // block id for word start (or fallback interpret block)
    int32_t miss_block;         // cached cold MISS block id for this word, or -1
    int32_t interpret_block;    // cached cold INTERPRET block id for this word, or -1
    uint32_t site_idx;          // index into unit->sites if Jump.Warm, else UINT32_MAX
} M8WordInfo;

/* Whole-method compilation state (allocated on stack/zone during compile) */
typedef struct {
    PyCodeObject *code;
    _PyCodeExec *exec;
    _PyJitUnit *unit;
    const _PyIRWord *words;
    uint32_t nwords;

    _PyTraceZone zone;
    M8WordInfo *winfo;

    M8Block *blocks;
    uint32_t nblocks;
    uint32_t blocks_cap;

    /* Max cross-block template value slots used by any word */
    uint32_t max_tpl_slots;
    /* 1 if any block emits own.Close (needs state_off for cold close save) */
    uint8_t has_close;
    /* Total Jump.Warm sites */
    uint32_t nsites;

    /* Populated by method_codegen.c for observability dumps */
    uint8_t *reachable;
    uint32_t frame_size;

    int failed;
} M8Method;

/* Intra-EBB value, fact, unbox, and object-field forwarding state
 * (shared between method_expand.c and method_inline.c). */

#define M8_EBB_MAX_SLOTS  64
#define M8_EBB_MAX_TPL    32
#define M8_EBB_MAX_REFS   1024
#define M8_EBB_MAX_FIELDS 128
#define M8_EBB_MAX_EXPRS  128

#define M8_FACT_INT       (1u << 0)
#define M8_FACT_FLOAT     (1u << 1)
#define M8_FACT_NUMBER    (1u << 2)
#define M8_FACT_OBJECT    (1u << 3)
#define M8_FACT_UNCOUNTED (1u << 4)

typedef struct {
    uint16_t field;
    _PyTraceRef obj;
    int64_t obj_const;
    uint8_t obj_is_const;
    int64_t imm;
    _PyTraceRef val;
} M8EbbField;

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
} M8EbbExpr;

typedef struct {
    _PyTraceRef slot_val[M8_EBB_MAX_SLOTS];
    _PyTraceRef tpl_val[M8_EBB_MAX_TPL];
    uint8_t flags[M8_EBB_MAX_REFS];
    uint8_t known_true[M8_EBB_MAX_REFS];
    _PyTraceRef f64_of[M8_EBB_MAX_REFS];
    _PyTraceRef int_of[M8_EBB_MAX_REFS];
    _PyTraceRef as_obj[M8_EBB_MAX_REFS];
    uint32_t nrefs;

    M8EbbField fields[M8_EBB_MAX_FIELDS];
    uint16_t nfields;

    M8EbbExpr exprs[M8_EBB_MAX_EXPRS];
    uint16_t nexprs;

    uint8_t had_effect;
    uint8_t nslots_used;
    uint8_t ntpl_used;
} M8EbbState;

typedef struct {
    M8Method *m;
    int32_t bid;
    _PyTraceRef thread;
    _PyTraceRef frame;
    _PyTraceRef tpl_base;
    uint8_t ip_published;
    uint8_t frame_retired;
    uint32_t py_word;
    M8EbbState *ebb;
} M8BlockEmit;

/* Shared helpers in method_jit.c */
extern int32_t _PyMethodJit_NewBlock(M8Method *m, int32_t py_word, uint8_t is_cold);
extern int _PyMethodJit_AddGuard(M8Method *m, M8Block *b, int32_t target_block);
extern int32_t _PyMethodJit_GetMissBlock(M8Method *m, uint32_t w);
extern int32_t _PyMethodJit_GetInterpretBlock(M8Method *m, uint32_t w);
extern int _PyMethodJit_StaticTarget(const _PyIRWord *words, uint32_t i);
#ifndef NDEBUG
extern void _PyMethodJit_Verify(const M8Method *m);
#endif

/* Stage 1 (method_expand.c): inspect lowerability, emit helpers & expand CFG */
extern int _PyMethodJit_CanLowerWord(const M8Method *m, uint32_t w);
extern int _PyMethodJit_ExpandMethod(M8Method *m);

/* Shared block-emission & EBB helpers (defined in method_expand.c, used by method_inline.c) */
extern void _PyMethodJit_EbbReset(M8EbbState *ebb);
extern void _PyMethodJit_EbbClearTpl(M8EbbState *ebb);
extern void _PyMethodJit_EbbInitRef(M8EbbState *ebb, _PyTraceRef r);
extern uint8_t _PyMethodJit_EbbFlags(const M8EbbState *ebb, _PyTraceRef r);
extern void _PyMethodJit_BeInit(M8BlockEmit *be, M8Method *m, int32_t bid,
                                uint32_t py_word, uint8_t frame_retired,
                                M8EbbState *ebb);
extern _PyTraceRef _PyMethodJit_BeEmit(M8BlockEmit *be, const _PyTraceIns *proto,
                                       const _PyTraceRef *args);
extern _PyTraceRef _PyMethodJit_BeConst(M8BlockEmit *be, uint8_t rep, int64_t val);
extern _PyTraceRef _PyMethodJit_BeThread(M8BlockEmit *be);
extern _PyTraceRef _PyMethodJit_BeFrame(M8BlockEmit *be);
extern _PyTraceRef _PyMethodJit_BeLoadTpl(M8BlockEmit *be, uint16_t slot, uint8_t rep);
extern void _PyMethodJit_BeStoreTpl(M8BlockEmit *be, uint16_t slot, _PyTraceRef val);
extern _PyTraceRef _PyMethodJit_BeLoadHome(M8BlockEmit *be, int slot);
extern void _PyMethodJit_BeStoreHome(M8BlockEmit *be, int slot, _PyTraceRef val);
extern _PyTraceRef _PyMethodJit_BeDup(M8BlockEmit *be, _PyTraceRef v);
extern void _PyMethodJit_BeClose(M8BlockEmit *be, _PyTraceRef v);
extern _PyTraceRef _PyMethodJit_BeTryFoldOp(M8BlockEmit *be, uint16_t op, uint8_t rep,
                                            uint16_t field, int64_t imm,
                                            const _PyTraceRef *args, int nargs);
extern void _PyMethodJit_BeRecordOpResult(M8BlockEmit *be, uint16_t op, uint8_t rep,
                                          uint16_t field, int64_t imm,
                                          const _PyTraceRef *args, int nargs,
                                          _PyTraceRef r);
extern _PyTraceRef _PyMethodJit_BeEmitBinop(M8BlockEmit *be, uint16_t op, uint8_t rep,
                                            _PyTraceRef a, _PyTraceRef b);
extern int _PyMethodJit_BeEmitGuard(M8BlockEmit *be, _PyTraceRef cond, int32_t target_bid);
extern _PyTraceRef _PyMethodJit_BeLoadFieldCached(M8BlockEmit *be, _PyTraceRef obj,
                                                  uint16_t field, uint8_t rep, int64_t imm);
extern void _PyMethodJit_BeInitField(M8BlockEmit *be, _PyTraceRef obj, uint16_t field,
                                     int64_t imm, _PyTraceRef val);
extern _PyTraceRef _PyMethodJit_BeLoadAtPtr(M8BlockEmit *be, _PyTraceRef ptr_ref,
                                            uint8_t rep);
extern _PyTraceRef _PyMethodJit_BeLoadAtOff(M8BlockEmit *be, _PyTraceRef base_ptr,
                                            int64_t byte_off, uint8_t rep);
extern _PyTraceRef _PyMethodJit_BeLoadU32At(M8BlockEmit *be, _PyTraceRef base_ptr,
                                            int64_t byte_off);
extern _PyTraceRef _PyMethodJit_BeLoadU16At(M8BlockEmit *be, _PyTraceRef base_ptr,
                                            int64_t byte_off);
extern void _PyMethodJit_BeStoreAtOff(M8BlockEmit *be, _PyTraceRef base_ptr,
                                      int64_t byte_off, _PyTraceRef val);
extern void _PyMethodJit_BeStoreU32At(M8BlockEmit *be, _PyTraceRef base_ptr,
                                      int64_t byte_off, _PyTraceRef val);
extern void _PyMethodJit_BeStoreU8At(M8BlockEmit *be, _PyTraceRef base_ptr,
                                     int64_t byte_off, _PyTraceRef val);
extern int32_t _PyMethodJit_TargetWordBlock(M8Method *m, uint32_t target_w);
extern int _PyMethodJit_ExpandTemplateWord(M8Method *m, uint32_t w, int handler,
                                           int32_t entry_bid, uint8_t force_cold,
                                           int32_t raw_miss_bid, M8BlockEmit *ebb_be);

/* Small-callee inliner (method_inline.c) */
extern int _PyMethodJit_TryInlineCall(M8Method *m, uint32_t w, int handler,
                                      M8BlockEmit *ebb_be);

/* Stage 2 (method_codegen.c): allocate, lower, place, and seal into unit */
extern size_t _PyMethodJit_EmitMethod(M8Method *m);

#endif  /* _PY_JIT_SUPPORTED */
#endif  /* !Py_METHOD_JIT_INTERNAL_H */
