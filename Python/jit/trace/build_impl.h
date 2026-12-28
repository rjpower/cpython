/*
 * Private concrete layout of Trace-JIT log-compiler state (struct compiler
 * and its word, activation, reduce, carry, and loop substructs) plus inline
 * emission helpers, shared exclusively by the 8 Trace-JIT log-compiler TUs:
 * trace/{loop,expand,expand_calls,expand_spans,reduce,state,carry}.c and
 * trace/passes/vframe.c.
 *
 * All other translation units see `compiler` as an incomplete opaque type
 * through trace/build.h.
 */

#ifndef Py_JIT_TRACE_BUILD_IMPL_H
#define Py_JIT_TRACE_BUILD_IMPL_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef PYJIT_ALLOW_TRACE_BUILD_IMPL
#  error "trace/build_impl.h is private to Trace-JIT log-compiler TUs"
#endif

#include "build.h"

#include <stdarg.h>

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
    /* Pre-guard witness for residual entry into ^Native (1 + emitted
     * call.ClassifyGenericTarget ref guarded on case 0 = native, or 0). */
    uint32_t residual_native_witness_plus1;
    /* Emitted IR refs of CASES template ops in this word, for by_case witnesses. */
    uint16_t case_ref_op[16];
    _PyJitRef case_ref_val[16];
    int ncase_refs;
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
struct residual_plan {
    int residual[MAX_RESIDUAL_RETRIES];
    int nresidual;
    int retry;
};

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
    _PyJitRef *phi;         // by slot, the loop-carried home's phi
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
    _PyJitZone *zone;       // the compilation's memory, the levels' homes too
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

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_TRACE_BUILD_IMPL_H */
