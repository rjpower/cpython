/*
 * Shared compiler state and cross-TU interface turning a closed _PyTraceLog
 * into trace IR (_PyJitIR). Connects word reduction (reduce.c), template
 * expansion (expand.c, expand_calls.c, expand_spans.c), frame-home tracking
 * (state.c), virtual inlined frames (passes/vframe.c), carry analysis
 * (carry.c), and loop/side-trace lowering (loop.c).
 *
 * Compilation allocates transient state from c->zone; state.c maintains the
 * innermost activation c->act while other modules read it only. Runtime trace
 * lifecycle and public entry points live in Include/internal/pycore_jit_trace.h.
 */

#ifndef Py_JIT_TRACE_BUILD_H
#define Py_JIT_TRACE_BUILD_H

#include "Python.h"
#include "pycore_attr_recipe.h"   // template constants
#include "pycore_ceval.h"         // template constants
#include "pycore_code.h"
#include "pycore_ir.h"            // _PyIR_FbEntry()
#include "pycore_rop_metadata.h"  // ROP_HANDLER_*, _PyRop_Arms
#include "pycore_value.h"
#include "jit_ir.h"
#include "jit_trace_pass.h"            // _PyJitFacts, the emitter, the passes
#include "jit_template.h"
#include "jit_trace.h"
#include "internal.h"

#include <stdarg.h>

/* Template index for JitLocEntry.tpl, or JIT_LOC_NO_TPL if absent. */
static inline uint16_t
tpl_loc_index(const _PyJitTpl *tpl)
{
    return tpl != NULL ? (uint16_t)(tpl - _PyJit_Templates) : JIT_LOC_NO_TPL;
}

#define MAX_ROOTS 16
/* A value of the template that is a recipe (fb.MakeRecipe): an index into
 * the word's recipes, which have no trace instruction.  Disjoint from
 * [0, _PyJIT_MAX_INS), VFRAME(...), and pass sentinels. */
#define REF_RECIPE _PyJIT_REF_RECIPE_BASE

#define MAX_LEVELS (_PyTrace_MAX_DEPTH + 1)

/* The calls a compilation runs residually though it could inline them:
 * after a refusal inside an inlined callee, the compilation runs again with
 * that callee's call residual (reduce.c) */
#define MAX_RESIDUAL_RETRIES 4

typedef struct compiler compiler;

/* The pointer of virtual level d (Python/jit/trace/passes/vframe.c), an inlined
 * callee that has no frame in memory: a marker that stands for it in the
 * frame model and the template's values, which no instruction takes */
#define VFRAME(d) ((_PyJitRef)(_PyJIT_REF_VFRAME_BASE + (d)))

static_assert(REF_RECIPE >= _PyJIT_MAX_INS,
              "REF_RECIPE must not overlap IR instruction refs");
static_assert(REF_RECIPE + MAX_RECIPES <= _PyJIT_REF_VFRAME_BASE,
              "REF_RECIPE range must not overlap VFRAME markers");
static_assert(_PyJIT_REF_VFRAME_BASE + MAX_LEVELS < _PyTRACE_RULE_RETRY,
              "VFRAME markers must not overlap pass sentinels");

static inline int
is_recipe_ref(_PyJitRef r)
{
    return r >= REF_RECIPE && r < REF_RECIPE + MAX_RECIPES;
}

static inline int
is_vframe(_PyJitRef r)
{
    return r >= _PyJIT_REF_VFRAME_BASE && r <= VFRAME(MAX_LEVELS);
}

/* The word being expanded (expand.c).  The frame model reads the
 * owners it holds (a snapshot's releases) and ends its effects at a
 * retirement; the reducer decides whether it inlines. */
typedef struct {
    /* Its log entry k, the entry of the word the trace goes on at (k + 1,
     * or the caller's word after a residual call) and that word */
    int k, knext;
    uint32_t next;
    const _PyTraceLogEntry *entry;
    const _PyJitTpl *tpl;
    uint64_t opd[_PyJIT_TPL_MAX_OPERANDS];
    uint8_t opd_local[_PyJIT_TPL_MAX_OPERANDS];
    _PyJitRef val[_PyJIT_TPL_MAX_VALUES];
    tpl_recipe recipes[MAX_RECIPES];
    int nrecipes;
    /* The values that are uses of a logged operand: its position */
    _PyJitRef root_ref[MAX_ROOTS];
    uint8_t root_pos[MAX_ROOTS];
    int nroots;
    /* The owners the word holds that no home or close has taken yet */
    _PyJitRef pending[MAX_PENDING];
    int npending;
    uint16_t wrote[MAX_PENDING];    // the slots the word writes
    int nwrote;
    /* The values that the word's PUBLISH_ITEMS (the old values of a span's
     * homes) and TAKE_HOMES (their owners) keep, in element order, which its
     * CLOSE_ITEMS closes */
    _PyJitRef items_old[MAX_PENDING];
    int nitems_old;
    /* Temporary owners retired by RETIRE_SPAN (own.RetireSources) before
     * frame.Publish; closed at POINT so dst is published before any drain. */
    _PyJitRef retired_span[MAX_PENDING];
    int nretired_span;
    int effect;             // the word had an effect: a guard now is post-action
    int published;          // the word's homes are written (frame.Publish's point)
    int python;             // the word ran a row that runs Python (Calls into Python)
    int returned;           // the word's callee level returned: the frame is its caller
    int returned_virtual;   // the inlined return retired a virtual frame (closes at Deliver)
    int return_delivered;   // the inlined return wrote caller's return_slot
    _PyJitRef return_saved_old; // displaced old value when delivered before queue check
    int inlining;           // the word is a call whose callee the trace inlines
    /* The word is the completion of a callee that returned into its call
     * word (expand.c expand_completion): the callee's result, which
     * the template's first block takes, and the discard slot it waited in
     * until then.  A guard before the result moves exits to the completion
     * in the interpreter (_PyJIT_SNAP_COMPLETE) */
    int completing;
    _PyJitRef complete_value;
    int complete_slot;
    /* Pre-guard witness for residual entry into ^Native (1 + call.PythonTarget
     * Bool guarded false before entering target.block, or 0 if unset). */
    uint32_t residual_native_witness_plus1;
    int started;            // the word before was an inlined callee's Start word
    int cur_block, cur_op;  // the template op being expanded
    /* The out slot of the op being expanded (_PyJitOpInfo.out_size),
     * where its copy writes a case's second payload word */
    _PyJitRef out_slot;
    int ncases;             // the case trail's entries used
} word_state;

/* The innermost activation of the trace's frames.  The frame model keeps it
 * current; every other module only reads it. */
typedef struct {
    int depth;              // its level: 0 is the root's
    _PyJitRef frame;
    PyCodeObject *code;
    const _PyIRWord *words;
    int nslots;
} activation;

/* The calls a compilation runs residually though it could inline them, and
 * whether a refusal may retry (reduce.c) */
typedef struct {
    int residual[MAX_RESIDUAL_RETRIES];
    int nresidual;
    int retry;
} residual_plan;

typedef struct {
    const residual_plan *plan;
    int refused_call;       // the call entered the frame of the first refusal, or -1
    /* The log's callee records, in a block that the compiled trace keeps
     * (_PyJitIR.callees): the feedback entry of a logged entry that has
     * one (_PyTraceLogEntry.callee) */
    _PyFbCall *callees;
} reduce_state;

/* What one iteration (or a side trace) does to one pre-existing frame's
 * homes (carry.c), by slot: read before written, written, the logged
 * tag at the first read (or the kind the iteration leaves), NULL at the
 * end (a temporary that is written and cleared), and the rep of the home's
 * value at the end, which selects an unboxed phi (jit.md 4.6) */
typedef struct {
    int nslots;
    uint8_t *read_first, *written, *tag, *cleared, *back_rep, *flushed_nonzero;
} carry_level;

typedef struct {
    carry_level lv[MAX_LEVELS];
    int nlevels;            // 1 for a loop, log->side_depth + 1 for a side trace
    int flushes;            // the iteration emits a trace.Flush
    uint32_t length;        // the iteration's instructions
} carry_result;

/* The loop's state (loop.c) */
typedef struct {
    int side;               // a side trace's log
    uint32_t start;         // the word the trace starts at, where its entry
                            // guards resume
    int peeling;            // the walk is the peeled iteration's
    _PyJitRef *phi;       // by slot, the loop-carried home's phi
    carry_result carry;
} loop_state;

/* What a walk of the log does where a pre-existing frame's slot has no
 * value yet, when a pre-existing inlined frame retires, at a backedge word,
 * and at an inlined callee's Start word and entry RESUME: the emission's
 * rules (loop.c) or the carry analysis's (carry.c) */
typedef struct {
    _PyJitRef (*entry_read)(compiler *c, int lev, int slot, int tag);
    void (*level_retire)(compiler *c, int lev);
    int (*backedge)(compiler *c, int last);
    int (*callee_start)(compiler *c);
} walk_rules;

struct frame_state;

struct compiler {
    _PyJitZone *zone;     // the compilation's memory, the levels' homes too
    const _PyTraceLog *log;
    _PyJitIR *ir;
    JitLocCursor loc;
    _PyTraceEmitter *em;    // the emitter (passes/fold.c) of the walk's trace
    _PyJitRef thread;
    int64_t consts[_PyJIT_TPL_NCONSTS];
    char *why;
    size_t whysize;
    const walk_rules *rules;
    uint32_t cstack_guard_ins;  // 1 + IR index of dominating trace.CStackOk, or 0
    word_state w;
    activation act;
    struct frame_state *fs;
    reduce_state rd;
    loop_state lp;
};

/* ---- Frame model ---- */

/* The frame model of a compilation with root code: 0, or -1 (no memory) */
extern int _PyTraceState_New(compiler *c, PyCodeObject *code);
/* A walk's start: the root level only, no home touched, and the root's code
 * and logical frame in the trace */
extern void _PyTraceState_Begin(compiler *c);
extern void _PyTraceState_SetRootFrame(compiler *c, _PyJitRef frame);
/* Enter any pre-existing inlined frames (1..log->side_depth) of a side trace,
 * loading their pointers from Thread.current_frame / Frame.previous */
extern int _PyTraceState_EnterSideFrames(compiler *c);
/* The value the trace has for the innermost frame's slot, or
 * _PyJIT_NO_REF */
extern _PyJitRef _PyTraceState_Home(compiler *c, int slot);
extern _PyJitRef _PyTraceState_LevelHome(compiler *c, int lev, int slot);
/* A pre-existing level's home value at the trace's entry, which its frame holds */
extern void _PyTraceState_SetEntryHome(compiler *c, int slot, _PyJitRef r);
extern void _PyTraceState_SetLevelEntryHome(compiler *c, int lev, int slot, _PyJitRef r);
extern void _PyTraceState_DirtyLevelHome(compiler *c, int lev, int slot);
/* Whether the trace has written a pre-existing level's slot */
extern int _PyTraceState_RootWritten(compiler *c, int slot);
extern int _PyTraceState_LevelWritten(compiler *c, int lev, int slot);
/* Whether a trace.Flush wrote a non-zero value to root slot during the walk */
extern int _PyTraceState_RootFlushedNonZero(compiler *c, int slot);
/* Frame-memory state lattice helpers for trace.Flush dead-store elimination */
extern void _PyTraceState_InitMemZero(compiler *c, int slot);
extern void _PyTraceState_InvalidateMemSlot(compiler *c, int slot);
extern void _PyTraceState_InvalidateRootMem(compiler *c, int keep_cleared_zero,
                                            const uint8_t *cleared,
                                            const uint8_t *flushed_nonzero);
extern int _PyTraceState_RootMemIsZero(compiler *c, int slot);
/* The trace.Flush instructions emitted so far */
extern int _PyTraceState_Flushes(compiler *c);
/* The peeled iteration's walk (on) and the loop's after it share the
 * logical frames of their enters */
extern void _PyTraceState_Peeling(compiler *c, int on);
/* The log entry of the innermost inlined call, or -1 at the root */
extern int _PyTraceState_CallEntry(compiler *c);

extern _PyJitRef _PyTraceState_ReadSlot(compiler *c, int slot, int tag);
extern void _PyTraceState_SetHome(compiler *c, int slot, _PyJitRef r);
extern _PyJitRef _PyTraceState_LoadHome(compiler *c, int slot, int tag, int owned,
                                          uint32_t word);
extern _PyJitRef _PyTraceState_LoadHomeOf(compiler *c, int lev, int slot, int tag, int owned,
                                            uint32_t word);

extern uint16_t _PyTraceState_SnapshotOf(compiler *c, _PyJitSnapKind kind, uint32_t word,
                                         int releases);
extern uint16_t _PyTraceState_Snapshot(compiler *c, _PyJitSnapKind kind, uint32_t word);
/* What a call of op, of operands args, needs before it, by its re-entry
 * class: the virtual levels' materialization rewrites args */
extern int _PyTraceState_BeforeCall(compiler *c, int op, _PyJitRef *args, int n);
/* After a row that ran Python: a guard per frame that it is not disturbed,
 * which leaves through snap */
extern int _PyTraceState_AfterPython(compiler *c, uint16_t snap);

/* Inlined calls */
extern int _PyTraceState_FrameRule(compiler *c, const _PyJitTplOp *op, _PyJitRef *args,
                                   int n, int64_t imm, _PyJitRef *r);
extern void _PyTraceState_ClearPush(compiler *c);
extern _PyJitRef _PyTraceState_PushFrame(compiler *c);
extern void _PyTraceState_PushArg(compiler *c, _PyJitRef frame, int64_t slot,
                                  _PyJitRef value);
extern void _PyTraceState_Bound(compiler *c, _PyJitRef frame);
extern void _PyTraceState_Budget(compiler *c, _PyJitRef left);
extern const _PyTraceLFrame *_PyTraceState_ReturnedLFrame(compiler *c);
extern int _PyTraceState_EnterCallee(compiler *c, _PyJitRef f, int dst, int complete);
extern int _PyTraceState_ReturnHeadGuard(compiler *c);

/* Virtual levels (state.c's part): the marker of the push in
 * progress, now virtual; the function its header takes; whether level d is
 * virtual; level d's frame and logical frame; its materialization, which
 * emits frame.Materialize and its caller's links */
extern _PyJitRef _PyTraceState_VirtualPush(compiler *c);
extern int _PyTraceState_PushFunction(compiler *c, _PyJitRef func);
extern int _PyTraceState_Virtual(compiler *c, int d);
extern _PyJitRef _PyTraceState_LevelFrame(compiler *c, int d);
extern _PyJitRef _PyTraceState_RealFrame(compiler *c);
extern PyCodeObject *_PyTraceState_LevelCode(compiler *c, int d);
extern _PyJitRef _PyTraceState_LevelFunction(compiler *c, int d);
extern int _PyTraceState_MaterializeLevel(compiler *c, int d);

/* ---- Virtual frames ---- */

/* The rules for a template op that names a virtual frame (its derivations,
 * lib/layouts.rop): 1 with *r set when one applies, 0 when none does, -1
 * on a refusal */
extern int _PyTraceVFrame_Rule(compiler *c, const _PyJitTplOp *op, _PyJitRef *args,
                               int n, int64_t imm, _PyJitRef *r);
/* Whether row op, given a virtual frame as operand arg (from 1), writes
 * only fields that the frame's materialization derives: it is dropped */
extern int _PyTraceVFrame_Derived(int op, int arg);
/* Whether the registry's vframe bit is on: levels stay virtual until an
 * escape, and return virtually; off, each materializes at its first word */
extern int _PyTraceVFrame_On(void);
/* Before a word of the innermost level other than its start and entry
 * poll, with the vframe bit off: every level materializes */
extern int _PyTraceVFrame_BeforeWord(compiler *c);
/* Every virtual level's materialization, outermost first, and the
 * innermost frame current */
extern int _PyTraceVFrame_Materialize(compiler *c);
/* Materialize virtual levels 1..depth leaving level depth-1 as
 * Thread.current_frame (for a virtual callee retiring after frame.Depart) */
extern int _PyTraceVFrame_MaterializeDeparted(compiler *c);
/* Before a call of op of operands args (_PyTraceState_BeforeCall): the
 * materialization if op escapes (class PYTHON, DRAINS or FRAME) or takes a
 * virtual frame; args then name the frames */
extern int _PyTraceVFrame_Escape(compiler *c, int op, _PyJitRef *args, int n);
/* A row of cases of operands args: the index plus 1 of the case it
 * declares for a virtual frame operand (virtual(case)), or 0, after the
 * materialization if it takes a virtual frame otherwise; -1 on a refusal */
extern int _PyTraceVFrame_Cases(compiler *c, int op, _PyJitRef *args, int n);
/* Level d's Frame.depth: its nearest real level's plus the distance */
extern _PyJitRef _PyTraceVFrame_Depth(compiler *c, int d);
/* Try to virtualize an inlined call.PushPlan (positional, keyword, positional
 * defaults, *args, and pending empty **kwargs) without allocating a real
 * frame. Returns 1 with *out_payload set to VFRAME(d), 0 to fall back to
 * call.PushPlan, -1 on error. */
extern int _PyTraceVFrame_TryPushPlan(compiler *c, const _PyJitTplOp *op,
                                      const _PyJitRef *args, int n,
                                      _PyJitRef *out_payload);

/* ---- Template walker ---- */

extern int _PyTraceExpand_From(compiler *c, int block);
extern void _PyTraceExpand_DecodeOperands(compiler *c);
extern const _PyFbHeader *_PyTraceExpand_FbEntry(compiler *c);
extern uint32_t _PyTraceExpand_WordLength(compiler *c);
extern int _PyTraceExpand_GuardWith(compiler *c, _PyJitRef cond, int want, int cont);
extern int _PyTraceExpand_KindGuard(compiler *c, _PyJitRef r, int kind, uint32_t word);
/* The close of owner r, with its snapshot at the word's continuation */
extern int _PyTraceExpand_CloseOwner(compiler *c, _PyJitRef r);
extern int _PyTraceExpand_CloseOwnerAt(compiler *c, _PyJitRef r, int cont_op);

/* Helpers shared with expand_calls.c and expand_spans.c */
extern void _PyTraceExpand_AddRoot(compiler *c, _PyJitRef r, int position);
extern int _PyTraceExpand_RootOf(compiler *c, _PyJitRef r);
extern _PyJitRef _PyTraceExpand_ArgRef(compiler *c, const _PyJitTplArg *a, uint8_t rep);
extern uint8_t _PyTraceExpand_OwnOf(compiler *c, int value, uint8_t rep, _PyJitRef *keeper);
extern int _PyTraceExpand_OpArgs(compiler *c, const _PyJitTplOp *op, _PyJitRef *args,
                                 int64_t *imm);
extern void _PyTraceExpand_Consume(compiler *c, const _PyJitTplOp *op,
                                   const _PyJitRef *args, int nargs);
extern _PyJitRef _PyTraceExpand_PromoteHomeOwner(compiler *c, int slot, _PyJitRef r);

/* Calls, continuations and row expansion (expand_calls.c) */
extern int _PyTraceExpand_SecondUnfollowed(compiler *c, int first, int n, int chosen);
extern uint16_t _PyTraceExpand_ContSnapshot(compiler *c, int start, int block, int op, int ncase,
                                            _PyJitRef payload);
extern int _PyTraceExpand_GuardFinalizersEmpty(compiler *c, uint16_t snap);

/* Residual call mode passed from reduce.c to _PyTraceExpand_ResidualOp */
typedef enum {
    _PyTRACE_RESIDUAL_DEFAULT = 0,
    _PyTRACE_RESIDUAL_PYTHON = 1,
    _PyTRACE_RESIDUAL_INIT = 2,
} _PyTraceResidualMode;

/* Span builders, inline poly attr/method and residual-op expansion (expand_spans.c) */
extern int _PyTraceExpand_SpanBuild(compiler *c);
extern int _PyTraceExpand_ResidualOp(compiler *c, int call_mode);
extern int _PyTraceExpand_ResidualForIter(compiler *c);
extern int _PyTraceExpand_EmitBuffer1DGet(compiler *c, PyTypeObject *ltp,
                                          int scalar_fmt, _PyJitRef obj_v,
                                          _PyJitRef key_v, int dst,
                                          _PyJitRef *out_res);
extern int _PyTraceExpand_EmitBuffer1DSet(compiler *c, PyTypeObject *ltp,
                                          int scalar_fmt, _PyJitRef obj_v,
                                          _PyJitRef key_v, _PyJitRef val_v);
extern int _PyTraceExpand_CanPolyAttr(compiler *c);
extern int _PyTraceExpand_PolyAttr(compiler *c);
extern int _PyTraceExpand_AfterCall(compiler *c, int row, int start, int block, int op, int ncase,
                                    _PyJitRef payload);
extern int _PyTraceExpand_Require(compiler *c, int op, const _PyJitRef *args, int n);
extern int _PyTraceExpand_GuardExactType(compiler *c, _PyJitRef v, const PyTypeObject *type);
extern int _PyTraceExpand_Witness(compiler *c, const _PyJitTplOp *op, _PyJitRef r);
extern int _PyTraceExpand_Op(compiler *c, const _PyJitTplOp *op);
extern int _PyTraceExpand_View(compiler *c, const _PyJitTplOp *op);
extern int _PyTraceExpand_FbLoad(compiler *c, const _PyJitTplOp *op);
extern int _PyTraceExpand_Recipe(compiler *c, const _PyJitTplOp *op);

/* Spans and call-operand takes (expand_spans.c) */
extern void _PyTraceExpand_BinderTookOperands(compiler *c);
extern int _PyTraceExpand_TakeRange(compiler *c, const _PyJitTplOp *op);
extern int _PyTraceExpand_TakeSpan(compiler *c, const _PyJitTplOp *op);
extern int _PyTraceExpand_RetireSpan(compiler *c, const _PyJitTplOp *op);
extern int _PyTraceExpand_CloseRetiredSpan(compiler *c);
extern int _PyTraceExpand_PublishItems(compiler *c, const _PyJitTplOp *op);
extern int _PyTraceExpand_MoveHomes(compiler *c, const _PyJitTplOp *op, int copy);
extern int _PyTraceExpand_TakeHomes(compiler *c, const _PyJitTplOp *op);
extern int _PyTraceExpand_CloseItems(compiler *c);
extern int _PyTraceExpand_SpendArgs(compiler *c, const _PyJitTplOp *op);

/* ---- Reducer ---- */

typedef enum {
    _PyTRACE_REDUCE_BLOCK = 0,
    _PyTRACE_REDUCE_SPAN_BUILD,
    _PyTRACE_REDUCE_RESIDUAL_OP,
    _PyTRACE_REDUCE_POLY_ATTR,
    _PyTRACE_REDUCE_RESIDUAL_FORITER,
} _PyTraceReduceKind;

typedef struct {
    _PyTraceReduceKind kind;
    int block;
} _PyTraceReduceTarget;

extern const _PyJitTpl *_PyTraceReduce_EntryTemplate(compiler *c,
                                                       _PyTraceReduceTarget *target);
extern int _PyTraceReduce_PrepareWord(compiler *c);
extern int _PyTraceReduce_Residual(compiler *c, _PyTraceReduceTarget target);
extern int _PyTraceReduce_CalleeStart(compiler *c);
extern void _PyTraceReduce_PlanInit(residual_plan *plan);
extern int _PyTraceReduce_Retry(residual_plan *plan, int refused_call);

/* ---- Loop and carry analysis ---- */

extern int _PyTraceLoop_Walk(compiler *c);
extern int _PyTraceCarry_Analyze(compiler *c);

/* ---- Refusals and emission ---- */

/* Refuse the compilation, with the cause in c->why (the first refusal's
 * stays), and the inlined call it happened in for the residual retry */
static inline int
refuse(compiler *c, const char *format, ...)
{
    if (c->why[0] != '\0') {
        return -1;
    }
    if (c->fs != NULL) {
        int call = _PyTraceState_CallEntry(c);
        if (call >= 0) {
            c->rd.refused_call = call;
        }
    }
    int n = 0;
    if (c->w.entry != NULL) {
        n = PyOS_snprintf(c->why, c->whysize, "entry %d (w%u py.%s): ", c->w.k,
                          (unsigned)c->w.entry->word,
                          c->w.tpl != NULL ? c->w.tpl->name : "?");
        if (n < 0 || (size_t)n >= c->whysize) {
            return -1;
        }
    }
    va_list va;
    va_start(va, format);
    PyOS_vsnprintf(c->why + n, c->whysize - n, format, va);
    va_end(va);
    return -1;
}

static inline void
sync_loc(compiler *c)
{
    if (c->ir != NULL && _PyJitIR_LocTab(c->ir) != NULL) {
        _PyJitIR_SetCurLoc(c->ir, _PyJitLoc_Id(&c->loc));
    }
}

static inline int
failed(compiler *c)
{
    if (_PyJitIR_Error(c->ir) && c->why[0] == '\0') {
        (void)refuse(c, "the trace could not be built (memory or length)");
    }
    return c->why[0] != '\0';
}

static inline _PyJitRef
emit(compiler *c, int op, uint8_t rep, uint8_t own, _PyJitRef keeper,
     uint16_t snap, uint16_t field, int64_t imm, const _PyJitRef *args, int nargs)
{
    if (failed(c)) {
        _PyJitIR_SetError(c->ir);
        return _PyJIT_NO_REF;
    }
    if (is_vframe(keeper)) {
        (void)refuse(c, "%s takes a virtual frame", _PyJit_Ops[op].name);
        _PyJitIR_SetError(c->ir);
        return _PyJIT_NO_REF;
    }
    for (int i = 0; i < nargs; i++) {
        if (is_vframe(args[i])) {
            (void)refuse(c, "%s takes a virtual frame", _PyJit_Ops[op].name);
            _PyJitIR_SetError(c->ir);
            return _PyJIT_NO_REF;
        }
    }
    _PyJitIns proto = {
        .op = (uint16_t)op, .rep = rep, .own = own, .nargs = (uint8_t)nargs,
        .snap = snap, .keeper = keeper, .field = field, .imm = imm};
    /* The emitter's rules may make it an earlier value, or drop a guard */
    _PyJitRef r = _PyTraceEmit(c->em, &proto, args);
    if (r == _PyJIT_NO_REF) {
        _PyJitIR_SetError(c->ir);
    }
    return r;
}

/* A named op's instruction, from its builder (generated_jit_views.h), with
 * the result's rep and ownership, the value that keeps a borrow alive and
 * the snapshot of a guard */
static inline _PyJitRef
emit_node(compiler *c, _PyJitNode n, uint8_t rep, uint8_t own, _PyJitRef keeper,
          uint16_t snap)
{
    n.ins.rep = rep;
    n.ins.own = own;
    n.ins.keeper = keeper;
    n.ins.snap = snap;
    if (failed(c)) {
        _PyJitIR_SetError(c->ir);
        return _PyJIT_NO_REF;
    }
    if (is_vframe(keeper)) {
        (void)refuse(c, "%s takes a virtual frame", _PyJit_Ops[n.ins.op].name);
        _PyJitIR_SetError(c->ir);
        return _PyJIT_NO_REF;
    }
    for (int i = 0; i < n.ins.nargs; i++) {
        if (is_vframe(n.args[i])) {
            (void)refuse(c, "%s takes a virtual frame", _PyJit_Ops[n.ins.op].name);
            _PyJitIR_SetError(c->ir);
            return _PyJIT_NO_REF;
        }
    }
    _PyJitRef r = _PyTraceEmit(c->em, &n.ins, n.args);
    if (r == _PyJIT_NO_REF) {
        _PyJitIR_SetError(c->ir);
    }
    return r;
}

/* A guard that cond holds, whose exit restores snapshot snap */
static inline void
emit_guard(compiler *c, _PyJitRef cond, uint16_t snap)
{
    emit_node(c, _PyJitB_core_Guard(cond), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, snap);
}

/* The kind of r at the trace's end (an own.Dup's result is its operand's
 * word, so a kind a guard proves of one is of both) */
static inline uint8_t
kind_of(compiler *c, _PyJitRef r)
{
    return (uint8_t)_PyJitFacts_Kind(_PyTraceEmit_Facts(c->em), r, _PyJitIR_NIns(c->ir));
}

/* The truth of Bool r at the trace's end: 1, 0, or -1 */
static inline int
truth_of(compiler *c, _PyJitRef r)
{
    return _PyJitFacts_Truth(_PyTraceEmit_Facts(c->em), r, _PyJitIR_NIns(c->ir));
}

static inline int
is_const(compiler *c, _PyJitRef r)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    return r < sp.n && sp.ins[r].op == _PyJIT_OP_core_Const;
}

static inline int64_t
const_value(compiler *c, _PyJitRef r)
{
    return _PyJitV_core_Const_of(c->ir, r).value;
}

/* A pure instruction: the earlier one that computes the same, or a new one
 * (the engine's CSE) */
static inline _PyJitRef
emit_pure(compiler *c, int op, uint8_t rep, uint8_t own, uint16_t field,
          int64_t imm, const _PyJitRef *args, int nargs)
{
    return emit(c, op, rep, own, _PyJIT_NO_REF, _PyJIT_NO_SNAP, field, imm, args,
                nargs);
}

static inline _PyJitRef
konst(compiler *c, uint8_t rep, int64_t v)
{
    if (failed(c)) {
        return _PyJIT_NO_REF;
    }
    return _PyTraceEmit_Const(c->em, rep, v);
}

static inline int
uncounted(compiler *c, _PyJitRef r)
{
    uint32_t n = _PyJitIR_NIns(c->ir);
    if (r == _PyJIT_NO_REF || r >= n) {
        return 0;
    }
    return _PyJitFacts_Uncounted(_PyTraceEmit_Facts(c->em), r, n);
}

/* The word of home value r: r, or its rep's box of it (pure, so a read of
 * the home in the same iteration shares it, and an unbox of it folds) */
static inline _PyJitRef
word_of(compiler *c, _PyJitRef r)
{
    if (r == _PyJIT_NO_REF || failed(c)) {
        return r;
    }
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    const _PyJitRepInfo *ri = _PyJitIR_RepInfo(sp.ins[r].rep);
    if (ri == NULL) {
        return r;
    }
    /* The rep's unbox of a word of its kind: that word (a home the loop
     * only reads, unboxed at the entry) */
    if (sp.ins[r].op == ri->unbox) {
        _PyJitRef w = _PyJitSpan_Operands(sp, &sp.ins[r])[0];
        if (kind_of(c, w) == ri->kind) {
            return w;
        }
    }
    return emit_pure(c, ri->box, _PyJIT_REP_NONE, _PyJIT_OWN_UNCOUNTED, 0, 0, &r, 1);
}

/* The kind of the word that home value r is or stands for (a home with no
 * value, a temporary a binder moved, is kind_of's) */
static inline uint8_t
home_kind(compiler *c, _PyJitRef r)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (r >= sp.n) {
        return kind_of(c, r);
    }
    const _PyJitRepInfo *ri = _PyJitIR_RepInfo(sp.ins[r].rep);
    return ri != NULL ? ri->kind : kind_of(c, r);
}

/* The op table's declared test facts of op (_PyJitOpInfo.tests), or NULL */
static inline const _PyJitOpInfo *
test_of(int op)
{
    return _PyJit_Ops[op].ntests ? &_PyJit_Ops[op] : NULL;
}

/* Whether a row is followed by after_call (DRAINS, PYTHON): the edges it
 * does not follow, and what comes after it in the word, leave by
 * continuations */
static inline int
python_row(int op)
{
    return _PyJitOp_MayRunPython(&_PyJit_Ops[op]);
}

static inline int
effectful(int op)
{
    if ((_PyJit_Ops[op].aspects & _PyJIT_ASPECT_RESTARTABLE) != 0) {
        /* Restartable internal-storage-only helper (e.g. capacity growth)
         * leaves observable state unchanged with no exception pending on
         * failure; the word stays cleanly restartable before its commit. */
        return 0;
    }
    return (_PyJit_Ops[op].effects &
            (_PyJIT_EFFECT_writes | _PyJIT_EFFECT_releases | _PyJIT_EFFECT_runs_python |
             _PyJIT_EFFECT_polls | _PyJIT_EFFECT_switches_frame)) != 0;
}

static inline void
pending_add(compiler *c, _PyJitRef r)
{
    if (r == _PyJIT_NO_REF || uncounted(c, r)) {
        return;
    }
    for (int i = 0; i < c->w.npending; i++) {
        if (c->w.pending[i] == r) {
            return;
        }
    }
    if (c->w.npending == MAX_PENDING) {
        (void)refuse(c, "more than %d owners in one word", MAX_PENDING);
        return;
    }
    c->w.pending[c->w.npending++] = r;
}

static inline void
pending_remove(compiler *c, _PyJitRef r)
{
    for (int i = 0; i < c->w.npending; i++) {
        if (c->w.pending[i] == r) {
            memmove(&c->w.pending[i], &c->w.pending[i + 1],
                    (c->w.npending - i - 1) * sizeof(_PyJitRef));
            c->w.npending--;
            return;
        }
    }
}

/* ---- Kinds and logged facts ---- */

static inline int
tag_kind(int tag)
{
    switch (tag) {
        case _PyTrace_TAG_INT: return _PyJIT_KIND_INT;
        case _PyTrace_TAG_FLOAT: return _PyJIT_KIND_FLOAT;
        case _PyTrace_TAG_INDEX: return _PyJIT_KIND_INDEX;
        case _PyTrace_TAG_IMMORTAL:
        case _PyTrace_TAG_OBJECT: return _PyJIT_KIND_OBJECT;
    }
    return _PyJIT_KIND_ANY;
}

/* The tag class whose guard proves an uncounted kind, or 0 */
static inline uint8_t
kind_tag(int kind)
{
    switch (kind) {
        case _PyJIT_KIND_INT: return _PyTrace_TAG_INT;
        case _PyJIT_KIND_FLOAT: return _PyTrace_TAG_FLOAT;
        case _PyJIT_KIND_INDEX: return _PyTrace_TAG_INDEX;
    }
    return 0;
}

/* The fact a kind guard establishes (lib/facts.rop), or -1 */
static inline int
kind_fact(int kind)
{
    switch (kind) {
        case _PyJIT_KIND_INT: return _PyJIT_FACT_INLINE_INT;
        case _PyJIT_KIND_FLOAT: return _PyJIT_FACT_INLINE_FLOAT;
        case _PyJIT_KIND_INDEX: return _PyJIT_FACT_TAGGED_INDEX;
        case _PyJIT_KIND_OBJECT: return _PyJIT_FACT_OBJECT;
    }
    return -1;
}

/* The facts of a logged operand: whether fact holds of it, 1 or 0, or -1
 * for a fact the log does not record (a double's NaN, a str's layout).  A
 * versioned fact is of the type at the logged version: a trace that relies
 * on one still runs the leaf that tests it, which fails once the type
 * changes */
static inline int
fact_holds(const _PyTraceFact *f, int fact, uintptr_t type)
{
    int tag = f->tag;
    int object = tag == _PyTrace_TAG_IMMORTAL || tag == _PyTrace_TAG_OBJECT;
    switch (fact) {
        case _PyJIT_FACT_INLINE_INT: return tag == _PyTrace_TAG_INT;
        case _PyJIT_FACT_INLINE_FLOAT: return tag == _PyTrace_TAG_FLOAT;
        case _PyJIT_FACT_INLINE_NUMBER:
            return tag == _PyTrace_TAG_INT || tag == _PyTrace_TAG_FLOAT;
        case _PyJIT_FACT_OBJECT: return object;
        case _PyJIT_FACT_TAGGED_INDEX: return tag == _PyTrace_TAG_INDEX;
        case _PyJIT_FACT_PRESENT:
            return tag != _PyTrace_TAG_NULL && tag != _PyTrace_TAG_ABSENT;
        case _PyJIT_FACT_EXACT_ANY_SET:
            return object && (f->type == (uintptr_t)&PySet_Type ||
                              f->type == (uintptr_t)&PyFrozenSet_Type);
        case _PyJIT_FACT_EXACT_ANY_DICT:
            return object && (f->type == (uintptr_t)&PyDict_Type ||
                              f->type == (uintptr_t)&PyFrozenDict_Type);
        case _PyJIT_FACT_EXACT:
            return object ? f->type == type
                   : tag == _PyTrace_TAG_INT ? type == (uintptr_t)&PyLong_Type
                   : tag == _PyTrace_TAG_FLOAT ? type == (uintptr_t)&PyFloat_Type
                   : 0;
    }
    if (_PyJit_Facts[fact].versioned) {
        /* A fact of the type at the logged version, which the recorder
         * decided */
        return object && ((f->versioned >> fact) & 1);
    }
    return -1;
}

/* Try to inline a shared intrinsic at a _PyJIT_TPL_CASES call site (e.g.,
 * collections.deque.append via _PyJitIntrinsic_Match + EmitDequeAppend, or
 * exact bytes/ASCII str ForIter.Indexed).
 * Returns 1 with *out_payload (and optional *out_second) set if inlined,
 * 0 to fall back, -1 on error. */
extern int _PyTraceExpand_TryInlineCallCases(compiler *c, const _PyJitTplOp *op,
                                             const _PyJitRef *args, int n,
                                             int chosen, _PyJitRef *out_payload,
                                             _PyJitRef *out_second);

#include "jit_pass_poison.h"

#endif /* !Py_JIT_TRACE_BUILD_H */
