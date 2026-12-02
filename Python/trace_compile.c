/* Compilation of a path log into a trace (pyjit/design/jit.md §6.3).

   A closed log lists the words that one iteration of a loop ran, each with
   the arm that ran it, the word it went to, its case trail and the facts of
   the operands its guards test (Python/trace_record.c).  The compiler
   expands each word's template (Python/generated_trace_templates.h, which
   Tools/cases_generator/rop_templates.py writes from the arm's own .rop
   body) with abstract values.  An op whose operands are constants folds; a
   test whose facts the trace knows folds; every other op becomes a trace
   instruction (Include/internal/pycore_trace_ir.h).  At each case edge the
   compiler follows the edge the log took, and the edges it did not take
   become guards whose snapshot resumes before the word.

   A loop compiles in two walks of the log.  The first finds the homes that
   the iteration reads before it writes them and the homes it writes.  The
   second loads those homes and guards their logged kinds, expands the
   iteration once (the peeled iteration), gives each written home's value
   the phi's rep and kind as the backedge does, emits trace.Loop with a phi
   for each written home, expands the iteration again, and closes the loop
   at the backedge word with trace.PollGuard.  The emitter's tables carry
   across trace.Loop, so the loop's instructions that the peeled iteration
   already computed, invariantly, are not emitted again: the loop keeps only
   what varies (jit.md 6.8, LuaJIT's loop optimization).  A loop whose
   iteration is longer than _PyTRACE_PEEL_MAX_INS, or compiled without the
   peel pass, is not peeled: trace.Loop and its phis follow the loads.

   A side trace's log (jit.md 6.11) starts at its parent's exit word and
   ends where the next word is the root's header.  It compiles in the same
   two walks with no loop: the homes are loaded and their kinds guarded at
   the start (the log's entry facts are not folded: the exit drains
   finalizers after it writes the homes); the written homes are dirty from
   there on; every
   backedge in the log is a poll; and the trace ends with trace.Link, whose
   snapshot resumes before the header, where the manager links it to the
   root.

   Ownership of the loop-carried homes: the phi's entry value takes the
   home's ownership, and the frame's slot is dirty from the header on,
   exactly as the backend's dirty-home invariant states (pycore_trace_ir.h).
   Every snapshot in the loop writes each dirty home with its current value,
   so an exit taken before the iteration writes a home stores the entry
   value back, and the home keeps its one count.

   Tracing is compiled out where recording is (the free-threaded build) and
   where the baseline JIT is not supported. */

#include "Python.h"
#include "pycore_attr_recipe.h"   // template constants
#include "pycore_ceval.h"         // template constants
#include "pycore_code.h"
#include "pycore_dict.h"          // PyDictValues
#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_DrainPending()
#include "pycore_initconfig.h"    // _Py_get_xoption()
#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject()
#include "pycore_ir.h"            // _PyIR_FbEntry()
#include "pycore_object.h"
#include "pycore_pystate.h"        // _PyInterpreterState_GET()
#include "pycore_rop_bind.h"      // _PyRopBinding
#include "pycore_rop_metadata.h"  // ROP_HANDLER_*, _PyRop_Arms
#include "pycore_trace.h"
#include "pycore_trace_ir.h"
#include "pycore_trace_pass.h"     // _PyTraceFacts, the emitter, the passes
#include "pycore_value.h"

#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>

#if _Py_TRACE_RECORDING && defined(_PY_JIT_SUPPORTED)

#define _PyTRACE_TPL_TABLES   // the template tables are defined here
#include "trace_template.h"

/* ---- The templates ---------------------------------------------------- */

const char *
_PyTrace_TemplateReason(int handler, int *calls)
{
    const _PyTraceTpl *t = template_of(handler);
    *calls = t != NULL && t->calls;
    return t == NULL ? "no arm" : _PyTrace_TplStrings[t->reason];
}

/* The call arms whose callee the compiler inlines: their push is a
 * frame.Push* macro the template expands, and frame.Enter enters the
 * callee as a level of the trace */
int
_PyTrace_InlinesCall(int handler)
{
    return handler == ROP_HANDLER_Call_Exact || handler == ROP_HANDLER_Call_BoundExact ||
           handler == ROP_HANDLER_Call_PyGeneral || handler == ROP_HANDLER_CallKw_Plan ||
           handler == ROP_HANDLER_Call_Init;
}

/* An instruction's location (_PyTraceIR.locs): its log entry, the template
 * expanded there (a generic arm's candidate) and the macro instance in it */
#define LOC(k, tpl, l) \
    (((uint32_t)(k) << 21) | ((uint32_t)((tpl) - _PyTrace_Templates) << 12) | (uint32_t)(l))
#define LOC_ENTRY(loc) ((int)((loc) >> 21))
#define LOC_TEMPLATE(loc) (&_PyTrace_Templates[((loc) >> 12) & 0x1FF])
#define LOC_MACRO(loc) ((int)((loc) & 0xFFF))
/* The loop's entry and header: no log entry */
#define LOC_HEADER UINT32_MAX
static_assert(_PyTrace_MAX_ENTRIES <= 1 << 11 && _PyTRACE_TPL_NTEMPLATES <= 1 << 9,
              "a location holds an entry and a template");

/* ---- The compiler's state --------------------------------------------- */

#define MAX_ROOTS 16
/* A value of the template that is a recipe (fb.MakeRecipe): an index into
 * the word's recipes, which have no trace instruction */
#define REF_RECIPE 0xFF00

/* A frame of the trace's stack (jit.md 6.6): level 0 is the root's, a level
 * d > 0 the frame of a callee that the trace pushed.  Its logical frame
 * (ir->lframes) is what the trace records of the activation; the rest is
 * the walk's.  The compiler's frame fields (frame, code, words, nslots and
 * the home map) are the innermost level's; a caller's wait here while its
 * callee runs. */
typedef struct {
    _PyTraceRef frame;
    uint16_t lframe;
    PyCodeObject *code;
    const _PyIRWord *words;
    int nslots;
    _PyTraceRef *home;
    uint8_t *dirty;
    uint16_t *dirty_list;
    int ndirty;
    /* A caller's: whether a row that ran Python since the enter may have
     * moved its return head (a monitoring walk) */
    int python;
    int call_entry;         // the log entry of the call word
    /* The frame was bound by a row (push_plan, push_init): its slots are
     * in memory */
    int bound;
} level;

/* The calls a compilation runs residually though it could inline them:
 * after a refusal inside an inlined callee, the compilation runs again with
 * that callee's call residual (_PyTrace_CompileLog) */
#define MAX_RESIDUAL_RETRIES 4

#define MAX_LEVELS (_PyTrace_MAX_DEPTH + 1)

/* The longest iteration, in the first walk's instructions, that a loop
 * peels.  Peeling doubles a root trace's code (1.8x over the 29 kernels'
 * roots); the loop's own copy does not grow.  The largest root, nbody's
 * advance loop (3013 instructions after the passes unpeeled, 51 KB of code),
 * peels to 97 KB; the cap admits it and bounds the prefix that runs once per
 * entry at about twice that */
#define _PyTRACE_PEEL_MAX_INS 4000

typedef struct {
    _PyTraceZone *zone;     // the compilation's memory, the levels' homes too
    const _PyTraceLog *log;
    PyCodeObject *code;
    const _PyIRWord *words;
    int nslots;
    int analysis;           // the first walk, into a scratch trace
    int peeling;            // the second walk's peeled iteration
    /* The walk's enters so far, and the logical frame of each enter of the
     * peeled iteration, which the loop's same enter shares */
    uint32_t nenters;
    uint16_t *peel_lframes;
    uint32_t npeel_lframes, peel_lframes_cap;
    int side;               // a side trace's log
    uint32_t start;         // the word the trace starts at, where its entry
                            // guards resume
    _PyTraceIR *ir;
    int64_t consts[_PyTRACE_TPL_NCONSTS];
    _PyTraceEmitter *em;    // the emitter (trace_fold.c) of the walk's trace
    _PyTraceRef frame, thread;
    /* The root frame's slots: the value the trace has for each, whether it
     * is dirty or committed (HOME_*), and those the trace has written in the
     * order it first wrote them */
    _PyTraceRef *home;
    uint8_t *dirty;
    uint16_t *dirty_list;
    int ndirty;
    /* What the first walk finds, by slot: read before written, written, the
     * logged tag at the first read, NULL at the iteration's end (a temporary
     * that the iteration writes and clears); and the second walk's phis */
    uint8_t *read_first, *written, *tag, *cleared;
    /* By slot, the rep of the home's value at the iteration's end in the
     * first walk: an unboxed rep there selects the phi's (jit.md 4.6) */
    uint8_t *back_rep;
    _PyTraceRef *phi;
    int flushes;            // the first walk emitted a trace.Flush
    /* The word being expanded: its entry k, the entry of the word the
     * trace goes on at (k + 1, or the caller's word after a residual call)
     * and that word */
    int k, knext;
    uint32_t next;
    const _PyTraceLogEntry *entry;
    const _PyTraceTpl *tpl;
    uint64_t opd[_PyTRACE_TPL_MAX_OPERANDS];
    uint8_t opd_local[_PyTRACE_TPL_MAX_OPERANDS];
    _PyTraceRef val[_PyTRACE_TPL_MAX_VALUES];
    recipe_t recipes[MAX_RECIPES];
    int nrecipes;
    /* The values that are uses of a logged operand: its position */
    _PyTraceRef root_ref[MAX_ROOTS];
    uint8_t root_pos[MAX_ROOTS];
    int nroots;
    /* The owners the word holds that no home or close has taken yet */
    _PyTraceRef pending[MAX_PENDING];
    int npending;
    uint16_t wrote[MAX_PENDING];    // the slots the word writes
    int nwrote;
    /* The values that the word's PUBLISH_ITEMS (the old values of a span's
     * homes) and TAKE_HOMES (their owners) keep, in element order, which its
     * CLOSE_ITEMS closes */
    _PyTraceRef items_old[MAX_PENDING];
    int nitems_old;
    int effect;             // the word had an effect: a guard now is post-action
    int published;          // the word's homes are written (frame.Publish's point)
    int python;             // the word ran a row that runs Python (Calls into Python)
    int returned;           // the word's callee level returned: the frame is its caller
    int inlining;           // the word is a call whose callee the trace inlines
    const int *residual;    // the log entries of calls not to inline
    int nresidual;
    int refused_call;       // the call entered the frame of the first refusal, or -1
    int cur_block, cur_op;  // the template op being expanded
    /* The out slot of the op being expanded (_PyTraceOpInfo.out_size),
     * where its copy writes a case's second payload word */
    _PyTraceRef out_slot;
    int ncases;             // the case trail's entries used
    /* The trace's frames, root first; depth is the innermost's level */
    level lv[MAX_LEVELS];
    int depth;
    /* The frame that the word's push allocated (frame.Allocate) and the
     * slots it filled, which are the callee's dirty homes at the enter, or
     * that a row bound in memory (push_bound); the budget the call word's
     * recursion guard read */
    _PyTraceRef push_frame;
    int push_bound;
    uint16_t push_slot[MAX_PENDING];
    _PyTraceRef push_value[MAX_PENDING];
    int npush;
    _PyTraceRef recursion_left;
    char *why;
    size_t whysize;
} compiler;

static uint32_t word_length(compiler *c);

/* A home's state in the slot map (compiler.dirty) */
enum {
    HOME_UNTOUCHED,         // the frame's slot holds the value; no snapshot lists it
    HOME_DIRTY,             // written by the trace and not stored: exits store it
    HOME_COMMITTED,             // stored by a trace.Flush since the trace wrote it
};

static int
refuse(compiler *c, const char *format, ...)
{
    if (c->why[0] != '\0') {
        return -1;
    }
    if (c->depth > 0) {
        c->refused_call = c->lv[c->depth - 1].call_entry;
    }
    int n = 0;
    if (c->entry != NULL) {
        n = PyOS_snprintf(c->why, c->whysize, "entry %d (w%u py.%s): ", c->k,
                          (unsigned)c->entry->word,
                          c->tpl != NULL ? c->tpl->name : "?");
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

static int
failed(compiler *c)
{
    if (c->ir->error && c->why[0] == '\0') {
        (void)refuse(c, "the trace could not be built (memory or length)");
    }
    return c->why[0] != '\0';
}

/* ---- Emission, folding and CSE ---------------------------------------- */

static _PyTraceRef
emit(compiler *c, int op, uint8_t rep, uint8_t own, _PyTraceRef keeper,
     uint16_t snap, uint16_t field, int64_t imm, const _PyTraceRef *args, int nargs)
{
    if (failed(c)) {
        c->ir->error = 1;
        return _PyTRACE_NO_REF;
    }
    _PyTraceIns proto = {
        .op = (uint16_t)op, .rep = rep, .own = own, .nargs = (uint8_t)nargs,
        .snap = snap, .keeper = keeper, .field = field, .imm = imm};
    /* The emitter's rules may make it an earlier value, or drop a guard */
    _PyTraceRef r = _PyTraceEmit(c->em, &proto, args);
    if (r == _PyTRACE_NO_REF) {
        c->ir->error = 1;
    }
    return r;
}

/* A named op's instruction, from its builder (pycore_trace_views.h), with
 * the result's rep and ownership, the value that keeps a borrow alive and
 * the snapshot of a guard */
static _PyTraceRef
emit_node(compiler *c, _PyTraceNode n, uint8_t rep, uint8_t own, _PyTraceRef keeper,
          uint16_t snap)
{
    n.ins.rep = rep;
    n.ins.own = own;
    n.ins.keeper = keeper;
    n.ins.snap = snap;
    if (failed(c)) {
        c->ir->error = 1;
        return _PyTRACE_NO_REF;
    }
    _PyTraceRef r = _PyTraceEmit(c->em, &n.ins, n.args);
    if (r == _PyTRACE_NO_REF) {
        c->ir->error = 1;
    }
    return r;
}

/* A guard that cond holds, whose exit restores snapshot snap */
static void
emit_guard(compiler *c, _PyTraceRef cond, uint16_t snap)
{
    emit_node(c, _PyTraceB_trace_Guard(cond), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, snap);
}

/* The kind of r at the trace's end (an own.Dup's result is its operand's
 * word, so a kind a guard proves of one is of both) */
static uint8_t
kind_of(compiler *c, _PyTraceRef r)
{
    return (uint8_t)_PyTraceFacts_Kind(_PyTraceEmit_Facts(c->em), r, c->ir->nins);
}

/* The truth of Bool r at the trace's end: 1, 0, or -1 */
static int
truth_of(compiler *c, _PyTraceRef r)
{
    return _PyTraceFacts_Truth(_PyTraceEmit_Facts(c->em), r, c->ir->nins);
}

static int
is_const(compiler *c, _PyTraceRef r)
{
    return r < c->ir->nins && c->ir->ins[r].op == _PyTRACE_OP_trace_Const;
}

static int64_t
const_value(compiler *c, _PyTraceRef r)
{
    return _PyTraceV_trace_Const_of(c->ir, r).value;
}

/* A pure instruction: the earlier one that computes the same, or a new one
 * (the engine's CSE) */
static _PyTraceRef
emit_pure(compiler *c, int op, uint8_t rep, uint8_t own, uint16_t field,
          int64_t imm, const _PyTraceRef *args, int nargs)
{
    return emit(c, op, rep, own, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP, field, imm, args,
                nargs);
}

static _PyTraceRef
konst(compiler *c, uint8_t rep, int64_t v)
{
    if (failed(c)) {
        return _PyTRACE_NO_REF;
    }
    return _PyTraceEmit_Const(c->em, rep, v);
}

static int
uncounted(compiler *c, _PyTraceRef r)
{
    return _PyTraceFacts_Uncounted(_PyTraceEmit_Facts(c->em), r, c->ir->nins);
}

/* The word of home value r: r, or its rep's box of it (pure, so a read of
 * the home in the same iteration shares it, and an unbox of it folds) */
static _PyTraceRef
word_of(compiler *c, _PyTraceRef r)
{
    if (r == _PyTRACE_NO_REF || failed(c)) {
        return r;
    }
    const _PyTraceRepInfo *ri = _PyTraceIR_RepInfo(c->ir->ins[r].rep);
    if (ri == NULL) {
        return r;
    }
    /* The rep's unbox of a word of its kind: that word (a home the loop
     * only reads, unboxed at the entry) */
    if (c->ir->ins[r].op == ri->unbox) {
        _PyTraceRef w = _PyTraceIR_Operands(c->ir, &c->ir->ins[r])[0];
        if (kind_of(c, w) == ri->kind) {
            return w;
        }
    }
    return emit_pure(c, ri->box, _PyTRACE_REP_NONE, _PyTRACE_OWN_UNCOUNTED, 0, 0, &r, 1);
}

/* The kind of the word that home value r is or stands for (a home with no
 * value, a temporary a binder moved, is kind_of's) */
static uint8_t
home_kind(compiler *c, _PyTraceRef r)
{
    if (r >= c->ir->nins) {
        return kind_of(c, r);
    }
    const _PyTraceRepInfo *ri = _PyTraceIR_RepInfo(c->ir->ins[r].rep);
    return ri != NULL ? ri->kind : kind_of(c, r);
}

/* The op table's declared test facts of op (_PyTraceOpInfo.tests), or NULL */
static const _PyTraceOpInfo *
test_of(int op)
{
    return _PyTrace_Ops[op].ntests ? &_PyTrace_Ops[op] : NULL;
}

/* ---- Snapshots and guards --------------------------------------------- */

static void
pending_add(compiler *c, _PyTraceRef r)
{
    if (r == _PyTRACE_NO_REF || uncounted(c, r)) {
        return;
    }
    for (int i = 0; i < c->npending; i++) {
        if (c->pending[i] == r) {
            return;
        }
    }
    if (c->npending == MAX_PENDING) {
        (void)refuse(c, "more than %d owners in one word", MAX_PENDING);
        return;
    }
    c->pending[c->npending++] = r;
}

static void
pending_remove(compiler *c, _PyTraceRef r)
{
    for (int i = 0; i < c->npending; i++) {
        if (c->pending[i] == r) {
            memmove(&c->pending[i], &c->pending[i + 1],
                    (c->npending - i - 1) * sizeof(_PyTraceRef));
            c->npending--;
            return;
        }
    }
}

/* Write home slot.  The home map holds a value of any rep (jit.md 4.6): a
 * word that a box made is held as the unboxed value it boxes, which a
 * snapshot restores by its rep's action and a read boxes again */
static void
set_home(compiler *c, int slot, _PyTraceRef r)
{
    _PyTraceRef u = _PyTraceIR_Unboxed(c->ir, r);
    if (u != _PyTRACE_NO_REF) {
        r = u;
    }
    c->home[slot] = r;
    if (c->nwrote < MAX_PENDING) {
        c->wrote[c->nwrote++] = (uint16_t)slot;
    }
    if (c->dirty[slot] == HOME_UNTOUCHED) {
        c->dirty_list[c->ndirty++] = (uint16_t)slot;
    }
    c->dirty[slot] = HOME_DIRTY;
    if (c->analysis && c->depth == 0) {
        c->written[slot] = 1;
    }
}

/* The innermost level's frame fields, saved in its level, and restored */
static void
save_level(compiler *c)
{
    level *l = &c->lv[c->depth];
    l->frame = c->frame;
    l->code = c->code;
    l->words = c->words;
    l->nslots = c->nslots;
    l->home = c->home;
    l->dirty = c->dirty;
    l->dirty_list = c->dirty_list;
    l->ndirty = c->ndirty;
}

static void
load_level(compiler *c)
{
    const level *l = &c->lv[c->depth];
    c->frame = l->frame;
    c->code = l->code;
    c->words = l->words;
    c->nslots = l->nslots;
    c->home = l->home;
    c->dirty = l->dirty;
    c->dirty_list = l->dirty_list;
    c->ndirty = l->ndirty;
}

/* Whether a flush of kind window (_PyTraceFlushKind) stores the dirty home
 * of frame d's slot, as _PyTraceIR_FlushStores() decides from its snapshot */
static int
flush_stores(compiler *c, int window, int d, int slot)
{
    switch (window) {
        case _PyTRACE_FLUSH_ALL:
            return 1;
        case _PyTRACE_FLUSH_FRAME:
            return d == c->depth;
    }
    return d == c->depth && _PyTraceIR_InCallWindow(&c->words[c->entry->word], slot);
}

/* A snapshot of the frame as the trace has it: every home of the root frame
 * that the trace has written, with its value (a committed one marked so), and,
 * with releases, the owners to close after them */
static uint16_t
snapshot_of(compiler *c, _PyTraceSnapKind kind, uint32_t word, int releases)
{
    _PyTraceHome homes[256];
    _PyTraceSnapFrame frames[MAX_LEVELS];
    int nhomes = 0;
    save_level(c);
    for (int d = 0; d <= c->depth; d++) {
        const level *l = &c->lv[d];
        /* A caller waits at its callee's call word */
        frames[d] = (_PyTraceSnapFrame){
            l->frame, l->lframe,
            d < c->depth ? c->ir->lframes[c->lv[d + 1].lframe].call_word : word};
        if (nhomes + l->ndirty > (int)Py_ARRAY_LENGTH(homes)) {
            (void)refuse(c, "more than %d dirty homes", (int)Py_ARRAY_LENGTH(homes));
            return _PyTRACE_NO_SNAP;
        }
        for (int i = 0; i < l->ndirty; i++) {
            int slot = l->dirty_list[i];
            uint8_t restore = l->dirty[slot] == HOME_COMMITTED
                              ? _PyTRACE_RESTORE_KEEP
                              : _PyTraceIR_RestoreOf(c->ir, l->home[slot]);
            homes[nhomes++] = (_PyTraceHome){(uint16_t)slot, (uint8_t)d, restore,
                                             l->home[slot]};
        }
    }
    return _PyTraceIR_Snapshot(c->ir, kind, word, 0, frames, (uint32_t)(c->depth + 1), homes,
                               (uint32_t)nhomes, c->pending,
                               releases ? (uint32_t)c->npending : 0);
}

static uint16_t
snapshot(compiler *c, _PyTraceSnapKind kind, uint32_t word)
{
    return snapshot_of(c, kind, word, 1);
}

static uint16_t cont_snapshot(compiler *c, int start, int block, int op, int ncase,
                              _PyTraceRef payload);

static const _PyTraceFact *logged_fact_of(compiler *c, _PyTraceRef r);
static int tag_kind(int tag);
static int kind_guard(compiler *c, _PyTraceRef r, int kind, uint32_t word);

/* The fact a kind guard establishes (lib/facts.rop), or -1 */
static int
kind_fact(int kind)
{
    switch (kind) {
        case _PyTRACE_KIND_INT: return _PyTRACE_FACT_INLINE_INT;
        case _PyTRACE_KIND_FLOAT: return _PyTRACE_FACT_INLINE_FLOAT;
        case _PyTRACE_KIND_INDEX: return _PyTRACE_FACT_TAGGED_INDEX;
        case _PyTRACE_KIND_OBJECT: return _PyTRACE_FACT_OBJECT;
    }
    return -1;
}

/* Per-operand admission (jit.md 6.8): a test row with sufficient(...) sets,
 * one of which the logged operands satisfy, is admitted by a kind guard per
 * operand, its logged tag's, whose fact implies (lib/facts.rop) what the set
 * requires of it and is one the sets name for that operand.  An operand
 * whose facts the trace knows gets none.  The set then holds by facts, so
 * the guard rule drops the joint guard, and the row's joint test is dead:
 * val.FloatOperands of two inline floats becomes two float guards, or one
 * when the other operand is a known float.  An inline int, which no set
 * names, keeps the joint test, which admits an int or a float there.  Of
 * the sets the log satisfies, the one that needs the fewest guards.  Before
 * the word's effects only, as require() admits.  0, or -1 */
static int
admit_operands(compiler *c, _PyTraceRef cond)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[c->ir->ins[cond].op];
    int nargs = c->ir->ins[cond].nargs;
    if (info->nsufficient == 0 || c->effect || nargs > _PyTRACE_MAX_ARGS) {
        return 0;
    }
    /* Emission may move the operand pool */
    _PyTraceRef args[_PyTRACE_MAX_ARGS];
    memcpy(args, _PyTraceIR_Operands(c->ir, &c->ir->ins[cond]), nargs * sizeof(args[0]));
    const _PyTraceFacts *facts = _PyTraceEmit_Facts(c->em);
    uint32_t at = c->ir->nins;
    int best_guards = nargs + 1;
    int need[_PyTRACE_MAX_ARGS] = {0};
    uint32_t named[_PyTRACE_MAX_ARGS] = {0};
    for (int i = 0; i < info->nsufficient; i++) {
        if (info->sufficient[i].arg < nargs) {
            named[info->sufficient[i].arg] |= info->sufficient[i].facts;
        }
    }
    for (int i = 0; i < info->nsufficient;) {
        int set = info->sufficient[i].set, ok = 1, guards = 0;
        int set_need[_PyTRACE_MAX_ARGS] = {0};
        for (; i < info->nsufficient && info->sufficient[i].set == set; i++) {
            int arg = info->sufficient[i].arg;
            for (int b = 0; ok && arg < nargs && b < _PyTRACE_FACT_COUNT; b++) {
                if (!(info->sufficient[i].facts & _PyTRACE_FACT_BIT(b)) ||
                    _PyTraceFacts_Decide(facts, b, NULL, args[arg], at) == 1) {
                    continue;
                }
                const _PyTraceFact *f = logged_fact_of(c, args[arg]);
                int fact = kind_fact(f == NULL ? _PyTRACE_KIND_ANY : tag_kind(f->tag));
                if (fact < 0 || !(named[arg] & _PyTRACE_FACT_BIT(fact)) ||
                    !(_PyTrace_Facts[fact].implies & _PyTRACE_FACT_BIT(b))) {
                    ok = 0;
                    break;
                }
                guards += set_need[arg] == 0;
                set_need[arg] = tag_kind(f->tag);
            }
        }
        if (ok && guards < best_guards) {
            best_guards = guards;
            memcpy(need, set_need, sizeof(need));
        }
    }
    for (int a = 0; best_guards <= nargs && a < nargs; a++) {
        if (need[a] != 0 && kind_guard(c, args[a], need[a], c->entry->word) < 0) {
            return -1;
        }
    }
    return 0;
}

/* Guard that Bool cond is want; the guard resumes before the word, or with
   cont inside it, from the template op being expanded */
static int
guard_with(compiler *c, _PyTraceRef cond, int want, int cont)
{
    if (is_const(c, cond)) {
        if ((const_value(c, cond) != 0) != want) {
            return refuse(c, "the logged path fails a test that folds");
        }
        return 0;
    }
    int truth = truth_of(c, cond);
    if (truth >= 0 && truth != want) {
        return refuse(c, "the logged path fails a test the trace has passed");
    }
    /* The guard rule's elision, before the guard's snapshot */
    if (_PyTraceEmit_GuardKnown(c->em, cond) == want) {
        if (_PyTraceIR_Elide(c->ir, cond, want) < 0) {
            return refuse(c, "no memory");
        }
        return 0;
    }
    if (want && !cont && admit_operands(c, cond) < 0) {
        return -1;
    }
    /* After an inlined return has delivered, the word's one test is the
     * finalizer queue's (Return.Empty's frame.FinalizersPending), whose cold
     * edge drains and ends the return: an exit at the caller's next word,
     * which drains after it writes the homes, does both */
    int delivered = c->returned && c->published;
    if (c->effect && !cont && !delivered) {
        return refuse(c, "a guard after the word's effects needs an out-of-line path");
    }
    _PyTraceRef test = cond;
    if (!want && c->ir->ins[cond].op == _PyTRACE_OP_arith_Ne) {
        /* The inverse compare, which the backend fuses with the guard */
        _PyTraceV_arith_Ne ne = _PyTraceV_arith_Ne_of(c->ir, cond);
        test = emit_node(c, _PyTraceB_arith_Eq(ne.a, ne.b), _PyTRACE_REP_NONE, 0,
                         _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    }
    else if (!want) {
        _PyTraceRef zero = konst(c, _PyTRACE_REP_BOOL, 0);
        test = emit_node(c, _PyTraceB_arith_Eq(cond, zero), _PyTRACE_REP_NONE, 0,
                         _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    }
    uint16_t snap = cont ? cont_snapshot(c, _PyTRACE_CONT_AT, c->cur_block, c->cur_op, -1,
                                         _PyTRACE_NO_REF)
                    : delivered ? snapshot(c, _PyTRACE_SNAP_AT, c->next)
                    : snapshot(c, _PyTRACE_SNAP_BEFORE, c->entry->word);
    if (failed(c)) {
        return -1;
    }
    /* The guard establishes cond's truth, and its tests' facts */
    emit_guard(c, test, snap);
    return failed(c) ? -1 : 0;
}

/* A guard of the word's tests: after a row that ran Python, its exit runs
   the template from the op that tests */
static int
guard(compiler *c, _PyTraceRef cond, int want)
{
    return guard_with(c, cond, want, c->python && c->effect);
}

/* ---- Homes ------------------------------------------------------------ */

static int
tag_kind(int tag)
{
    switch (tag) {
        case _PyTrace_TAG_INT: return _PyTRACE_KIND_INT;
        case _PyTrace_TAG_FLOAT: return _PyTRACE_KIND_FLOAT;
        case _PyTrace_TAG_INDEX: return _PyTRACE_KIND_INDEX;
        case _PyTrace_TAG_IMMORTAL:
        case _PyTrace_TAG_OBJECT: return _PyTRACE_KIND_OBJECT;
    }
    return _PyTRACE_KIND_ANY;
}

/* The tag class whose guard proves an uncounted kind, or 0 */
static uint8_t
kind_tag(int kind)
{
    switch (kind) {
        case _PyTRACE_KIND_INT: return _PyTrace_TAG_INT;
        case _PyTRACE_KIND_FLOAT: return _PyTrace_TAG_FLOAT;
        case _PyTRACE_KIND_INDEX: return _PyTrace_TAG_INDEX;
    }
    return 0;
}

/* The kind guard of a value: the test row whose facts are that kind */
static int
kind_guard(compiler *c, _PyTraceRef r, int kind, uint32_t word)
{
    int op, nargs;
    switch (kind) {
        case _PyTRACE_KIND_INT:
            op = _PyTRACE_TPL_GUARD_INT;
            nargs = _PyTRACE_TPL_GUARD_INT_ARGS;
            break;
        case _PyTRACE_KIND_FLOAT:
            op = _PyTRACE_TPL_GUARD_FLOAT;
            nargs = _PyTRACE_TPL_GUARD_FLOAT_ARGS;
            break;
        case _PyTRACE_KIND_INDEX:
            op = _PyTRACE_TPL_GUARD_INDEX;
            nargs = _PyTRACE_TPL_GUARD_INDEX_ARGS;
            break;
        case _PyTRACE_KIND_OBJECT:
            op = _PyTRACE_TPL_GUARD_OBJECT;
            nargs = _PyTRACE_TPL_GUARD_OBJECT_ARGS;
            break;
        default:
            return 0;
    }
    if (nargs == 0) {
        return 0;
    }
    _PyTraceRef args[2] = {r, r};
    if (kind == _PyTRACE_KIND_OBJECT) {
        /* val.IsObject tests a B, which is never NULL, but a home may be
         * (an unbound local): the word is guarded present first, so the
         * guarded word is an object as lib/facts.rop states the fact */
        _PyTraceRef present = emit_pure(c, _PyTRACE_OP_val_Present, _PyTRACE_REP_NONE, 0, 0,
                                        0, args, 1);
        uint16_t snap = snapshot(c, _PyTRACE_SNAP_BEFORE, word);
        if (failed(c)) {
            return -1;
        }
        emit_guard(c, present, snap);
        if (failed(c)) {
            return -1;
        }
    }
    _PyTraceRef cond = emit_pure(c, op, _PyTRACE_REP_NONE, 0, 0, 0, args, nargs);
    uint16_t snap = snapshot(c, _PyTRACE_SNAP_BEFORE, word);
    if (failed(c)) {
        return -1;
    }
    emit_guard(c, cond, snap);
    return failed(c) ? -1 : 0;
}

/* Load slot's value from the frame and guard the kind of its logged tag.
 * owned: the trace takes the slot's count (a home the loop writes). */
static _PyTraceRef
load_home(compiler *c, int slot, int tag, int owned, uint32_t word)
{
    _PyTraceRef r = emit_node(c, _PyTraceB_obj_LoadField(c->frame, _PyTRACE_NO_REF,
                                                         _PyTRACE_FIELD_Frame_slots, slot),
                              _PyTRACE_REP_WORD,
                              owned ? _PyTRACE_OWN_OWNED : _PyTRACE_OWN_BORROWED,
                              owned ? _PyTRACE_NO_REF : c->frame, _PyTRACE_NO_SNAP);
    if (failed(c)) {
        return _PyTRACE_NO_REF;
    }
    /* A side trace guards its homes too: its parent's facts at the exit
     * (the log's entry facts) do not hold at its start, since the exit
     * drains finalizers, which may rebind a home, after it writes them */
    int kind = tag_kind(tag);
    if (c->depth > 0 && c->effect) {
        /* A callee's slot read after the word's effects: a guard there
         * would resume before them */
        kind = _PyTRACE_KIND_ANY;
    }
    if (kind_guard(c, r, kind, word) < 0) {
        return _PyTRACE_NO_REF;
    }
    /* No snapshot holds the value before its guard: the guard's facts hold
     * wherever the value is used, so an inline value owns no count */
    if (kind != _PyTRACE_KIND_ANY) {
        if (kind != _PyTRACE_KIND_OBJECT) {
            c->ir->ins[r].own = _PyTRACE_OWN_UNCOUNTED;
            c->ir->ins[r].keeper = _PyTRACE_NO_REF;
        }
    }
    return r;
}

/* The logged tag of the operand at position, or 0 */
static int
logged_tag(compiler *c, int position)
{
    for (int i = 0; i < c->entry->nfacts; i++) {
        if (c->entry->facts[i].operand == position) {
            return c->entry->facts[i].tag;
        }
    }
    return 0;
}

static const _PyTraceFact *
logged_fact_of(compiler *c, _PyTraceRef r)
{
    for (int i = 0; i < c->nroots; i++) {
        if (c->root_ref[i] != r) {
            continue;
        }
        for (int j = 0; j < c->entry->nfacts; j++) {
            if (c->entry->facts[j].operand == c->root_pos[i]) {
                return &c->entry->facts[j];
            }
        }
    }
    return NULL;
}

static void
add_root(compiler *c, _PyTraceRef r, int position)
{
    if (c->nroots < MAX_ROOTS) {
        c->root_ref[c->nroots] = r;
        c->root_pos[c->nroots++] = (uint8_t)position;
    }
}

static int
root_of(compiler *c, _PyTraceRef r)
{
    for (int i = 0; i < c->nroots; i++) {
        if (c->root_ref[i] == r) {
            return c->root_pos[i];
        }
    }
    return -1;
}

/* The slots a binder (push_plan, push_init) fills: the parameters, in order
 * (positional, keyword-only, *args, **kwargs).  Every other slot of the
 * frame it pushes is NULL, as in a frame that frame.Allocate places.  The
 * __init__ shim's two slots hold the instance and, later, the result */
static int
bound_slots(PyCodeObject *code)
{
    if (code == (PyCodeObject *)&_Py_InitCleanup) {
        return code->co_nlocalsplus;
    }
    return code->co_argcount + code->co_kwonlyargcount +
           ((code->co_flags & CO_VARARGS) != 0) + ((code->co_flags & CO_VARKEYWORDS) != 0);
}

/* The value of home slot.  tag: the tag class its read logged, or 0 */
static _PyTraceRef
read_slot(compiler *c, int slot, int tag)
{
    if (slot >= c->nslots) {
        (void)refuse(c, "slot %d is not a slot of the frame", slot);
        return _PyTRACE_NO_REF;
    }
    if (c->home[slot] == _PyTRACE_NO_REF && c->depth > 0) {
        /* A callee's slot that the trace has not written or pushed: a
         * constant that frame_exec_init copied from the code's image (an
         * inline scalar or an immortal object), a free variable it copied
         * or an argument a binder placed, read from the frame and borrowed
         * from it, or NULL: the arena's slots are NULL when frame.Allocate
         * places a frame */
        const _PyCodeExec *exec = c->code->_co_exec;
        if (slot >= exec->const_first && slot < exec->const_first + exec->nconst) {
            PyValueBorrow v = exec->const_image[slot - exec->const_first];
            c->home[slot] = emit_node(c, _PyTraceB_trace_Const((int64_t)v.bits),
                                      _PyTRACE_REP_WORD, _PyTRACE_OWN_UNCOUNTED,
                                      _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        }
        else if ((c->lv[c->depth].bound && slot < bound_slots(c->code)) ||
                 (slot < c->code->co_nlocalsplus &&
                  (_PyLocals_GetKind(c->code->co_localspluskinds, slot) & CO_FAST_FREE))) {
            c->home[slot] = load_home(c, slot, tag, 0, c->entry->word);
        }
        else {
            c->home[slot] = konst(c, _PyTRACE_REP_WORD, 0);
        }
        return word_of(c, c->home[slot]);
    }
    if (c->home[slot] == _PyTRACE_NO_REF) {
        if (!c->analysis) {
            (void)refuse(c, "slot %d was not loaded before the loop", slot);
            return _PyTRACE_NO_REF;
        }
        /* The first walk loads a home where the iteration first reads it,
           as an owner: which homes the second walk carries in owned phis
           is what this walk finds out */
        if (!c->written[slot]) {
            c->read_first[slot] = 1;
            if (c->tag[slot] == 0) {
                c->tag[slot] = (uint8_t)tag;
            }
        }
        c->home[slot] = load_home(c, slot, c->tag[slot], 1, c->start);
    }
    return word_of(c, c->home[slot]);
}

/* The value of the home that operand i names */
static _PyTraceRef
read_home(compiler *c, int i)
{
    const _PyTraceTplOperand *o = TPL_OPERAND(c->tpl, i);
    /* A fact is of an operand's first home: a group's later parts have no
       logged tag */
    return read_slot(c, (int)c->opd[i], o->part == 0 ? logged_tag(c, o->position) : 0);
}

/* ---- Operands --------------------------------------------------------- */

static void
decode_operands(compiler *c)
{
    const _PyIRWord *w = &c->words[c->entry->word];
    for (int i = 0; i < c->tpl->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(c->tpl, i);
        uint64_t v = field_bits(w, o->offset, o->bits);
        switch (o->kind) {
            case _PyTRACE_TPLOPD_HOME:
                c->opd[i] = v + o->part;
                c->opd_local[i] = o->local == 1 ||
                                  (o->local == 0 && ((w[0] >> o->flag) & 1));
                break;
            case _PyTRACE_TPLOPD_TARGET: {
                int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, (int64_t)(v << (64 - o->bits)),
                                                      64 - o->bits);
                c->opd[i] = (uint64_t)((int64_t)c->entry->word + 1 + d);
                break;
            }
            case _PyTRACE_TPLOPD_CALL_HOME:
                /* An element of a refined call list: borrowed only */
                c->opd[i] = (uint64_t)_PyIR_CallOperand(w, _PyIR_CallHasSelf(w[0]) + (int)o->offset - 1);
                c->opd_local[i] = 0;
                break;
            default:
                c->opd[i] = v;
        }
    }
}

static int
operand_of_kind(compiler *c, int kind)
{
    for (int i = 0; i < c->tpl->noperands; i++) {
        if (TPL_OPERAND(c->tpl, i)->kind == kind) {
            return i;
        }
    }
    return -1;
}

static const _PyFbHeader *
fb_entry(compiler *c)
{
    int i = operand_of_kind(c, _PyTRACE_TPLOPD_FB);
    return i < 0 ? NULL : _PyIR_FbEntry(c->words, (uint32_t)c->opd[i]);
}

/* A template operand as a trace value of rep */
static _PyTraceRef
arg_ref(compiler *c, const _PyTraceTplArg *a, uint8_t rep)
{
    switch (a->kind) {
        case _PyTRACE_TPLARG_VALUE: {
            _PyTraceRef r = c->val[a->index];
            if (r == _PyTRACE_NO_REF || r >= REF_RECIPE) {
                (void)refuse(c, "value %u is not a trace value", a->index);
                return _PyTRACE_NO_REF;
            }
            return r;
        }
        case _PyTRACE_TPLARG_CONST:
            return konst(c, rep, c->consts[a->index]);
        case _PyTRACE_TPLARG_IMM:
            return konst(c, rep, (int64_t)c->opd[a->index]);
        case _PyTRACE_TPLARG_TARGET:
            return konst(c, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&c->words[c->opd[a->index]]);
        case _PyTRACE_TPLARG_FB:
            return konst(c, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)fb_entry(c));
        case _PyTRACE_TPLARG_THREAD:
            return c->thread;
        case _PyTRACE_TPLARG_FRAME:
            return c->frame;
        case _PyTRACE_TPLARG_SITE:
            return konst(c, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&c->words[c->entry->word]);
        case _PyTRACE_TPLARG_NEXT:
            return konst(c, _PyTRACE_REP_PTR,
                         (int64_t)(uintptr_t)&c->words[c->entry->word + word_length(c)]);
        case _PyTRACE_TPLARG_HOME: {
            /* The callable's home of a binder that spends it (push_plan's
             * Src), which reads the frame: the flush before the row
             * stores the home there.  Only a failed call's path, which a
             * trace leaves by a continuation, closes other homes by
             * address */
            if (!c->inlining) {
                (void)refuse(c, "a retiring leaf's home");
                return _PyTRACE_NO_REF;
            }
            _PyTraceRef base = emit_node(
                c, _PyTraceB_obj_LoadField(c->frame, _PyTRACE_NO_REF, _PyTRACE_FIELD_Frame_slots, -1),
                _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
            return emit_node(
                c, _PyTraceB_obj_AddressAt(base, konst(c, _PyTRACE_REP_I64,
                                                       (int64_t)(c->opd[a->index] * sizeof(PyValue)))),
                _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        }
        case _PyTRACE_TPLARG_NULL:
            return konst(c, _PyTRACE_REP_WORD, 0);
        case _PyTRACE_TPLARG_NAME:
            /* The code keeps its names while the trace runs it */
            return konst(c, _PyTRACE_REP_PTR,
                         (int64_t)(uintptr_t)_PyTrace_NameAt(c->code, c->opd[a->index]));
    }
    (void)refuse(c, "an operand of kind %u", a->kind);
    return _PyTRACE_NO_REF;
}

/* The ownership of a template value defined by a row: an owner, a word
 * that owns no count (its row ensures an inline kind), or a borrow */
static uint8_t
own_of(compiler *c, int value, uint8_t rep, _PyTraceRef *keeper)
{
    *keeper = _PyTRACE_NO_REF;
    if (rep != _PyTRACE_REP_WORD) {
        return _PyTRACE_OWN_NONE;
    }
    uint16_t v = value == _PyTRACE_TPL_NO_VALUE ? 0 : TPL_VALUE(c->tpl, value);
    int kind = _PyTRACE_TPLV_KIND(v);
    if (kind == _PyTRACE_KIND_INT || kind == _PyTRACE_KIND_FLOAT ||
        kind == _PyTRACE_KIND_INDEX) {
        return _PyTRACE_OWN_UNCOUNTED;
    }
    if (_PyTRACE_TPLV_OWNED(v)) {
        return _PyTRACE_OWN_OWNED;
    }
    *keeper = c->frame;
    return _PyTRACE_OWN_BORROWED;
}

/* ---- Spans ------------------------------------------------------------ */

/* A span operand's count is a constant of the word, so the compiler
 * expands a span's ops once per element, with the homes the word names
 * (jit.md §6.3) */

/* The index of span operand i's first element among the word's spans */
static int
span_first(compiler *c, int i)
{
    int first = 0;
    for (int p = TPL_OPERAND(c->tpl, i)->prior; p != _PyTRACE_TPL_NO_OPERAND;
         p = TPL_OPERAND(c->tpl, p)->prior) {
        first += (int)c->opd[p];
    }
    return first;
}

/* The slot of element j of span operand i (_PyRopSpan_Slot) */
static int
span_slot(compiler *c, int i, int j)
{
    const _PyTraceTplOperand *o = TPL_OPERAND(c->tpl, i);
    return _PyIR_SpanElementAt(&c->words[c->entry->word], o->nhead, o->fixed,
                               span_first(c, i) + j);
}

/* A constant operand of a span op */
static int
span_const(compiler *c, const _PyTraceTplOp *op, int k, int64_t *v)
{
    _PyTraceRef r = arg_ref(c, TPL_ARG(c->tpl, op, k), _PyTRACE_REP_SIZE);
    if (failed(c)) {
        return -1;
    }
    if (!is_const(c, r)) {
        return refuse(c, "a span op's index or count is not a constant");
    }
    *v = const_value(c, r);
    return 0;
}

/* The owner of a span's home, which the word takes: a local keeps its
 * binding and the word takes a count of its own, a temporary gives its own
 * and its home is cleared (_PyEval_rop_take_items) */
static _PyTraceRef
take_slot(compiler *c, int slot)
{
    _PyTraceRef r = read_slot(c, slot, 0);
    if (failed(c)) {
        return _PyTRACE_NO_REF;
    }
    if (slot < _PyCode_IRFixed(c->code)) {
        if (!uncounted(c, r)) {
            _PyTraceRef h = r;
            r = emit_node(c, _PyTraceB_own_Dup(h), _PyTRACE_REP_WORD, _PyTRACE_OWN_OWNED,
                          _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        }
    }
    else {
        if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
            (void)refuse(c, "a take of a home the trace does not own");
            return _PyTRACE_NO_REF;
        }
        set_home(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
    }
    pending_add(c, r);
    c->effect = 1;
    return failed(c) ? _PyTRACE_NO_REF : r;
}

/* A binder (push_plan) moved the call's temporaries into the frame it
 * pushed, the callable's home and the operands that are not locals, and
 * counted the locals: the temporaries' homes are empty, as it leaves them */
static void
binder_took_operands(compiler *c)
{
    const _PyIRWord *head = &c->words[c->entry->word];
    if (!(head[0] & IR_F_LOCAL_B)) {
        set_home(c, (int)IR_B(head[0]), konst(c, _PyTRACE_REP_WORD, 0));
    }
    int n = _PyIR_CallSlotOperands(head[0]);
    for (int i = 0; i < n; i++) {
        if (!_PyIR_CallOperandIsLocal(head, i)) {
            set_home(c, _PyIR_CallOperand(head, i), konst(c, _PyTRACE_REP_WORD, 0));
        }
    }
}

/* own.TakeRange %o, L.f[%d], s[%first], %n: the owners of n elements of
 * span s, each into an element of the new object's array */
/* The slot of operand i of the call word, and whether it is a local's
 * (_PyRop_TakeRange's reading of the operand words) */
static int
call_operand_slot(compiler *c, int i, int *local)
{
    const _PyIRWord *head = &c->words[c->entry->word];
    _PyIRWord ops = head[1 + i / IR_OPERANDS_PER_WORD];
    int k = i % IR_OPERANDS_PER_WORD;
    *local = (ops & (IR_F_LOCAL_A << k)) != 0;
    return (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
}

/* The owner of a call operand's home, which the word takes: a local keeps
 * its binding and the word takes a count of its own, a temporary gives its
 * own and its home is cleared (own.Take) */
static _PyTraceRef
take_call_operand(compiler *c, int slot, int local)
{
    _PyTraceRef r = read_slot(c, slot, 0);
    if (failed(c)) {
        return _PyTRACE_NO_REF;
    }
    if (local) {
        if (!uncounted(c, r)) {
            _PyTraceRef h = r;
            r = emit_node(c, _PyTraceB_own_Dup(h), _PyTRACE_REP_WORD, _PyTRACE_OWN_OWNED,
                          _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        }
    }
    else {
        if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
            (void)refuse(c, "a take of a home the trace does not own");
            return _PyTRACE_NO_REF;
        }
        set_home(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
    }
    pending_add(c, r);
    c->effect = 1;
    return failed(c) ? _PyTRACE_NO_REF : r;
}

/* A slot of the frame the word's push allocated, filled with value */
static void
push_home(compiler *c, _PyTraceRef frame, int64_t slot, _PyTraceRef value)
{
    if (frame != c->push_frame) {
        return;
    }
    if (c->npush == MAX_PENDING || slot < 0 || slot > UINT16_MAX) {
        (void)refuse(c, "a push of more than %d slots", MAX_PENDING);
        return;
    }
    c->push_slot[c->npush] = (uint16_t)slot;
    c->push_value[c->npush++] = value;
}

static int
expand_take_range(compiler *c, const _PyTraceTplOp *op)
{
    _PyTraceRef o = arg_ref(c, TPL_ARG(c->tpl, op, 0), _PyTRACE_REP_PTR);
    int64_t d, first, n;
    if (failed(c) || span_const(c, op, 1, &d) < 0 || span_const(c, op, 2, &first) < 0 ||
        span_const(c, op, 3, &n) < 0) {
        return -1;
    }
    if (op->flags == _PyTRACE_TPL_NO_OPERAND) {
        /* The call's operands first .. first + n - 1 (an Args) */
        int operands = _PyIR_CallSlotOperands(c->words[c->entry->word]);
        if (first < 0 || n < 0 || first + n > operands) {
            return refuse(c, "own.TakeRange of operands %lld..%lld of a call of %d",
                          (long long)first, (long long)(first + n), operands);
        }
        for (int64_t i = 0; i < n; i++) {
            int local;
            int slot = call_operand_slot(c, (int)(first + i), &local);
            _PyTraceRef r = take_call_operand(c, slot, local);
            if (r == _PyTRACE_NO_REF) {
                return -1;
            }
            pending_remove(c, r);
            if (op->aux == _PyTRACE_FIELD_Frame_slots && o == c->push_frame) {
                /* An argument of the callee: a home write (frame_rule) */
                push_home(c, o, d + i, r);
            }
            else {
                emit_node(c, _PyTraceB_obj_InitField(o, _PyTRACE_NO_REF, r, op->aux, d + i),
                          _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
            }
            if (failed(c)) {
                return -1;
            }
        }
        return 0;
    }
    if (first < 0 || n < 0 || first + n > (int64_t)c->opd[op->flags]) {
        return refuse(c, "own.TakeRange of elements %lld..%lld of a span of %d",
                      (long long)first, (long long)(first + n), (int)c->opd[op->flags]);
    }
    for (int64_t i = 0; i < n; i++) {
        _PyTraceRef r = take_slot(c, span_slot(c, op->flags, (int)(first + i)));
        if (r == _PyTRACE_NO_REF) {
            return -1;
        }
        emit_node(c, _PyTraceB_obj_InitField(o, _PyTRACE_NO_REF, r, op->aux, d + i),
                  _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        if (_PyTrace_Fields[op->aux].owned) {
            pending_remove(c, r);
        }
        if (failed(c)) {
            return -1;
        }
    }
    return 0;
}

/* frame.Publish {d[] = %v} of a Span<O>: element by element, as
 * _PyRop_PublishItems, the home's old value is read, then the home is
 * written with item i, a count of its own.  Item i is word i of the items
 * that the span's row returned: InlineValues.values[i] of the struct that
 * starts offsetof(values) before them (the slot views' form). */
static int
expand_publish_items(compiler *c, const _PyTraceTplOp *op)
{
    _PyTraceRef items = arg_ref(c, TPL_ARG(c->tpl, op, 0), _PyTRACE_REP_PTR);
    if (failed(c)) {
        return -1;
    }
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values];
    _PyTraceRef offset = konst(c, _PyTRACE_REP_I64, -(int64_t)f->offset);
    _PyTraceRef base = emit_node(c, _PyTraceB_obj_AddressAt(items, offset), _PyTRACE_REP_PTR,
                                 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    int n = (int)c->opd[op->aux];
    for (int i = 0; i < n; i++) {
        int slot = span_slot(c, op->aux, i);
        _PyTraceRef old = read_slot(c, slot, 0);
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, old) && c->ir->ins[old].own != _PyTRACE_OWN_OWNED) {
            return refuse(c, "a write of a home the trace does not own");
        }
        if (c->nitems_old == MAX_PENDING) {
            return refuse(c, "a span of more than %d homes", MAX_PENDING);
        }
        c->items_old[c->nitems_old++] = old;
        pending_add(c, old);
        _PyTraceRef item = emit_node(
            c, _PyTraceB_obj_LoadField(base, _PyTRACE_NO_REF,
                                       _PyTRACE_FIELD_InlineValues_values, i),
            _PyTRACE_REP_WORD, _PyTRACE_OWN_BORROWED, base, _PyTRACE_NO_SNAP);
        _PyTraceRef dup = emit_node(c, _PyTraceB_own_Dup(item), _PyTRACE_REP_WORD,
                                    _PyTRACE_OWN_OWNED, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        set_home(c, slot, dup);
        c->effect = 1;
    }
    return 0;
}

/* frame.Publish {d[] = s[]} and {d[] = own.Dup s[]}: the pairs in order, as
 * _PyRop_MoveInOrder and _PyRop_CopyHomes.  A destination is vacant when its
 * pair runs.  A move takes the source's owner and clears its home; a copy
 * writes a second owner and the source keeps its own. */
static int
expand_move_homes(compiler *c, const _PyTraceTplOp *op, int copy)
{
    int n = (int)c->opd[op->aux];
    for (int i = 0; i < n; i++) {
        int from = span_slot(c, op->flags, i);
        int to = span_slot(c, op->aux, i);
        _PyTraceRef r = read_slot(c, from, 0);
        if (failed(c)) {
            return -1;
        }
        if (copy) {
            if (!uncounted(c, r)) {
                r = emit_node(c, _PyTraceB_own_Dup(r), _PyTRACE_REP_WORD, _PyTRACE_OWN_OWNED,
                              _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
                if (failed(c)) {
                    return -1;
                }
            }
        }
        else {
            if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
                return refuse(c, "a move of a home the trace does not own");
            }
            set_home(c, from, konst(c, _PyTRACE_REP_WORD, 0));
        }
        set_home(c, to, r);
        c->effect = 1;
    }
    return 0;
}

/* The owners of a span's homes, taken in order and kept for CLOSE_ITEMS:
 * every home is cleared before any close runs (_PyRop_CloseSpan) */
static int
expand_take_homes(compiler *c, const _PyTraceTplOp *op)
{
    int n = (int)c->opd[op->aux];
    for (int i = 0; i < n; i++) {
        int slot = span_slot(c, op->aux, i);
        _PyTraceRef r = read_slot(c, slot, 0);
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
            return refuse(c, "a take of a home the trace does not own");
        }
        if (c->nitems_old == MAX_PENDING) {
            return refuse(c, "a span of more than %d homes", MAX_PENDING);
        }
        c->items_old[c->nitems_old++] = r;
        pending_add(c, r);
        set_home(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
        c->effect = 1;
    }
    return 0;
}

/* The old values that the word's PUBLISH_ITEMS read, closed in order */
static int close_owner(compiler *c, _PyTraceRef r);

static int
expand_close_items(compiler *c)
{
    for (int i = 0; i < c->nitems_old; i++) {
        if (close_owner(c, c->items_old[i]) < 0) {
            return -1;
        }
    }
    c->nitems_old = 0;
    return 0;
}

/* ---- Structs (rop_trace_ops: how a copy passes what is more than a word) */

/* A slot of size bytes that the trace owns, zeroed: its address */
static _PyTraceRef
new_slot(compiler *c, uint16_t size)
{
    return emit_node(c, _PyTraceB_trace_Slot(size), _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE,
                     _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
}

/* A recipe as a struct operand: a slot's address.  A recipe the word made
 * (fb.MakeRecipe) is stored to a new slot field by field, its guarded
 * fields as the words the entry held when the trace compiled (the
 * recipe's fb.Load reads them so); a recipe another row wrote is its slot. */
static _PyTraceRef
struct_arg(compiler *c, const _PyTraceTplArg *a, uint16_t size)
{
    if (a->kind != _PyTRACE_TPLARG_VALUE || c->val[a->index] == _PyTRACE_NO_REF ||
        c->val[a->index] < REF_RECIPE) {
        return arg_ref(c, a, _PyTRACE_REP_PTR);
    }
    const recipe_t *rec = &c->recipes[c->val[a->index] - REF_RECIPE];
    _PyTraceRef slot = new_slot(c, size);
    for (int i = 0; i < rec->n; i++) {
        const _PyTraceFieldInfo *f = &_PyTrace_Fields[rec->field[i]];
        _PyTraceRef v = rec->value[i];
        if (f->rep == _PyTRACE_REP_WORD && f->shape == _PyTRACE_SHAPE_SCALAR &&
            c->ir->ins[v].rep == _PyTRACE_REP_PTR) {
            /* A guarded field: the address of the entry's word */
            if (!is_const(c, v)) {
                (void)refuse(c, "a recipe's guarded %s is not feedback", f->name);
                return _PyTRACE_NO_REF;
            }
            v = konst(c, _PyTRACE_REP_WORD,
                      *(const int64_t *)(uintptr_t)const_value(c, v));
        }
        emit_node(c, _PyTraceB_obj_StoreField(slot, _PyTRACE_NO_REF, v, rec->field[i], -1),
                  _PyTRACE_REP_NONE, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    }
    return failed(c) ? _PyTRACE_NO_REF : slot;
}

/* The second payload word of the case an op followed, from its out slot:
 * the word at the slot, InlineValues.values[0] of the struct that starts
 * offsetof(values) before it (the slot views' form) */
static _PyTraceRef
second_word(compiler *c, uint8_t own)
{
    if (c->out_slot == _PyTRACE_NO_REF) {
        (void)refuse(c, "a second payload word from an op without an out slot");
        return _PyTRACE_NO_REF;
    }
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values];
    _PyTraceRef offset = konst(c, _PyTRACE_REP_I64, -(int64_t)f->offset);
    _PyTraceRef base = emit_node(c, _PyTraceB_obj_AddressAt(c->out_slot, offset),
                                 _PyTRACE_REP_PTR, 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    _PyTraceRef r = emit_node(
        c, _PyTraceB_obj_LoadField(base, _PyTRACE_NO_REF, _PyTRACE_FIELD_InlineValues_values, 0),
        _PyTRACE_REP_WORD, own, own == _PyTRACE_OWN_BORROWED ? base : _PyTRACE_NO_REF,
        _PyTRACE_NO_SNAP);
    if (own == _PyTRACE_OWN_OWNED) {
        pending_add(c, r);
    }
    return r;
}

/* ---- Body ops --------------------------------------------------------- */

/* The operands of op as trace values, with a field op's constant index in
 * *imm; returns their count or -1 */
static int
op_args(compiler *c, const _PyTraceTplOp *op, _PyTraceRef *args, int64_t *imm)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    int n = 0;
    *imm = 0;
    for (int i = 0; i < op->nargs; i++) {
        const _PyTraceTplArg *a = TPL_ARG(c->tpl, op, i);
        uint8_t rep;
        if (is_field_op(op->op) && i == 1) {
            /* The index: an element's, the member itself, or a value */
            if (a->kind == _PyTRACE_TPLARG_NOINDEX) {
                *imm = -1;
                continue;
            }
            if (a->kind == _PyTRACE_TPLARG_CONST) {
                *imm = c->consts[a->index];
                continue;
            }
            _PyTraceRef r = arg_ref(c, a, _PyTRACE_REP_SIZE);
            if (r != _PyTRACE_NO_REF && is_const(c, r)) {
                *imm = const_value(c, r);
                continue;
            }
            args[n++] = r;
            continue;
        }
        int j = is_field_op(op->op) && i > 1 ? i - 1 : i;
        rep = j < info->nargs ? info->args[j] : _PyTRACE_REP_I64;
        if (is_field_op(op->op) && i == 2) {
            rep = _PyTrace_Fields[op->aux].rep;
        }
        if (!is_field_op(op->op) && (info->structs >> j) & 1) {
            args[n++] = struct_arg(c, a, info->struct_size);
            continue;
        }
        args[n++] = arg_ref(c, a, rep);
    }
    c->out_slot = _PyTRACE_NO_REF;
    if (!is_field_op(op->op) && info->out_size) {
        /* The out slot, the copy's last operand */
        c->out_slot = new_slot(c, info->out_size);
        args[n++] = c->out_slot;
    }
    return failed(c) ? -1 : n;
}

static int
effectful(int op)
{
    return (_PyTrace_Ops[op].effects &
            (_PyTRACE_EFFECT_writes | _PyTRACE_EFFECT_releases | _PyTRACE_EFFECT_runs_python |
             _PyTRACE_EFFECT_polls | _PyTRACE_EFFECT_switches_frame)) != 0;
}

/* The owners op takes: bit i of its consume is its template operand i,
 * which is args[i - 1] past a field op's index that op_args made the imm */
static void
consume(compiler *c, const _PyTraceTplOp *op, const _PyTraceRef *args, int nargs)
{
    int folded = is_field_op(op->op) && nargs < op->nargs;
    for (int i = 0; i < op->nargs && i < 8; i++) {
        int j = folded && i > 1 ? i - 1 : i;
        if ((op->consume & (1 << i)) && j < nargs) {
            pending_remove(c, args[j]);
        }
    }
}

/* own.Close at the word's point: an exit there writes the homes and closes
 * the owners the word has not closed yet */
static int
close_owner(compiler *c, _PyTraceRef r)
{
    pending_remove(c, r);
    if (uncounted(c, r)) {
        return 0;
    }
    if (c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
        return refuse(c, "a close of a value the trace does not own");
    }
    if (!c->published) {
        return refuse(c, "a close before the word's point needs an out-of-line path");
    }
    uint16_t snap = snapshot(c, _PyTRACE_SNAP_AT, c->next);
    emit_node(c, _PyTraceB_own_Close(r), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, snap);
    c->effect = 1;
    return failed(c) ? -1 : 0;
}

/* ---- Calls: materialization by re-entry class ---------------------------

   What a call may do to the trace's state is its op's re-entry class
   (_PyTraceOpInfo.reentry, which the generator writes from the declared
   effects; pyjit/design/externs-and-call-backend.md 5.2).  The compiler
   materializes by the class alone, here: emit_call before the call,
   after_call after it on the edge the trace follows.
   - NONE: nothing.  The facts its declared writes name die where the
     analyses meet the call; no home is stored and nothing is polled.
   - FRAME: it reads the call's operands through the word's address (its
     Args), so the dirty homes of that window, the callable's and the
     operands' slots of the innermost frame, are stored first by a window
     trace.Flush, and no other home.  Nothing follows.
   - DRAINS: its deallocations run C only and queue the finalizers: nothing
     before it, and the finalizer queue's test after it, through the word's
     continuation, whose exit drains.  An inlined frame's retirement
     (retire_level) declares releases(nodrain): its arm tests the queue
     after the deliver, which the trace compiles as any guard, so no
     snapshot sits inside the return.
   - PYTHON: trace.Flush stores the dirty homes of every frame and the
     innermost frame's instr_ptr, and the homes it stored are committed
     from then on.  After it, the finalizer queue is tested (the interpreter
     drains where the row returns, ROP_LEAF_DRAIN; a trace's exit drains
     after it writes the homes), and a guard per frame that the frame is
     not disturbed (a write through f_locals while it ran).  The edges such
     a row does not follow, and those guards, leave through continuation
     snapshots: the exit runs the rest of the word's template concretely
     (_PyTrace_EvalContinuation()).
   No poll follows a call: the trace polls at its backedge and at an
   inlined callee's start (trace.PollGuard). */

/* The most blocks of a template that a continuation walks */
#define MAX_CONT_BLOCKS 512

static int
reentry(int op)
{
    return _PyTrace_Ops[op].reentry;
}

/* Whether a row is followed by after_call (DRAINS, PYTHON): the edges it
   does not follow, and what comes after it in the word, leave by
   continuations */
static int
python_row(int op)
{
    return reentry(op) >= _PyTRACE_REENTRY_DRAINS;
}

/* trace.Flush: the dirty homes of every frame of the stack are stored, and
 * the innermost frame's instr_ptr (a caller's is its call word, which the
 * enter stored); they are committed from then on.  A window or frame
 * flush's snapshot is the same, but it stores only the dirty homes that
 * flush_stores names, the others staying dirty, and it is not emitted when
 * none of them is dirty. */
static int
flush(compiler *c, int window)
{
    save_level(c);
    int stores = 0;
    for (int d = 0; d <= c->depth; d++) {
        const level *l = &c->lv[d];
        for (int i = 0; i < l->ndirty; i++) {
            int slot = l->dirty_list[i];
            /* The slot is to hold the word: the flush stores the box,
             * and the committed home is that word */
            if (l->dirty[slot] == HOME_DIRTY && flush_stores(c, window, d, slot)) {
                stores++;
                l->home[slot] = word_of(c, l->home[slot]);
                if (failed(c)) {
                    return -1;
                }
                if (c->ir->ins[l->home[slot]].rep != _PyTRACE_REP_WORD) {
                    return refuse(c, "a flush of slot %d of frame %d, whose value is not "
                                  "a word", slot, d);
                }
            }
        }
    }
    if (window != _PyTRACE_FLUSH_ALL && stores == 0) {
        return 0;
    }
    uint16_t snap = snapshot_of(c, _PyTRACE_SNAP_BEFORE, c->entry->word, 1);
    if (failed(c)) {
        return -1;
    }
    emit_node(c, _PyTraceB_trace_Flush(window), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, snap);
    c->flushes |= c->analysis;
    for (int d = 0; d <= c->depth; d++) {
        const level *l = &c->lv[d];
        for (int i = 0; i < l->ndirty; i++) {
            int slot = l->dirty_list[i];
            if (l->dirty[slot] == HOME_DIRTY && flush_stores(c, window, d, slot)) {
                l->dirty[slot] = HOME_COMMITTED;
            }
        }
    }
    return failed(c) ? -1 : 0;
}

/* What op's class needs before the call */
static int
emit_call(compiler *c, int op)
{
    int r = reentry(op);
    if (c->returned && r != _PyTRACE_REENTRY_NONE) {
        /* After an inlined return the snapshots resume the caller at the
         * word after its call, which a flush before this word cannot name */
        return refuse(c, "%s after an inlined return", _PyTrace_Ops[op].name);
    }
    switch (r) {
        case _PyTRACE_REENTRY_FRAME:
            return flush(c, _PyTRACE_FLUSH_WINDOW);
        case _PyTRACE_REENTRY_PYTHON:
            return flush(c, _PyTRACE_FLUSH_ALL);
    }
    return 0;
}

/* Whether the evaluation mode runs row op: a builtin it computes, or a row
   with an evaluation adapter that _PyTraceFold_CallRow() calls */
static int
runnable_row(const _PyTraceTplOp *op)
{
    int64_t out;
    switch (op->op) {
        case _PyTRACE_OP_obj_LoadField:
        case _PyTRACE_OP_obj_StoreField:
        case _PyTRACE_OP_obj_InitField:
        case _PyTRACE_OP_obj_AddressAt:
        case _PyTRACE_OP_own_Dup:
        case _PyTRACE_OP_own_Close:
            return 1;
    }
    if (op->nargs == 2 && _PyTraceFold_Builtin(op->op, 0, 0, &out)) {
        return 1;
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    if (info->eval == NULL || info->structs || info->out_size) {
        /* A struct or an out slot: the evaluation mode has no slots */
        return 0;
    }
    /* The evaluation mode has never run a row of more than six integer or
       eight double operands (the super lookups, push_python_ex); they stay
       refused until the mode is shown to run them */
    int ng = 0, nx = 0;
    for (int i = 0; i < op->nargs && i < info->nargs; i++) {
        if (info->args[i] == _PyTRACE_REP_F64) {
            nx++;
        }
        else {
            ng++;
        }
    }
    return ng <= 6 && nx <= 8;
}

/* What a continuation reads: the template values used on its paths and
   not defined on them.  known: the values that the word's operands fix
   (word_consts()), which settle a branch on one. */
typedef struct {
    compiler *c;
    uint8_t used[_PyTRACE_TPL_MAX_VALUES];
    uint8_t defined[_PyTRACE_TPL_MAX_VALUES];
    uint8_t seen[MAX_CONT_BLOCKS];
    uint8_t known[_PyTRACE_TPL_MAX_VALUES];
    int64_t kval[_PyTRACE_TPL_MAX_VALUES];
    /* The exit binds an edge's second payload word itself (RETURNED
       with the call's out slot) */
    uint8_t second;
} cont_walk;

/* The value of template argument a if the word fixes it, in *out */
static int
static_arg(const cont_walk *w, const _PyTraceTplArg *a, int64_t *out)
{
    switch (a->kind) {
        case _PyTRACE_TPLARG_CONST:
            *out = w->c->consts[a->index];
            return 1;
        case _PyTRACE_TPLARG_IMM:
            *out = (int64_t)w->c->opd[a->index];
            return 1;
        case _PyTRACE_TPLARG_VALUE:
            *out = w->kval[a->index];
            return w->known[a->index];
    }
    return 0;
}

/* The template values that the word's operands fix: builtin arithmetic on
   constants and immediates, and a block parameter that every edge into
   its block passes the same such value.  A fixed point over the whole
   template, reachable or not, so a value it fixes is fixed on every path. */
static void
word_consts(cont_walk *w)
{
    const _PyTraceTpl *t = w->c->tpl;
    for (int changed = 1, round = 0; changed && round < t->nvalues + 1; round++) {
        changed = 0;
        for (int bi = 0; bi < t->nblocks; bi++) {
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int64_t x, y, out;
                if (op->code != _PyTRACE_TPL_OP || op->nargs != 2 ||
                    op->dst == _PyTRACE_TPL_NO_VALUE || w->known[op->dst] ||
                    !static_arg(w, TPL_ARG(t, op, 0), &x) ||
                    !static_arg(w, TPL_ARG(t, op, 1), &y) ||
                    !_PyTraceFold_Builtin(op->op, x, y, &out)) {
                    continue;
                }
                w->known[op->dst] = 1;
                w->kval[op->dst] = out;
                changed = 1;
            }
        }
        for (int bi = 0; bi < t->nblocks; bi++) {
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int p = 0; p < b->nparams; p++) {
                int v = TPL_PARAM(t, b, p);
                if (w->known[v]) {
                    continue;
                }
                int n = 0, same = 1;
                int64_t first = 0;
                for (int from = 0; from < t->nblocks && same; from++) {
                    const _PyTraceTplBlock *fb = TPL_BLOCK(t, from);
                    const _PyTraceTplOp *term = TPL_OP(t, fb->ops + fb->nops - 1);
                    int nedges = term->code == _PyTRACE_TPL_BRANCH ? 2
                               : term->code == _PyTRACE_TPL_CASES ? term->flags
                               : term->code == _PyTRACE_TPL_GOTO ? 1 : 0;
                    for (int j = 0; j < nedges && same; j++) {
                        const _PyTraceTplEdge *e = TPL_EDGE(t, term->aux + j);
                        int64_t x = 0;
                        if (e->block != bi) {
                            continue;
                        }
                        if (p >= e->nargs || !static_arg(w, TPL_EDGE_ARG(t, e, p), &x) ||
                            (n && x != first)) {
                            same = 0;
                        }
                        first = n++ ? first : x;
                    }
                }
                if (same && n) {
                    w->known[v] = 1;
                    w->kval[v] = first;
                    changed = 1;
                }
            }
        }
    }
}

static void
cont_use(cont_walk *w, const _PyTraceTplArg *a)
{
    if (a->kind == _PyTRACE_TPLARG_VALUE) {
        w->used[a->index] = 1;
    }
}

static int cont_block(cont_walk *w, int block, int first);

static int
cont_edge(cont_walk *w, int edge)
{
    const _PyTraceTpl *t = w->c->tpl;
    const _PyTraceTplEdge *e = TPL_EDGE(t, edge);
    if (e->block == _PyTRACE_TPL_NO_BLOCK) {
        if (e->implicit) {
            return 0;       // allocation failure in the generic arm: not taken here
        }
        return refuse(w->c, "a continuation reaches the generic arm");
    }
    for (int i = 0; i < e->nargs; i++) {
        cont_use(w, TPL_EDGE_ARG(t, e, i));
    }
    const _PyTraceTplBlock *b = TPL_BLOCK(t, e->block);
    for (int i = 0; i < b->nparams; i++) {
        /* A second payload word is no edge's: the exit reads it from the
         * out slot, or the continuation captures it (expand_cases) */
        if (w->second || !(i == 1 && b->nparams - e->nargs == 2)) {
            w->defined[TPL_PARAM(t, b, i)] = 1;
        }
    }
    if (w->seen[e->block]) {
        return 0;
    }
    w->seen[e->block] = 1;
    return cont_block(w, e->block, 0);
}

static int
cont_block(cont_walk *w, int block, int first)
{
    const _PyTraceTpl *t = w->c->tpl;
    const _PyTraceTplBlock *b = TPL_BLOCK(t, block);
    for (int i = first; i < b->nops; i++) {
        const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
        switch (op->code) {
            case _PyTRACE_TPL_UNSUPPORTED:
                return refuse(w->c, "a continuation reaches: %s", _PyTrace_TplStrings[op->aux]);
            case _PyTRACE_TPL_MISS:
                return refuse(w->c, "a continuation reaches the generic arm");
            case _PyTRACE_TPL_CHECK:
                return refuse(w->c, "a continuation reaches a check (a restart after "
                              "the word's effects)");
            case _PyTRACE_TPL_EXIT:
                if (op->aux == 2) {
                    return refuse(w->c, "a continuation reaches %s", _PyTrace_TplStrings[op->flags]);
                }
                break;
            case _PyTRACE_TPL_OP:
            case _PyTRACE_TPL_CASES:
                if (!runnable_row(op)) {
                    return refuse(w->c, "a continuation reaches %s, which the evaluation "
                                  "mode cannot run", _PyTrace_Ops[op->op].name);
                }
                break;
        }
        for (int j = 0; j < op->nargs; j++) {
            cont_use(w, TPL_ARG(t, op, j));
        }
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            w->defined[op->dst] = 1;
        }
        int status = 0;
        switch (op->code) {
            case _PyTRACE_TPL_BRANCH: {
                int64_t cond;
                if (static_arg(w, TPL_ARG(t, op, 0), &cond)) {
                    return cont_edge(w, op->aux + (cond ? 0 : 1));
                }
                status = cont_edge(w, op->aux) < 0 || cont_edge(w, op->aux + 1) < 0 ? -1 : 0;
                return status;
            }
            case _PyTRACE_TPL_CASES:
                for (int j = 0; j < op->flags && status == 0; j++) {
                    status = cont_edge(w, op->aux + j);
                }
                return status;
            case _PyTRACE_TPL_GOTO:
                return cont_edge(w, op->aux);
            case _PyTRACE_TPL_EXIT:
                return 0;
        }
    }
    return refuse(w->c, "block %d has no terminator", block);
}

/* Whether an edge not followed binds two payload words: its exit has only
 * the first, unless a continuation after a call reads the second from the
 * call's out slot */
static int
second_unfollowed(compiler *c, int first, int n, int chosen)
{
    for (int i = 0; i < n; i++) {
        const _PyTraceTplEdge *e = TPL_EDGE(c->tpl, first + i);
        if (i != chosen && e->block != _PyTRACE_TPL_NO_BLOCK &&
            TPL_BLOCK(c->tpl, e->block)->nparams - e->nargs == 2) {
            return 1;
        }
    }
    return 0;
}

/* A continuation snapshot of the word at template op (block, op): AT runs
   op on, CASE takes edge ncase of CASES op with payload, RETURNED takes the
   edge of the case the call at op returned (every edge but ncase, the one
   the trace follows), whose second payload word is at the call's out slot */
static uint16_t
cont_snapshot(compiler *c, int start, int block, int op, int ncase, _PyTraceRef payload)
{
    const _PyTraceTpl *t = c->tpl;
    if (t - _PyTrace_Templates >= ROP_NUM_ARMS) {
        /* A continuation names its template by the arm's handler */
        (void)refuse(c, "a continuation in a binding's template");
        return _PyTRACE_NO_SNAP;
    }
    if (t->nblocks > MAX_CONT_BLOCKS) {
        (void)refuse(c, "a continuation in a template of %u blocks", (unsigned)t->nblocks);
        return _PyTRACE_NO_SNAP;
    }
    cont_walk w;
    memset(&w, 0, sizeof(w));
    w.c = c;
    if (start == _PyTRACE_CONT_RETURNED && c->out_slot != _PyTRACE_NO_REF) {
        const _PyTraceTplOp *o = TPL_OP(t, TPL_BLOCK(t, block)->ops + op);
        w.second = second_unfollowed(c, o->aux, o->flags, ncase);
    }
    word_consts(&w);
    int status = 0;
    if (start == _PyTRACE_CONT_AT) {
        status = cont_block(&w, block, op);
    }
    else {
        const _PyTraceTplOp *o = TPL_OP(t, TPL_BLOCK(t, block)->ops + op);
        for (int j = 0; j < o->flags && status == 0; j++) {
            if ((start == _PyTRACE_CONT_CASE) == (j == ncase)) {
                status = cont_edge(&w, o->aux + j);
            }
        }
    }
    if (status < 0) {
        return _PyTRACE_NO_SNAP;
    }
    _PyTraceContValue values[_PyTRACE_TPL_MAX_VALUES];
    uint32_t nvalues = 0;
    for (int v = 0; v < t->nvalues; v++) {
        if (!w.used[v] || w.defined[v]) {
            continue;
        }
        _PyTraceRef r = c->val[v];
        if (r == _PyTRACE_NO_REF || r >= REF_RECIPE) {
            (void)refuse(c, "a continuation reads value %d, which the trace does not have", v);
            return _PyTRACE_NO_SNAP;
        }
        values[nvalues++] = (_PyTraceContValue){(uint16_t)v, r};
    }
    uint16_t snap = snapshot_of(c, _PyTRACE_SNAP_AT, c->entry->word, 0);
    if (failed(c)) {
        return _PyTRACE_NO_SNAP;
    }
    _PyTraceCont cont = {
        .handler = (uint16_t)(ROP_FIRST_HANDLER + (t - _PyTrace_Templates)),
        .block = (uint16_t)block, .op = (uint16_t)op, .start = (uint8_t)start,
        .ncase = (uint8_t)(ncase < 0 ? 0 : ncase), .payload = payload,
        /* The out slot's address: the exit reads a second payload word
         * from it, and it is a struct payload itself */
        .out = start == _PyTRACE_CONT_RETURNED ? c->out_slot : _PyTRACE_NO_REF,
    };
    if (_PyTraceIR_Continue(c->ir, snap, &cont, values, nvalues) < 0) {
        (void)failed(c);
        return _PyTRACE_NO_SNAP;
    }
    return snap;
}

/* What op's class needs after a call of class DRAINS or PYTHON, whose
   continuation is (start, block, op, ncase, payload): the finalizer queue's
   test, whose exit drains (the interpreter drains where the row returns),
   then for PYTHON the guard per frame that it is not disturbed */
static int
after_call(compiler *c, int row, int start, int block, int op, int ncase, _PyTraceRef payload)
{
    /* _PyFinalizerQueue_Pending(): a push sets the bit, a drain clears it */
    _PyTraceRef breaker = emit_node(
        c, _PyTraceB_obj_LoadField(c->thread, _PyTRACE_NO_REF,
                                   _PyTRACE_FIELD_Thread_eval_breaker, -1),
        _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    uint8_t rep = c->ir->ins[breaker].rep;
    _PyTraceRef bit = konst(c, rep, _PY_FINALIZERS_PENDING_BIT);
    _PyTraceRef pending = emit_node(c, _PyTraceB_arith_And(breaker, bit), _PyTRACE_REP_NONE,
                                    0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    _PyTraceRef empty = emit_node(c, _PyTraceB_arith_Eq(pending, konst(c, rep, 0)),
                                  _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    uint16_t snap = cont_snapshot(c, start, block, op, ncase, payload);
    if (failed(c)) {
        return -1;
    }
    emit_guard(c, empty, snap);
    if (reentry(row) != _PyTRACE_REENTRY_PYTHON) {
        return failed(c) ? -1 : 0;
    }
    c->python = 1;
    /* A write through f_locals reaches a waiting caller as the innermost
     * frame: one guard per frame of the stack.  A monitoring walk may move
     * a caller's return head. */
    save_level(c);
    for (int lev = c->depth; lev >= 0; lev--) {
        if (lev < c->depth) {
            c->lv[lev].python = 1;
        }
        _PyTraceRef d = emit_node(c, _PyTraceB_obj_LoadField(c->lv[lev].frame, _PyTRACE_NO_REF,
                                                             _PyTRACE_FIELD_Frame_disturbed, 0),
                                  _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        _PyTraceRef zero = konst(c, c->ir->ins[d].rep, 0);
        _PyTraceRef test = emit_node(c, _PyTraceB_arith_Eq(d, zero), _PyTRACE_REP_NONE, 0,
                                     _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        emit_guard(c, test, snap);
    }
    return failed(c) ? -1 : 0;
}

/* The facts row op requires of its operands (_PyTraceOpInfo.requires): a
 * tag class that the trace has not proven is guarded before the word, as
 * the arm's own checks would have established it (a home group's cursor,
 * which the open's guarantee makes a tagged index, has no logged tag); a
 * fact the trace knows to be false refuses */
static int
require(compiler *c, int op, const _PyTraceRef *args, int n)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op];
    for (int i = 0; i < info->nrequires; i++) {
        if (info->requires[i].arg >= n) {
            continue;
        }
        _PyTraceRef v = args[info->requires[i].arg];
        int fact = info->requires[i].fact;
        int known = _PyTraceFacts_Decide(_PyTraceEmit_Facts(c->em), fact,
                                         info->requires[i].type, v, c->ir->nins);
        if (known == 1) {
            continue;
        }
        if (known == 0) {
            return refuse(c, "%s's operand fails a fact it requires", info->name);
        }
        int kind = fact == _PyTRACE_FACT_INLINE_INT ? _PyTRACE_KIND_INT
                   : fact == _PyTRACE_FACT_INLINE_FLOAT ? _PyTRACE_KIND_FLOAT
                   : fact == _PyTRACE_FACT_TAGGED_INDEX ? _PyTRACE_KIND_INDEX
                   : fact == _PyTRACE_FACT_OBJECT ? _PyTRACE_KIND_OBJECT : _PyTRACE_KIND_ANY;
        if (kind == _PyTRACE_KIND_ANY || c->effect) {
            continue;
        }
        if (kind_guard(c, v, kind, c->entry->word) < 0) {
            return -1;
        }
    }
    return 0;
}

/* ---- Inlined calls (jit.md 6.6) ----------------------------------------

   A call word whose callee the log entered compiles from its template: the
   push allocates the callee's frame (frame.Allocate) and fills it, or a
   binder row returns the frame it bound; then frame.EnterLinks
   (lib/thread.rop, which the generator expands before every enter) links it
   under the caller and takes its unit of the budget, whose guard is before
   the call word.  The links are eager, so every frame of the trace's stack
   is a real frame at every instruction.  frame.Enter (EXIT_ENTER) is
   bookkeeping only (enter_callee): the caller's pc, as the publish rule
   stores it, and a level for the callee, whose homes start as the push
   left them: the arguments are dirty homes (the push's slot writes are home
   writes, which a flush or an exit stores), the others NULL or the
   constants frame_exec_init copied.  The return word (Return.Empty)
   compiles from its template too: frame.Unobserved is a guard before the
   word; frame.Depart's loads and stores are emitted as written, with the
   caller the level below; the row that retires the frame runs after a
   flush, which puts the callee's homes in its slots, and the level pops
   there; the deliver's store to the caller's return slot is a home write of
   the caller; its return head is the word after the call, which a guard
   before the return word checks if a row that ran Python may have moved
   it.  These rules name ops by their declared properties (dead_frame,
   new_frame) and fields, never a particular row. */

/* A field of a call's feedback entry (Callee.*): read when the trace
 * compiles, as feedback is (the version guard holds it to the callee) */
static int
callee_field(int field)
{
    return field == _PyTRACE_FIELD_Callee_nslots || field == _PyTRACE_FIELD_Callee_operands ||
           field == _PyTRACE_FIELD_Callee_first ||
           field == _PyTRACE_FIELD_Callee_self_present;
}

/* A row that retires a frame (its dead_frame operand): the innermost
 * inlined level's.  The callee's homes go to its slots, where the row
 * closes them, then it pops the frame and the level */
static int
retire_level(compiler *c, const _PyTraceTplOp *op, _PyTraceRef *args, int n)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    if (c->depth == 0 || args[info->dead_frame - 1] != c->frame) {
        return refuse(c, "a return from a frame the trace did not push");
    }
    if (info->reentry != _PyTRACE_REENTRY_NONE) {
        /* It runs Python or tests the queue inside the return, where no
         * snapshot may sit (jit.md 6.5): a retirement queues, and its arm
         * tests the queue after the deliver */
        return refuse(c, "a retirement that runs Python or drains");
    }
    if (c->npending > 1) {
        return refuse(c, "%d owners held at an inlined frame's retirement", c->npending);
    }
    /* The row closes the frame's slots, which hold its homes after a frame
     * flush; the callers' homes stay dirty */
    if (flush(c, _PyTRACE_FLUSH_FRAME) < 0) {
        return -1;
    }
    emit(c, op->op, _PyTRACE_REP_NONE, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP,
         0, 0, args, n);
    if (failed(c)) {
        return -1;
    }
    c->depth--;
    load_level(c);
    /* The caller is the frame now: an exit from here on resumes it at the
     * word after the call, with the result in its home */
    c->returned = 1;
    c->published = 1;
    c->effect = 1;
    return 0;
}

/* The rules for the ops of an inlined call's push and return: 1 with *r
 * set when one applies, 0 when none does, -1 on a refusal */
static int
frame_rule(compiler *c, const _PyTraceTplOp *op, _PyTraceRef *args, int n, int64_t imm,
           _PyTraceRef *r)
{
    *r = _PyTRACE_NO_REF;
    if (_PyTrace_Ops[op->op].dead_frame) {
        return retire_level(c, op, args, n) < 0 ? -1 : 1;
    }
    if (op->op == _PyTRACE_OP_frame_Allocate) {
        *r = emit(c, op->op, _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF,
                  _PyTRACE_NO_SNAP, 0, 0, args, n);
        c->push_frame = *r;
        c->push_bound = 0;
        c->npush = 0;
        c->effect = 1;
        return failed(c) ? -1 : 1;
    }
    if (!is_field_op(op->op)) {
        return 0;
    }
    int field = op->aux;
    _PyTraceRef obj = args[0];
    if (op->op == _PyTRACE_OP_obj_LoadField && callee_field(field) && n == 1 &&
        is_const(c, obj)) {
        const _PyTraceFieldInfo *f = &_PyTrace_Fields[field];
        const char *p = (const char *)(uintptr_t)const_value(c, obj) + f->offset;
        int64_t v;
        switch (f->size) {
            case 1: v = *(const uint8_t *)p; break;
            case 2: v = *(const uint16_t *)p; break;
            case 4: v = *(const uint32_t *)p; break;
            default:
                return refuse(c, "a feedback field of %u bytes", f->size);
        }
        *r = konst(c, op->rep, v);
        return failed(c) ? -1 : 1;
    }
    if (op->op == _PyTRACE_OP_obj_LoadField && field == _PyTRACE_FIELD_Frame_previous &&
        c->depth > 0 && obj == c->frame) {
        /* An inlined frame's caller is the level below's, which the
         * frame's push linked */
        *r = c->lv[c->depth - 1].frame;
        return 1;
    }
    if (c->returned && obj == c->frame && op->op == _PyTRACE_OP_obj_LoadField) {
        /* The callee's continuation: its level, above the caller's, is
         * the one the word retired */
        const _PyTraceLFrame *l = &c->ir->lframes[c->lv[c->depth + 1].lframe];
        if (field == _PyTRACE_FIELD_Frame_return_slot) {
            *r = konst(c, op->rep, l->return_slot);
            return failed(c) ? -1 : 1;
        }
        if (field == _PyTRACE_FIELD_Frame_return_pc) {
            /* The enter stored it; the return word's guard checked it if
             * a row ran Python since */
            *r = konst(c, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&c->words[l->ret_word]);
            return failed(c) ? -1 : 1;
        }
    }
    if (c->returned && obj == c->frame && op->op == _PyTRACE_OP_obj_StoreField &&
        field == _PyTRACE_FIELD_Frame_slots && n == 2) {
        /* The deliver: a write of the caller's home, whose old value the
         * macro closes */
        int slot = (int)imm;
        _PyTraceRef old = read_slot(c, slot, 0);
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, old) && c->ir->ins[old].own != _PyTRACE_OWN_OWNED) {
            return refuse(c, "a write of a home the trace does not own");
        }
        _PyTraceRef v = args[1];
        pending_remove(c, v);
        pending_add(c, old);
        set_home(c, slot, v);
        *r = old;
        return failed(c) ? -1 : 1;
    }
    if ((op->op == _PyTRACE_OP_obj_InitField || op->op == _PyTRACE_OP_obj_StoreField) &&
        obj == c->push_frame && obj != _PyTRACE_NO_REF) {
        if (field == _PyTRACE_FIELD_Frame_slots && n == 2) {
            /* An argument: a home write of the callee, which a flush or an
             * exit stores, as the deliver is one of the caller.  The
             * trace's owner stays the home's, and its value stays known */
            pending_remove(c, args[1]);
            push_home(c, obj, imm, args[1]);
            return failed(c) ? -1 : 1;
        }
        _PyTraceRef v = args[n - 1];
        if (_PyTrace_Fields[field].owned && c->ir->ins[v].rep == _PyTRACE_REP_WORD) {
            /* The header takes the owner (an Own<Ptr<...>> field) */
            if (c->ir->ins[v].own != _PyTRACE_OWN_OWNED && !uncounted(c, v)) {
                return refuse(c, "a frame header field takes a value the trace does not own");
            }
            pending_remove(c, v);
        }
        emit(c, op->op, op->op == _PyTRACE_OP_obj_InitField ? _PyTRACE_REP_NONE : op->rep,
             _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP, (uint16_t)field, imm, args, n);
        c->effect = 1;
        return failed(c) ? -1 : 1;
    }
    return 0;
}

static int
same_lframe(const _PyTraceLFrame *a, const _PyTraceLFrame *b)
{
    return a->code == b->code && a->caller == b->caller && a->kind == b->kind &&
           a->budget == b->budget && a->exc == b->exc && a->return_slot == b->return_slot &&
           a->call_word == b->call_word && a->ret_word == b->ret_word &&
           a->nlocals == b->nlocals;
}

/* The logical frame of the walk's next enter: in a peeled loop, the loop's
 * enter runs the activation of the peeled iteration's enter in the same
 * place, and shares its logical frame */
static int
enter_lframe(compiler *c, const _PyTraceLFrame *lf)
{
    uint32_t n = c->nenters++;
    if (c->ir->peeled && !c->peeling && n < c->npeel_lframes &&
        same_lframe(&c->ir->lframes[c->peel_lframes[n]], lf)) {
        return c->peel_lframes[n];
    }
    int lframe = _PyTraceIR_LFrame(c->ir, lf);
    if (lframe >= 0 && c->peeling) {
        if (_PyTraceZone_Reserve(c->zone, (void **)&c->peel_lframes, &c->peel_lframes_cap,
                                 c->npeel_lframes, 1, sizeof(uint16_t)) < 0) {
            c->ir->error = 1;
            return -1;
        }
        c->peel_lframes[c->npeel_lframes++] = (uint16_t)lframe;
    }
    return lframe;
}

/* A new innermost level for frame f running code, whose slots the trace
 * has not touched; bound: the slots are in memory (a binder filled them).
 * Its logical frame is a callee of the innermost one's, of kind, with its
 * continuation there (where it waits, the word that goes on after it and
 * the home its result goes to); it holds a unit of the recursion budget */
static level *
push_level(compiler *c, _PyTraceRef f, PyCodeObject *code, int bound,
           _PyTraceLFrameKind kind, uint32_t call_word, uint32_t ret_word,
           uint16_t return_slot)
{
    int code_index = _PyTraceIR_Code(c->ir, code);
    int lframe = code_index < 0 ? -1 : enter_lframe(c, &(_PyTraceLFrame){
        .code = (uint16_t)code_index, .caller = c->lv[c->depth].lframe,
        .kind = (uint8_t)kind, .budget = 1, .exc = _PyTRACE_EXC_THREAD,
        .return_slot = return_slot, .call_word = call_word, .ret_word = ret_word,
        .nlocals = (uint16_t)code->co_nlocalsplus});
    int nslots = _PyFrame_NumSlotsForCodeObject(code);
    char *mem = lframe < 0 ? NULL : _PyTraceZone_Alloc(
        c->zone, (size_t)nslots * (sizeof(_PyTraceRef) + sizeof(uint16_t) + 1) + 16);
    if (mem == NULL) {
        (void)refuse(c, "no memory");
        return NULL;
    }
    save_level(c);
    c->depth++;
    level *nl = &c->lv[c->depth];
    memset(nl, 0, sizeof(*nl));
    nl->frame = f;
    nl->bound = bound;
    nl->code = code;
    nl->words = code->_co_exec->words;
    nl->nslots = nslots;
    nl->lframe = (uint16_t)lframe;
    nl->home = (_PyTraceRef *)mem;
    nl->dirty_list = (uint16_t *)(nl->home + nslots);
    nl->dirty = (uint8_t *)(nl->dirty_list + nslots);
    for (int i = 0; i < nslots; i++) {
        nl->home[i] = _PyTRACE_NO_REF;
    }
    load_level(c);
    return nl;
}

/* frame.Enter %f (EXIT_ENTER), after frame.EnterLinks linked f: the
 * caller's pc, then a level for the callee, whose first word the log
 * entered next.  A binder that pushed two frames (__init__'s) entered the
 * cleanup shim, which holds the instance and takes the initializer's
 * result, under the initializer */
static int
enter_callee(compiler *c, _PyTraceRef f, int dst)
{
    const _PyTraceLog *log = c->log;
    int init = c->entry->arm == ROP_HANDLER_Call_Init;
    int levels = init ? 2 : 1;
    if (f != c->push_frame || f == _PyTRACE_NO_REF || (init && !c->push_bound)) {
        return refuse(c, "an enter of a frame the word did not push");
    }
    if (c->knext >= log->nentries ||
        log->entries[c->knext].event != _PyTrace_EVENT_ENTER ||
        log->entries[c->knext].depth != c->depth + levels) {
        return refuse(c, "the log does not enter the callee after the call");
    }
    if (c->depth + levels >= MAX_LEVELS || c->recursion_left == _PyTRACE_NO_REF) {
        return refuse(c, "a call deeper than %d levels", _PyTrace_MAX_DEPTH);
    }
    if (c->npending) {
        return refuse(c, "%d owners left at the enter", c->npending);
    }
    const _PyTraceLogEntry *e = &log->entries[c->knext];
    PyCodeObject *code = log->codes[e->code].code;
    if (code->_co_exec == NULL) {
        return refuse(c, "the callee's code has no executing copy");
    }
    uint32_t call = c->entry->word, after = call + word_length(c);
    /* The publish rule (HT-R1): the caller waits at the call word, as the
     * arm's publication before its enter stores it */
    emit_node(c, _PyTraceB_obj_StoreField(c->frame, _PyTRACE_NO_REF,
                                          konst(c, _PyTRACE_REP_PTR,
                                                (int64_t)(uintptr_t)&c->words[call]),
                                          _PyTRACE_FIELD_Frame_instr_ptr, 0),
              _PyTRACE_REP_NONE, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    _PyTraceRef shim = _PyTRACE_NO_REF;
    if (init) {
        shim = emit_node(c, _PyTraceB_obj_LoadField(f, _PyTRACE_NO_REF,
                                                    _PyTRACE_FIELD_Frame_previous, 0),
                         _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF,
                         _PyTRACE_NO_SNAP);
    }
    if (failed(c)) {
        return -1;
    }
    level *l = &c->lv[c->depth];
    l->call_entry = c->k;
    l->python = 0;
    if (init) {
        /* The shim waits at its first word, where the initializer's result
         * goes to its slot 1 (_PyFrame_PushTrampolineUnchecked), which the
         * arena left NULL; its instance is in slot 0 */
        level *sl = push_level(c, shim, (PyCodeObject *)&_Py_InitCleanup, 1,
                               _PyTRACE_LFRAME_SHIM, call, after, (uint16_t)dst);
        if (sl == NULL) {
            return -1;
        }
        sl->call_entry = c->k;
        c->home[1] = konst(c, _PyTRACE_REP_WORD, 0);
        /* The instance is the shim's temporary, which its return takes:
         * the trace holds its owner as a home, which a flush or an exit
         * stores over the same value */
        set_home(c, 0, load_home(c, 0, 0, 1, 0));
    }
    level *nl = init ? push_level(c, f, code, c->push_bound, _PyTRACE_LFRAME_CALL, 0, 0, 1)
                     : push_level(c, f, code, c->push_bound, _PyTRACE_LFRAME_CALL, call,
                                  after, (uint16_t)dst);
    if (nl == NULL) {
        return -1;
    }
    /* The pushed arguments of an exact call are dirty homes */
    for (int i = 0; i < c->npush; i++) {
        int slot = c->push_slot[i];
        if (slot >= c->nslots) {
            return refuse(c, "a push of slot %d of a frame of %d", slot, c->nslots);
        }
        if (c->dirty[slot] == HOME_UNTOUCHED) {
            c->dirty_list[c->ndirty++] = (uint16_t)slot;
        }
        c->home[slot] = c->push_value[i];
        c->dirty[slot] = HOME_DIRTY;
    }
    c->push_frame = _PyTRACE_NO_REF;
    c->recursion_left = _PyTRACE_NO_REF;
    return 0;
}

/* @release_callable at a bound method's push (call_release_callable): the
 * method, a temporary, leaves its home and is closed with no drain (the
 * child counts its function and receiver, so the close runs no
 * finalizer).  The leaf closes the home's owner in the slot, where the
 * flush before it puts the homes. */
static int
release_callable(compiler *c)
{
    _PyIRWord w = c->words[c->entry->word];
    if (w & IR_F_LOCAL_B) {
        return 0;
    }
    int slot = (int)IR_B(w);
    if (read_slot(c, slot, 0) == _PyTRACE_NO_REF ||
        emit_call(c, _PyTRACE_OP_own_ReleaseCallable) < 0) {
        return -1;
    }
    _PyTraceRef base = emit_node(c, _PyTraceB_obj_LoadField(c->frame, _PyTRACE_NO_REF,
                                                            _PyTRACE_FIELD_Frame_slots, -1),
                                 _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF,
                                 _PyTRACE_NO_SNAP);
    _PyTraceRef home = emit_node(
        c, _PyTraceB_obj_AddressAt(base, konst(c, _PyTRACE_REP_I64,
                                               (int64_t)(slot * sizeof(PyValue)))),
        _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    _PyTraceRef site = konst(c, _PyTRACE_REP_PTR,
                             (int64_t)(uintptr_t)&c->words[c->entry->word]);
    emit_node(c, _PyTraceB_own_ReleaseCallable(c->frame, home, site), _PyTRACE_REP_NONE,
              _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    set_home(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
    c->effect = 1;
    return failed(c) ? -1 : 0;
}

/* Row instruction r, which template op op emitted, depends on the check
 * that establishes each of its witnessed requirements (jit.md 3.2): the
 * template names the Bool and its truth, and the IR records the dependence
 * that pass 7 proves (_PyTraceDep) */
static int
witness(compiler *c, const _PyTraceTplOp *op, _PyTraceRef r)
{
    int need = _PyTrace_Ops[op->op].nwitness;
    if (need == 0 || r == _PyTRACE_NO_REF || r + 1 != c->ir->nins ||
        c->ir->ins[r].op != op->op) {
        /* No instruction of the row: nothing depends */
        return 0;
    }
    uint16_t index = (uint16_t)(op - TPL_OP(c->tpl, 0));
    int have = 0;
    for (int i = 0; i < c->tpl->nwitnesses; i++) {
        const _PyTraceTplWitness *w = TPL_WITNESS(c->tpl, i);
        if (w->op != index) {
            continue;
        }
        _PyTraceRef by = arg_ref(c, &w->by, _PyTRACE_REP_BOOL);
        if (failed(c) || by == _PyTRACE_NO_REF) {
            return refuse(c, "%s's witness has no value", _PyTrace_Ops[op->op].name);
        }
        if (_PyTraceIR_Depend(c->ir, r, by, w->want) < 0) {
            return -1;
        }
        have++;
    }
    if (have != need) {
        return refuse(c, "%s has %d witnesses of %d", _PyTrace_Ops[op->op].name, have, need);
    }
    return 0;
}

static int
expand_op(compiler *c, const _PyTraceTplOp *op)
{
    if (op->op == _PyTRACE_OP_own_ReleaseCallable && c->inlining) {
        return release_callable(c);
    }
    _PyTraceRef args[_PyTRACE_MAX_ARGS + 1];
    int64_t imm;
    int n = op_args(c, op, args, &imm);
    if (n < 0) {
        return -1;
    }
    if (!is_field_op(op->op) && require(c, op->op, args, n) < 0) {
        return -1;
    }
    _PyTraceRef r = _PyTRACE_NO_REF;
    int ruled = frame_rule(c, op, args, n, imm, &r);
    if (ruled < 0) {
        return -1;
    }
    if (ruled) {
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            c->val[op->dst] = r;
        }
        return 0;
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    uint8_t rep = info->cases[0];
    if (op->op == _PyTRACE_OP_own_Close) {
        return close_owner(c, args[0]);
    }
    if (op->op == _PyTRACE_OP_own_Dup) {
        if (uncounted(c, args[0])) {
            r = args[0];
        }
        else {
            r = emit_node(c, _PyTraceB_own_Dup(args[0]), _PyTRACE_REP_WORD,
                          _PyTRACE_OWN_OWNED, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
            pending_add(c, r);
        }
    }
    else {
        if (is_field_op(op->op)) {
            /* A field op's result has its field's rep (_PyTraceIR_Emit) */
            rep = op->rep;
        }
        else if (rep == _PyTRACE_REP_ANY) {
            rep = n ? c->ir->ins[args[0]].rep : _PyTRACE_REP_I64;
        }
        /* The rules that read only the operands answer an impure op before
         * its preparation (a flush, a snapshot): a test its operands' facts
         * decide, the init field its allocator set */
        _PyTraceIns probe = {
            .op = op->op, .rep = _PyTRACE_REP_NONE, .nargs = (uint8_t)n,
            .snap = _PyTRACE_NO_SNAP, .keeper = _PyTRACE_NO_REF,
            .field = is_field_op(op->op) ? op->aux : 0, .imm = imm};
        if (_PyTrace_Ops[op->op].pure && !is_field_op(op->op)) {
            _PyTraceRef keeper;
            uint8_t own = own_of(c, op->dst, rep, &keeper);
            if (own == _PyTRACE_OWN_BORROWED && n && c->ir->ins[args[0]].rep == _PyTRACE_REP_PTR) {
                /* A pure row's borrowed word (val.FromObject) is the
                 * object's, which may be counted: its keeper is the pointer
                 * it views, so an own.Dup of it takes a count */
                keeper = args[0];
            }
            r = emit(c, op->op, _PyTRACE_REP_NONE, own,
                     keeper, _PyTRACE_NO_SNAP, 0, 0, args, n);
        }
        else if ((r = _PyTraceEmit_Try(c->em, &probe, args)) != _PyTRACE_NO_REF) {
        }
        else if (failed(c)) {
            return -1;
        }
        else {
            if (emit_call(c, op->op) < 0) {
                return -1;
            }
            _PyTraceRef keeper;
            uint8_t own = own_of(c, op->dst, rep, &keeper);
            if (op->op == _PyTRACE_OP_obj_LoadField && rep == _PyTRACE_REP_WORD) {
                keeper = n ? args[0] : c->frame;
            }
            uint16_t snap = _PyTRACE_NO_SNAP;
            if (info->ncases > 1 && !is_field_op(op->op)) {
                /* A row whose copy has cases the body does not name (a span
                 * that holds its container): the trace follows case 0, and
                 * the others exit before the word */
                if (c->effect) {
                    return refuse(c, "a guard after the word's effects needs an out-of-line "
                                  "path");
                }
                /* The row takes its spent operands on every case, so the
                 * exits of the others do not close them */
                consume(c, op, args, n);
                snap = snapshot(c, _PyTRACE_SNAP_BEFORE, c->entry->word);
                imm = 0;
            }
            r = emit(c, op->op, _PyTRACE_REP_NONE, own, keeper,
                     snap, is_field_op(op->op) ? op->aux : 0, imm, args, n);
            if (witness(c, op, r) < 0) {
                return -1;
            }
            if (own == _PyTRACE_OWN_OWNED) {
                pending_add(c, r);
            }
            if (effectful(op->op)) {
                c->effect = 1;
            }
        }
        consume(c, op, args, n);
    }
    if (op->dst != _PyTRACE_TPL_NO_VALUE) {
        c->val[op->dst] = r;
        /* A view of a logged operand is that operand for its facts */
        int pos = n ? root_of(c, args[0]) : -1;
        if (pos >= 0 && op->op == _PyTRACE_OP_val_AsObject) {
            add_root(c, r, pos);
        }
    }
    if (failed(c)) {
        return -1;
    }
    if (python_row(op->op) && !_PyTrace_Ops[op->op].pure) {
        return after_call(c, op->op, _PyTRACE_CONT_AT, c->cur_block, c->cur_op + 1, -1,
                          _PyTRACE_NO_REF);
    }
    return 0;
}

static int
expand_view(compiler *c, const _PyTraceTplOp *op)
{
    _PyTraceRef r = arg_ref(c, TPL_ARG(c->tpl, op, 0), _PyTRACE_REP_WORD);
    if (r == _PyTRACE_NO_REF) {
        return -1;
    }
    if (op->rep == _PyTRACE_REP_PTR && c->ir->ins[r].rep == _PyTRACE_REP_WORD) {
        /* A layout's view of an object's word is its pointer */
        int pos = root_of(c, r);
        r = emit_node(c, _PyTraceB_val_AsObject(r), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
                      _PyTRACE_NO_SNAP);
        if (pos >= 0) {
            add_root(c, r, pos);
        }
    }
    c->val[op->dst] = r;
    return failed(c) ? -1 : 0;
}

/* A guarded word that the trace reads when it compiles: a borrow, kept
 * alive while the guards the arm makes against the same feedback hold (the
 * recipe's "alive while the recipe's guards hold") */
static _PyTraceRef
guarded_word(compiler *c, const char *at)
{
    int64_t w = *(const int64_t *)at;
    return emit_node(c, _PyTraceB_trace_Const(w), _PyTRACE_REP_WORD,
                     w == 0 ? _PyTRACE_OWN_UNCOUNTED : _PyTRACE_OWN_BORROWED, _PyTRACE_NO_REF,
                     _PyTRACE_NO_SNAP);
}

static int
expand_fb_load(compiler *c, const _PyTraceTplOp *op)
{
    const _PyTraceTplArg *a = TPL_ARG(c->tpl, op, 0);
    int guarded = op->flags & _PyTRACE_TPL_FB_GUARDED;
    const char *base = NULL;
    if (a->kind == _PyTRACE_TPLARG_FB) {
        base = (const char *)fb_entry(c);
    }
    else if (a->kind == _PyTRACE_TPLARG_VALUE && c->val[a->index] >= REF_RECIPE &&
             c->val[a->index] != _PyTRACE_NO_REF) {
        /* A recipe's field: the value it was made with.  A guarded field
         * holds the address of the entry's guarded word, which is read now,
         * as the feedback is */
        const recipe_t *rec = &c->recipes[c->val[a->index] - REF_RECIPE];
        for (int i = 0; i < rec->n; i++) {
            if (rec->field[i] != op->aux) {
                continue;
            }
            _PyTraceRef r = rec->value[i];
            if (guarded) {
                if (!is_const(c, r)) {
                    return refuse(c, "a recipe's guarded %s is not feedback",
                                  _PyTrace_Fields[op->aux].name);
                }
                r = guarded_word(c, (const char *)(uintptr_t)const_value(c, r));
            }
            c->val[op->dst] = r;
            return failed(c) ? -1 : 0;
        }
        return refuse(c, "a recipe without field %s", _PyTrace_Fields[op->aux].name);
    }
    else if (a->kind == _PyTRACE_TPLARG_VALUE && is_const(c, c->val[a->index])) {
        base = (const char *)(uintptr_t)const_value(c, c->val[a->index]);
    }
    else if (a->kind == _PyTRACE_TPLARG_VALUE && c->val[a->index] != _PyTRACE_NO_REF &&
             c->ir->ins[c->val[a->index]].rep == _PyTRACE_REP_PTR) {
        /* A recipe that a row wrote to a slot: its field, loaded; a guarded
         * field is the word, borrowed while the recipe's guards hold */
        _PyTraceRef slot = c->val[a->index];
        const _PyTraceFieldInfo *f = &_PyTrace_Fields[op->aux];
        uint8_t rep = guarded ? _PyTRACE_REP_WORD : op->rep;
        c->val[op->dst] = emit_node(
            c, _PyTraceB_obj_LoadField(slot, _PyTRACE_NO_REF, op->aux,
                                       f->shape == _PyTRACE_SHAPE_SCALAR ? 0 : -1),
            rep, rep == _PyTRACE_REP_WORD ? _PyTRACE_OWN_BORROWED : _PyTRACE_OWN_NONE,
            rep == _PyTRACE_REP_WORD ? slot : _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        return failed(c) ? -1 : 0;
    }
    if (base == NULL) {
        return refuse(c, "fb.Load of an entry the trace does not know");
    }
    /* Feedback is read once, when the trace compiles: the guards the arm
     * makes against it and the ops that use it see the same values */
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[op->aux];
    const char *p = base + f->offset;
    if (guarded) {
        c->val[op->dst] = guarded_word(c, p);
        return failed(c) ? -1 : 0;
    }
    if (f->shape == _PyTRACE_SHAPE_INLINE) {
        /* An inline field is its address */
        c->val[op->dst] = konst(c, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)p);
        return failed(c) ? -1 : 0;
    }
    int64_t v;
    switch (f->size) {
        case 1: v = f->is_signed ? (int64_t)*(const int8_t *)p
                                 : (int64_t)*(const uint8_t *)p; break;
        case 2: v = f->is_signed ? (int64_t)*(const int16_t *)p
                                 : (int64_t)*(const uint16_t *)p; break;
        case 4: v = f->is_signed ? (int64_t)*(const int32_t *)p
                                 : (int64_t)*(const uint32_t *)p; break;
        case 8: v = *(const int64_t *)p; break;
        default:
            return refuse(c, "fb.Load of %s, %u bytes", f->name, f->size);
    }
    c->val[op->dst] = konst(c, op->rep, v);
    return failed(c) ? -1 : 0;
}

static int
expand_recipe(compiler *c, const _PyTraceTplOp *op)
{
    if (c->nrecipes == MAX_RECIPES || op->nargs / 2 > MAX_RECIPE_FIELDS) {
        return refuse(c, "too many recipes in one word");
    }
    recipe_t *rec = &c->recipes[c->nrecipes];
    rec->n = 0;
    for (int i = 0; i + 1 < op->nargs; i += 2) {
        const _PyTraceTplArg *f = TPL_ARG(c->tpl, op, i);
        int field = (int)c->consts[f->index];
        _PyTraceRef v = arg_ref(c, TPL_ARG(c->tpl, op, i + 1), _PyTrace_Fields[field].rep);
        rec->field[rec->n] = (uint16_t)field;
        rec->value[rec->n++] = v;
    }
    c->val[op->dst] = (_PyTraceRef)(REF_RECIPE + c->nrecipes++);
    return failed(c) ? -1 : 0;
}

/* ---- Case edges ------------------------------------------------------- */

/* The exit of the word that the log took: _PyTRACE_TPLEXIT_TARGET if the
 * next word is a target the word names, _PyTRACE_TPLEXIT_NEXT if it is the
 * word after, else 0 */
/* The words of the instruction being expanded */
static uint32_t
word_length(compiler *c)
{
    return c->tpl->size ? c->tpl->size : (uint32_t)_PyIR_WordLength(c->words[c->entry->word]);
}

static int
logged_exit(compiler *c)
{
    for (int i = 0; i < c->tpl->noperands; i++) {
        if (TPL_OPERAND(c->tpl, i)->kind == _PyTRACE_TPLOPD_TARGET &&
            c->opd[i] == c->next) {
            return _PyTRACE_TPLEXIT_TARGET;
        }
    }
    if (c->next == c->entry->word + word_length(c)) {
        return _PyTRACE_TPLEXIT_NEXT;
    }
    return 0;
}

/* Settle which of n edges from first the log took (§6.3): the only edge
 * that is not a miss (an edge whose every path misses is one), the only one
 * that is not cold, the case trail, or the exit the log took.  Returns the
 * edge's offset from first, or -1. */
static int
settle(compiler *c, int first, int n)
{
    int live = 0, hot = 0, last_live = -1, last_hot = -1, trails = 1;
    for (int i = 0; i < n; i++) {
        const _PyTraceTplEdge *e = TPL_EDGE(c->tpl, first + i);
        if (e->block == _PyTRACE_TPL_NO_BLOCK || e->implicit ||
            e->exits == _PyTRACE_TPLEXIT_MISS) {
            continue;
        }
        live++;
        last_live = i;
        if (e->freq != 2) {
            /* A cold edge (a leaf's raise) has no trail: the trace guards
             * against it whichever case the trail gives */
            hot++;
            last_hot = i;
            trails &= e->trail != _PyTRACE_TPL_NO_TRAIL;
        }
    }
    if (live == 1) {
        return last_live;
    }
    if (hot == 1) {
        return last_hot;
    }
    if (hot > 1 && trails && c->ncases < c->entry->ncases) {
        int t = c->entry->cases[c->ncases++];
        for (int i = 0; i < n; i++) {
            const _PyTraceTplEdge *e = TPL_EDGE(c->tpl, first + i);
            if (e->block != _PyTRACE_TPL_NO_BLOCK && !e->implicit && e->trail == t) {
                return i;
            }
        }
        return -1;
    }
    int exit = logged_exit(c);
    int found = -1;
    for (int i = 0; exit && i < n; i++) {
        const _PyTraceTplEdge *e = TPL_EDGE(c->tpl, first + i);
        if (e->block == _PyTRACE_TPL_NO_BLOCK || e->implicit || !(e->exits & exit)) {
            continue;
        }
        if (found >= 0) {
            return -1;
        }
        found = i;
    }
    return found;
}

/* A test row's result on the logged operands (jit.md 3.2): 0 when a
 * logged fact fails one of its test facts, which are necessary for true; 1
 * when every one holds and the row is declared `decides`, so they are
 * sufficient too; 1 when every fact of one of its sufficient(...) sets
 * holds, and 0 when the sets decide it and each has a fact that fails;
 * else -1, which the log's own case settles or nothing does */
static int fact_holds(const _PyTraceFact *f, int fact, uintptr_t type);

/* A type test of a logged operand (an exact-type test macro's arith.Eq of
 * the operand's Object.type and a constant type): 1 or 0 by the logged
 * type, else -1 (rop_templates.type_tested) */
static int
logged_type_test(compiler *c, _PyTraceRef cond)
{
    if (c->ir->ins[cond].op != _PyTRACE_OP_arith_Eq) {
        return -1;
    }
    _PyTraceV_arith_Eq eq = _PyTraceV_arith_Eq_of(c->ir, cond);
    if (c->ir->ins[eq.a].op != _PyTRACE_OP_obj_LoadField || !is_const(c, eq.b)) {
        return -1;
    }
    _PyTraceV_obj_LoadField load = _PyTraceV_obj_LoadField_of(c->ir, eq.a);
    if (load.field != _PyTRACE_FIELD_Object_type || load.index != _PyTRACE_NO_REF) {
        return -1;
    }
    _PyTraceRef subject = load.obj;
    if (c->ir->ins[subject].op == _PyTRACE_OP_val_AsObject) {
        subject = _PyTraceV_val_AsObject_of(c->ir, subject).v;
    }
    const _PyTraceFact *f = logged_fact_of(c, subject);
    if (f == NULL || f->type == 0) {
        return -1;
    }
    return f->type == (uintptr_t)const_value(c, eq.b);
}

static int
logged_test(compiler *c, _PyTraceRef cond)
{
    const _PyTraceIns *ins = &c->ir->ins[cond];
    const _PyTraceOpInfo *test = test_of(ins->op);
    if (test == NULL) {
        return logged_type_test(c, cond);
    }
    const _PyTraceRef *args = _PyTraceIR_Operands(c->ir, ins);
    int all = 1;
    for (int i = 0; i < test->ntests; i++) {
        const _PyTraceFact *f = logged_fact_of(c, args[test->tests[i].arg]);
        int holds = f == NULL ? -1 : fact_holds(f, test->tests[i].fact,
                                                (uintptr_t)test->tests[i].type);
        if (holds == 0) {
            return 0;
        }
        all &= holds == 1;
    }
    if (all && test->tests_decide) {
        return 1;
    }
    int none = test->nsufficient > 0;
    for (int i = 0; i < test->nsufficient;) {
        int set = test->sufficient[i].set, holds = 1, fails = 0;
        for (; i < test->nsufficient && test->sufficient[i].set == set; i++) {
            const _PyTraceFact *f = logged_fact_of(c, args[test->sufficient[i].arg]);
            for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
                if (test->sufficient[i].facts & _PyTRACE_FACT_BIT(b)) {
                    int v = f == NULL ? -1 : fact_holds(f, b, 0);
                    holds &= v == 1;
                    fails |= v == 0;
                }
            }
        }
        if (holds) {
            return 1;
        }
        none &= fails;
    }
    return none && test->sufficient_decides ? 0 : -1;
}

/* Whether an edge not followed is post-action: its guard cannot resume
 * before the word, and leaves through a continuation (Calls into Python) */
static int
post_action_untaken(compiler *c, int first, int n, int chosen)
{
    for (int i = 0; i < n; i++) {
        const _PyTraceTplEdge *e = TPL_EDGE(c->tpl, first + i);
        if (i != chosen && !e->implicit && e->resume) {
            return 1;
        }
    }
    return 0;
}

/* Take edge e with payload: bind the target block's parameters */
static int
take_edge(compiler *c, int edge, _PyTraceRef payload, int *block)
{
    const _PyTraceTplEdge *e = TPL_EDGE(c->tpl, edge);
    if (e->block == _PyTRACE_TPL_NO_BLOCK) {
        return refuse(c, "the logged path misses to the generic arm");
    }
    const _PyTraceTplBlock *b = TPL_BLOCK(c->tpl, e->block);
    int npayload = b->nparams - e->nargs;
    _PyTraceRef bound[_PyTRACE_TPL_MAX_VALUES];
    for (int i = 0; i < e->nargs; i++) {
        int p = TPL_PARAM(c->tpl, b, npayload + i);
        const _PyTraceTplArg *a = TPL_EDGE_ARG(c->tpl, e, i);
        if (a->kind == _PyTRACE_TPLARG_VALUE && c->val[a->index] >= REF_RECIPE &&
            c->val[a->index] != _PyTRACE_NO_REF) {
            bound[i] = c->val[a->index];
            continue;
        }
        bound[i] = arg_ref(c, a, _PyTRACE_TPLV_REP(TPL_VALUE(c->tpl, p)));
    }
    if (npayload > 2) {
        return refuse(c, "an edge with %d payload words", npayload);
    }
    if (npayload >= 1) {
        if (payload == _PyTRACE_NO_REF) {
            return refuse(c, "an edge with a payload from an op without one");
        }
        c->val[TPL_PARAM(c->tpl, b, 0)] = payload;
    }
    if (npayload == 2 && c->val[TPL_PARAM(c->tpl, b, 1)] == _PyTRACE_NO_REF) {
        /* expand_cases loaded the second word from the out slot */
        return refuse(c, "an edge with a second payload word the op did not give");
    }
    for (int i = 0; i < e->nargs; i++) {
        c->val[TPL_PARAM(c->tpl, b, npayload + i)] = bound[i];
    }
    *block = e->block;
    return failed(c) ? -1 : 0;
}

static int
expand_branch(compiler *c, const _PyTraceTplOp *op, int *block)
{
    _PyTraceRef cond = arg_ref(c, TPL_ARG(c->tpl, op, 0), _PyTRACE_REP_BOOL);
    if (failed(c)) {
        return -1;
    }
    int chosen = -1, guard = 0;
    if (is_const(c, cond)) {
        chosen = const_value(c, cond) ? 0 : 1;
    }
    else if (_PyTraceEmit_GuardKnown(c->em, cond) >= 0) {
        /* The guard rule's: a branch on a Bool the trace has proven */
        chosen = _PyTraceEmit_GuardKnown(c->em, cond) ? 0 : 1;
    }
    else {
        int truth = truth_of(c, cond);
        chosen = truth >= 0 ? !truth : -1;
        guard = 1;
    }
    if (chosen >= 0 && TPL_EDGE(c->tpl, op->aux)->trail != _PyTRACE_TPL_NO_TRAIL) {
        /* A branch on a leaf's payload logged its edge: the trace takes
         * the logged case whichever way it settles the branch */
        if (c->ncases >= c->entry->ncases ||
            c->entry->cases[c->ncases++] != TPL_EDGE(c->tpl, op->aux + chosen)->trail) {
            return refuse(c, "the trace settles a branch the log took the other way");
        }
    }
    /* After the proofs (a constant, a guarded or known condition), the
     * source the template declares for the branch (check_contract): the
     * condition's deciding facts on the logged operands, or the log's edge */
    if (chosen < 0 && TPL_EDGE(c->tpl, op->aux)->settle == _PyTRACE_SETTLE_FACTS) {
        int t = logged_test(c, cond);
        chosen = t < 0 ? -1 : !t;
    }
    else if (chosen < 0) {
        chosen = settle(c, op->aux, 2);
    }
    if (chosen < 0) {
        return refuse(c, "the case edge at block %u is not settled by the log",
                      (unsigned)(op - TPL_OP(c->tpl, 0)));
    }
    if (guard) {
        int cont = (c->python && c->effect) || post_action_untaken(c, op->aux, 2, chosen);
        if (guard_with(c, cond, chosen == 0, cont) < 0) {
            return -1;
        }
    }
    return take_edge(c, op->aux + chosen, _PyTRACE_NO_REF, block);
}

static int
expand_cases(compiler *c, const _PyTraceTplOp *op, int *block)
{
    _PyTraceRef args[_PyTRACE_MAX_ARGS + 1];
    int64_t imm, index, value;
    int n = op_args(c, op, args, &imm);
    if (n < 0 || require(c, op->op, args, n) < 0) {
        return -1;
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    _PyTraceRef payload = _PyTRACE_NO_REF;
    int chosen;
    if (_PyTraceEmit_FoldCases(c->em, op->op, args, n, &index, &value)) {
        chosen = (int)index;
        if (chosen < 0 || chosen >= op->flags) {
            return refuse(c, "%s folds to case %d", info->name, chosen);
        }
        payload = konst(c, info->cases[chosen < info->ncases ? chosen : 0], value);
    }
    else {
        chosen = settle(c, op->aux, op->flags);
        if (chosen < 0) {
            return refuse(c, "the cases of %s are not settled by the log", info->name);
        }
        if (chosen >= info->ncases) {
            return refuse(c, "%s has no case %d", info->name, chosen);
        }
        /* A row that runs Python, and a call after one, after the word's
           effects or with a post-action case it does not follow, leave by
           the cases they do not follow through a continuation (Calls into
           Python) */
        int python = python_row(op->op);
        int post = post_action_untaken(c, op->aux, op->flags, chosen);
        int returned = python || ((c->python || c->effect || post) &&
                                  info->lowering == _PyTRACE_LOWER_CALL);
        /* A continuation reads the second payload word of a case not
           followed from the out slot; any other exit has the first only */
        if (info->out_size && !info->struct_size && !(returned && info->ncases > 1) &&
            second_unfollowed(c, op->aux, op->flags, chosen)) {
            return refuse(c, "a case of %s not followed has a second payload word",
                          info->name);
        }
        if (post && !returned) {
            return refuse(c, "a post-action case not taken of %s, which is not a call",
                          info->name);
        }
        if (emit_call(c, op->op) < 0) {
            return -1;
        }
        uint16_t snap = _PyTRACE_NO_SNAP;
        if (info->ncases > 1 && returned) {
            snap = cont_snapshot(c, _PyTRACE_CONT_RETURNED, c->cur_block, c->cur_op, chosen,
                                 _PyTRACE_NO_REF);
        }
        else if (info->ncases > 1) {
            if (c->effect) {
                return refuse(c, "a guard after the word's effects needs an out-of-line path");
            }
            /* The row takes its spent operands on every case (a leaf's
             * `spends`), so the exit of a case it does not follow does not
             * close them again */
            consume(c, op, args, n);
            snap = snapshot(c, _PyTRACE_SNAP_BEFORE, c->entry->word);
        }
        if (failed(c)) {
            return -1;
        }
        /* The payload's value: the followed edge's target's first parameter */
        const _PyTraceTplEdge *e = TPL_EDGE(c->tpl, op->aux + chosen);
        int pvalue = _PyTRACE_TPL_NO_VALUE;
        if (e->block != _PyTRACE_TPL_NO_BLOCK) {
            const _PyTraceTplBlock *b = TPL_BLOCK(c->tpl, e->block);
            if (b->nparams > e->nargs) {
                pvalue = TPL_PARAM(c->tpl, b, 0);
            }
        }
        uint8_t rep = info->cases[chosen];
        _PyTraceRef keeper;
        uint8_t own = own_of(c, pvalue, rep, &keeper);
        payload = emit(c, op->op, _PyTRACE_REP_NONE, own, keeper, snap, 0, chosen,
                       args, n);
        if (witness(c, op, payload) < 0) {
            return -1;
        }
        if (own == _PyTRACE_OWN_OWNED) {
            pending_add(c, payload);
        }
        consume(c, op, args, n);
        if (effectful(op->op)) {
            c->effect = 1;
        }
        if (info->new_frame && chosen == 0 && c->inlining) {
            /* A binder's frame (push_plan): the arguments it bound are in
             * the frame's slots, which the callee's reads load */
            c->push_frame = payload;
            c->push_bound = 1;
            c->npush = 0;
            binder_took_operands(c);
        }
        if (pvalue == _PyTRACE_TPL_NO_VALUE) {
            payload = _PyTRACE_NO_REF;
        }
        if (e->block != _PyTRACE_TPL_NO_BLOCK &&
            TPL_BLOCK(c->tpl, e->block)->nparams - e->nargs == 2) {
            /* The second payload word, from the out slot, before a
             * continuation after the call captures it (cont_edge) */
            int p1 = TPL_PARAM(c->tpl, TPL_BLOCK(c->tpl, e->block), 1);
            _PyTraceRef keeper;
            c->val[p1] = second_word(c, own_of(c, p1, _PyTRACE_REP_WORD, &keeper));
            if (failed(c)) {
                return -1;
            }
        }
        if (python && after_call(c, op->op, _PyTRACE_CONT_CASE, c->cur_block, c->cur_op, chosen,
                                 payload) < 0) {
            return -1;
        }
    }
    if (failed(c)) {
        return -1;
    }
    return take_edge(c, op->aux + chosen, payload, block);
}

/* ---- Words ------------------------------------------------------------ */

/* The trace's value for a home operand of frame.Publish, or -1 for a home
 * the word's flags make a local, which a publish does not spend */
static int
publish_slot(compiler *c, int operand)
{
    return c->opd_local[operand] ? -1 : (int)c->opd[operand];
}

/* The next entry's tag classes of the homes this word wrote agree with the
 * kinds of the values the trace wrote there: an overflow or a NaN that the
 * log took shows as a boxed destination (§6.3) */
static int
check_destinations(compiler *c)
{
    if (c->knext >= c->log->nentries || c->nwrote == 0) {
        return 0;
    }
    const _PyTraceLogEntry *next = &c->log->entries[c->knext];
    const _PyTraceTpl *t = template_of(next->arm);
    if (t != NULL && t->noperands == 0 && t->ncands > 0) {
        /* A generic arm's template is not walked: its candidates share its
         * operands (rop_record.candidate_arms) */
        t = template_of(_PyTrace_TplCandidates[t->cands]);
    }
    if (t == NULL) {
        return 0;
    }
    const _PyIRWord *w = &c->words[next->word];
    for (int i = 0; i < next->nfacts; i++) {
        int kind = tag_kind(next->facts[i].tag);
        if (kind == _PyTRACE_KIND_ANY) {
            continue;
        }
        for (int j = 0; j < t->noperands; j++) {
            const _PyTraceTplOperand *o = TPL_OPERAND(t, j);
            if (o->kind != _PyTRACE_TPLOPD_HOME || o->part != 0 ||
                o->position != next->facts[i].operand) {
                continue;
            }
            int slot = (int)(field_bits(w, o->offset, o->bits) + o->part);
            for (int m = 0; m < c->nwrote; m++) {
                if (c->wrote[m] != slot) {
                    continue;
                }
                /* An immortal object (None returned to __init__'s shim) is
                 * an object's tag class */
                uint8_t have = home_kind(c, c->home[slot]);
                if (have == _PyTRACE_KIND_IMMORTAL && kind == _PyTRACE_KIND_OBJECT) {
                    continue;
                }
                if (have != _PyTRACE_KIND_ANY && have != kind) {
                    return refuse(c, "the next entry's tag class of slot %d is not the "
                                  "kind the trace writes there (the log took an overflow "
                                  "or NaN path)", slot);
                }
            }
        }
    }
    return 0;
}

/* The call's operand temporaries, all but the home of operand op->aux,
   are taken, then closed last first (_PyRop_SpendArgs) */
static int
spend_args(compiler *c, const _PyTraceTplOp *op)
{
    const _PyIRWord *head = &c->words[c->entry->word];
    int kept = op->aux == _PyTRACE_TPL_NO_VALUE ? -1 : (int)c->opd[op->aux];
    int operands = _PyIR_CallSlotOperands(head[0]);
    _PyTraceRef owners[_PyTRACE_MAX_ARGS * 4];
    int taken = 0;
    for (int w = 1, left = operands; left > 0; w++, left -= IR_OPERANDS_PER_WORD) {
        _PyIRWord ops = head[w];
        uint64_t homes = ops >> 16;
        int count = Py_MIN(left, IR_OPERANDS_PER_WORD);
        for (int k = 0; k < count; k++, homes >>= 12) {
            int slot = (int)(homes & IR_FIELD_MAX);
            if (slot == kept || (ops & (IR_F_LOCAL_A << k))) {
                continue;
            }
            if (taken == (int)Py_ARRAY_LENGTH(owners)) {
                return refuse(c, "a call of more than %d temporaries", taken);
            }
            _PyTraceRef r = read_slot(c, slot, 0);
            if (failed(c)) {
                return -1;
            }
            if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
                return refuse(c, "a take of a home the trace does not own");
            }
            pending_add(c, r);
            set_home(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
            owners[taken++] = r;
        }
    }
    c->effect = 1;
    while (taken > 0) {
        if (close_owner(c, owners[--taken]) < 0) {
            return -1;
        }
    }
    return 0;
}

/* Expand the word's template from block on */
static int
expand_from(compiler *c, int block)
{
    const _PyTraceTpl *t = c->tpl;
    for (int i = 0; i < t->nvalues; i++) {
        c->val[i] = _PyTRACE_NO_REF;
    }
    c->nrecipes = c->nroots = c->npending = c->nwrote = c->nitems_old = 0;
    c->effect = c->published = c->ncases = c->python = c->returned = 0;
    c->push_frame = _PyTRACE_NO_REF;
    c->npush = 0;
    decode_operands(c);
    for (;;) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, block);
        int next = -1;
        for (int i = 0; i < b->nops && next < 0; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            c->ir->loc = LOC(c->k, c->tpl, op->loc);
            c->cur_block = block;
            c->cur_op = i;
            int status = 0;
            switch (op->code) {
                case _PyTRACE_TPL_OP:
                    status = expand_op(c, op);
                    break;
                case _PyTRACE_TPL_CONST:
                    c->val[op->dst] = arg_ref(c, TPL_ARG(t, op, 0), op->rep);
                    break;
                case _PyTRACE_TPL_VIEW:
                    status = expand_view(c, op);
                    break;
                case _PyTRACE_TPL_USE: {
                    _PyTraceRef r = read_home(c, op->aux);
                    c->val[op->dst] = r;
                    add_root(c, r, TPL_OPERAND(t, op->aux)->position);
                    break;
                }
                case _PyTRACE_TPL_TAKE: {
                    _PyTraceRef r = read_home(c, op->aux);
                    if (failed(c)) {
                        return -1;
                    }
                    if (c->opd_local[op->aux]) {
                        /* A local keeps its binding: the word takes a count
                         * of its own */
                        if (!uncounted(c, r)) {
                            _PyTraceRef h = r;
                            r = emit_node(c, _PyTraceB_own_Dup(h), _PyTRACE_REP_WORD,
                                          _PyTRACE_OWN_OWNED, _PyTRACE_NO_REF,
                                          _PyTRACE_NO_SNAP);
                            pending_add(c, r);
                        }
                    }
                    else {
                        /* A temporary gives its own */
                        if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
                            status = refuse(c, "a take of a home the trace does not own");
                            break;
                        }
                        pending_add(c, r);
                        set_home(c, (int)c->opd[op->aux], konst(c, _PyTRACE_REP_WORD, 0));
                        c->effect = 1;
                    }
                    c->val[op->dst] = r;
                    break;
                }
                case _PyTRACE_TPL_EVICT: {
                    /* The owner of a local, which the word leaves vacant */
                    _PyTraceRef r = read_home(c, op->aux);
                    if (failed(c)) {
                        return -1;
                    }
                    if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
                        status = refuse(c, "a take of a home the trace does not own");
                        break;
                    }
                    pending_add(c, r);
                    set_home(c, (int)c->opd[op->aux], konst(c, _PyTRACE_REP_WORD, 0));
                    c->val[op->dst] = r;
                    c->effect = 1;
                    break;
                }
                case _PyTRACE_TPL_FB_LOAD:
                    status = expand_fb_load(c, op);
                    break;
                case _PyTRACE_TPL_RECIPE:
                    status = expand_recipe(c, op);
                    break;
                case _PyTRACE_TPL_HOME_WRITE: {
                    const _PyTraceTplArg *a = TPL_ARG(t, op, 0);
                    _PyTraceRef r = arg_ref(c, a, _PyTRACE_REP_WORD);
                    if (failed(c)) {
                        return -1;
                    }
                    /* An inline number holds no count: a borrow of it is its
                     * value, which own.Dup of it returns as it is */
                    if (c->ir->ins[r].rep != _PyTRACE_REP_WORD ||
                        (c->ir->ins[r].own == _PyTRACE_OWN_BORROWED && !uncounted(c, r))) {
                        status = refuse(c, "a home written with a borrow");
                        break;
                    }
                    pending_remove(c, r);
                    set_home(c, (int)c->opd[op->aux], r);
                    c->effect = 1;
                    break;
                }
                case _PyTRACE_TPL_HOME_TAKE: {
                    int slot = publish_slot(c, op->aux);
                    if (slot < 0) {
                        break;
                    }
                    _PyTraceRef r = read_home(c, op->aux);
                    if (failed(c)) {
                        return -1;
                    }
                    if (!uncounted(c, r) && c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
                        status = refuse(c, "a take of a home the trace does not own");
                        break;
                    }
                    pending_add(c, r);
                    set_home(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
                    c->val[op->dst] = r;
                    c->effect = 1;
                    break;
                }
                case _PyTRACE_TPL_HOME_CLEAR: {
                    int slot = publish_slot(c, op->aux);
                    if (slot >= 0) {
                        set_home(c, slot, konst(c, _PyTRACE_REP_WORD, 0));
                        c->effect = 1;
                    }
                    break;
                }
                case _PyTRACE_TPL_HOME_OLD: {
                    _PyTraceRef r = read_home(c, op->aux);
                    if (failed(c)) {
                        return -1;
                    }
                    if (!uncounted(c, r) &&
                        c->ir->ins[r].own != _PyTRACE_OWN_OWNED) {
                        status = refuse(c, "a write of a home the trace does not own");
                        break;
                    }
                    pending_add(c, r);
                    c->val[op->dst] = r;
                    break;
                }
                case _PyTRACE_TPL_POINT:
                    c->published = 1;
                    c->effect = 1;
                    break;
                case _PyTRACE_TPL_CLOSE: {
                    const _PyTraceTplArg *a = TPL_ARG(t, op, 0);
                    if (a->kind == _PyTRACE_TPLARG_VALUE &&
                        c->val[a->index] == _PyTRACE_NO_REF) {
                        break;      // a local's home, which the publish did not take
                    }
                    _PyTraceRef r = arg_ref(c, a, _PyTRACE_REP_WORD);
                    status = failed(c) ? -1 : close_owner(c, r);
                    break;
                }
                case _PyTRACE_TPL_ARGS_SPEND:
                    status = spend_args(c, op);
                    break;
                case _PyTRACE_TPL_RETIRE:
                    status = refuse(c, "the logged path retires a failed call's sources");
                    break;
                case _PyTRACE_TPL_COUNT:
                    c->val[op->dst] = konst(c, _PyTRACE_REP_SIZE, (int64_t)c->opd[op->aux]);
                    break;
                case _PyTRACE_TPL_SLOT:
                    c->val[op->dst] = konst(c, _PyTRACE_REP_I64, (int64_t)c->opd[op->aux]);
                    break;
                case _PyTRACE_TPL_TAKE_RANGE:
                    status = expand_take_range(c, op);
                    break;
                case _PyTRACE_TPL_PUBLISH_ITEMS:
                    status = expand_publish_items(c, op);
                    break;
                case _PyTRACE_TPL_MOVE_HOMES:
                    status = expand_move_homes(c, op, 0);
                    break;
                case _PyTRACE_TPL_COPY_HOMES:
                    status = expand_move_homes(c, op, 1);
                    break;
                case _PyTRACE_TPL_TAKE_HOMES:
                    status = expand_take_homes(c, op);
                    break;
                case _PyTRACE_TPL_CLOSE_ITEMS:
                    status = expand_close_items(c);
                    break;
                case _PyTRACE_TPL_UNSUPPORTED:
                    status = refuse(c, "%s", _PyTrace_TplStrings[op->aux]);
                    break;
                case _PyTRACE_TPL_CHECK: {
                    _PyTraceRef cond = arg_ref(c, TPL_ARG(t, op, 0), _PyTRACE_REP_BOOL);
                    status = failed(c) ? -1 : guard(c, cond, 1);
                    break;
                }
                case _PyTRACE_TPL_BRANCH:
                    status = expand_branch(c, op, &next);
                    break;
                case _PyTRACE_TPL_CASES:
                    status = expand_cases(c, op, &next);
                    break;
                case _PyTRACE_TPL_GOTO:
                    status = take_edge(c, op->aux, _PyTRACE_NO_REF, &next);
                    break;
                case _PyTRACE_TPL_EXIT: {
                    uint32_t to;
                    if (op->aux == _PyTRACE_TPL_EXIT_ENTER) {
                        _PyTraceRef f = arg_ref(c, TPL_ARG(t, op, 0), _PyTRACE_REP_PTR);
                        int dst = (int)c->opd[TPL_ARG(t, op, 1)->index];
                        return failed(c) ? -1 : enter_callee(c, f, dst);
                    }
                    if (op->aux == _PyTRACE_TPL_EXIT_RETURN) {
                        _PyTraceRef to_frame = arg_ref(c, TPL_ARG(t, op, 0), _PyTRACE_REP_PTR);
                        _PyTraceRef head = arg_ref(c, TPL_ARG(t, op, 1), _PyTRACE_REP_PTR);
                        if (failed(c)) {
                            return -1;
                        }
                        if (!c->returned || to_frame != c->frame || !is_const(c, head)) {
                            return refuse(c, "a return the trace did not inline");
                        }
                        to = (uint32_t)((const _PyIRWord *)(uintptr_t)const_value(c, head)
                                        - c->words);
                    }
                    else if (op->aux == 0) {
                        to = c->entry->word + word_length(c);
                    }
                    else if (op->aux == 1) {
                        to = (uint32_t)c->opd[TPL_ARG(t, op, 0)->index];
                    }
                    else if (op->aux == _PyTRACE_TPL_EXIT_RAISE) {
                        return refuse(c, "the logged path raises");
                    }
                    else if (op->aux == _PyTRACE_TPL_EXIT_REDIRECT) {
                        return refuse(c, "the logged path redirects the frame");
                    }
                    else {
                        return refuse(c, "%s", _PyTrace_TplStrings[op->flags]);
                    }
                    if (to != c->next) {
                        return refuse(c, "the template leaves at w%u, the log at w%u",
                                      (unsigned)to, (unsigned)c->next);
                    }
                    if (c->npending) {
                        return refuse(c, "%d owners left at the word's end", c->npending);
                    }
                    return check_destinations(c);
                }
                case _PyTRACE_TPL_MISS:
                    return refuse(c, "the logged path misses to the generic arm");
                default:
                    return refuse(c, "template op %u", op->code);
            }
            if (status < 0 || failed(c)) {
                return -1;
            }
        }
        if (next < 0) {
            return refuse(c, "block %d has no terminator", block);
        }
        block = next;
    }
}

/* Whether a loop-carried home's phi is of an unboxed rep: its word is of
 * that rep's kind at the entry and the iteration leaves a value of that rep
 * in it (jit.md 4.6); the rep, or NULL for a word phi */
static const _PyTraceRepInfo *
phi_rep(compiler *c, int slot)
{
    const _PyTraceRepInfo *ri = _PyTraceIR_RepOfKind(tag_kind(c->tag[slot]));
    return ri != NULL && c->back_rep[slot] == ri->rep ? ri : NULL;
}

/* At the peeled iteration's end: the value each loop-carried home takes
 * into its phi (in c->phi until the phis exist), in the phi's rep and with
 * the kind the entry guarded, as the backedge converts a back value */
static int
carry_entries(compiler *c)
{
    for (int slot = 0; slot < c->nslots; slot++) {
        c->phi[slot] = _PyTRACE_NO_REF;
        if (!c->written[slot] || c->cleared[slot]) {
            continue;
        }
        _PyTraceRef v = c->home[slot];
        const _PyTraceRepInfo *ri = phi_rep(c, slot);
        if (ri != NULL) {
            if (c->ir->ins[v].rep == _PyTRACE_REP_WORD) {
                if (kind_of(c, v) != ri->kind &&
                    kind_guard(c, v, ri->kind, c->entry->word) < 0) {
                    return -1;
                }
                v = emit_pure(c, ri->unbox, _PyTRACE_REP_NONE, _PyTRACE_OWN_NONE, 0, 0, &v, 1);
            }
            if (failed(c)) {
                return -1;
            }
            if (c->ir->ins[v].rep != ri->rep) {
                return refuse(c, "slot %d's value at the peeled iteration's end is not of "
                              "its phi's rep", slot);
            }
            c->phi[slot] = v;
            continue;
        }
        v = word_of(c, v);
        int kind = tag_kind(c->tag[slot]);
        if (kind != _PyTRACE_KIND_ANY && kind_of(c, v) != kind &&
            kind_guard(c, v, kind, c->entry->word) < 0) {
            return -1;
        }
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, v) && c->ir->ins[v].own != _PyTRACE_OWN_OWNED) {
            return refuse(c, "slot %d carries a borrow into the loop", slot);
        }
        c->phi[slot] = v;
    }
    return 0;
}

/* The backedge word: the loop's poll (trace.PollGuard) and, at the log's
 * end, the phis' backedge values with the kind guards they need, or at the
 * peeled iteration's end their entry values */
static int
expand_backedge(compiler *c, int last)
{
    if (!last || c->side) {
        if (c->analysis) {
            return 0;
        }
        uint16_t snap = snapshot(c, _PyTRACE_SNAP_BEFORE, c->entry->word);
        emit_node(c, _PyTraceB_trace_PollGuard(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, snap);
        return failed(c) ? -1 : 0;
    }
    if (c->next != c->log->header) {
        return refuse(c, "the loop does not close at its header");
    }
    if (c->analysis) {
        return 0;
    }
    for (int slot = 0; slot < c->nslots; slot++) {
        if (c->cleared[slot] && !(is_const(c, c->home[slot]) &&
                                  const_value(c, c->home[slot]) == 0)) {
            return refuse(c, "slot %d is not NULL at the iteration's end", slot);
        }
    }
    if (c->peeling) {
        if (carry_entries(c) < 0) {
            return -1;
        }
        uint16_t snap = snapshot(c, _PyTRACE_SNAP_BEFORE, c->entry->word);
        emit_node(c, _PyTraceB_trace_PollGuard(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, snap);
        return failed(c) ? -1 : 0;
    }
    for (int slot = 0; slot < c->nslots; slot++) {
        _PyTraceRef phi = c->phi[slot];
        if (phi == _PyTRACE_NO_REF) {
            continue;
        }
        _PyTraceRef back = c->home[slot];
        const _PyTraceRepInfo *ri = _PyTraceIR_RepInfo(c->ir->ins[phi].rep);
        if (ri != NULL) {
            /* An unboxed phi: a word back value (a home a flush
             * committed, or one written with a word of another producer)
             * is guarded to the rep's kind and unboxed */
            if (c->ir->ins[back].rep == _PyTRACE_REP_WORD) {
                if (kind_of(c, back) != ri->kind &&
                    kind_guard(c, back, ri->kind, c->entry->word) < 0) {
                    return -1;
                }
                back = emit_pure(c, ri->unbox, _PyTRACE_REP_NONE, _PyTRACE_OWN_NONE, 0, 0,
                                 &back, 1);
            }
            if (failed(c)) {
                return -1;
            }
            if (c->ir->ins[back].rep != ri->rep) {
                return refuse(c, "slot %d's value at the backedge is not of its phi's rep",
                              slot);
            }
            _PyTraceIR_SetPhiBack(c->ir, phi, back);
            continue;
        }
        back = word_of(c, back);
        /* kind_guard emits, which may move c->ir->ins: read the phi first.
         * The phi's kind is what holds at the loop's head, its entry
         * value's tag class */
        uint8_t phi_kind = (uint8_t)_PyTraceFacts_Kind(_PyTraceEmit_Facts(c->em), phi, phi + 1);
        uint8_t phi_own = c->ir->ins[phi].own;
        if (phi_kind != _PyTRACE_KIND_ANY && kind_of(c, back) != phi_kind) {
            if (kind_guard(c, back, phi_kind, c->entry->word) < 0) {
                return -1;
            }
        }
        if (phi_own == _PyTRACE_OWN_OWNED && !uncounted(c, back) &&
            c->ir->ins[back].own != _PyTRACE_OWN_OWNED) {
            return refuse(c, "slot %d carries a borrow round the loop", slot);
        }
        _PyTraceIR_SetPhiBack(c->ir, phi, back);
    }
    uint16_t snap = snapshot(c, _PyTRACE_SNAP_BEFORE, c->entry->word);
    emit_node(c, _PyTraceB_trace_PollGuard(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, snap);
    return failed(c) ? -1 : 0;
}

/* The facts of a logged operand: whether fact holds of it, 1 or 0, or -1
 * for a fact the log does not record (a double's NaN, a str's layout).  A
 * versioned fact is of the type at the logged version: a trace that relies
 * on one still runs the leaf that tests it, which fails once the type
 * changes */
static int
fact_holds(const _PyTraceFact *f, int fact, uintptr_t type)
{
    int tag = f->tag;
    int object = tag == _PyTrace_TAG_IMMORTAL || tag == _PyTrace_TAG_OBJECT;
    switch (fact) {
        case _PyTRACE_FACT_INLINE_INT: return tag == _PyTrace_TAG_INT;
        case _PyTRACE_FACT_INLINE_FLOAT: return tag == _PyTrace_TAG_FLOAT;
        case _PyTRACE_FACT_INLINE_NUMBER:
            return tag == _PyTrace_TAG_INT || tag == _PyTrace_TAG_FLOAT;
        case _PyTRACE_FACT_OBJECT: return object;
        case _PyTRACE_FACT_TAGGED_INDEX: return tag == _PyTrace_TAG_INDEX;
        case _PyTRACE_FACT_PRESENT:
            return tag != _PyTrace_TAG_NULL && tag != _PyTrace_TAG_ABSENT;
        case _PyTRACE_FACT_EXACT_ANY_SET:
            return object && (f->type == (uintptr_t)&PySet_Type ||
                              f->type == (uintptr_t)&PyFrozenSet_Type);
        case _PyTRACE_FACT_EXACT_ANY_DICT:
            return object && (f->type == (uintptr_t)&PyDict_Type ||
                              f->type == (uintptr_t)&PyFrozenDict_Type);
        case _PyTRACE_FACT_EXACT:
            return object ? f->type == type
                   : tag == _PyTrace_TAG_INT ? type == (uintptr_t)&PyLong_Type
                   : tag == _PyTrace_TAG_FLOAT ? type == (uintptr_t)&PyFloat_Type
                   : 0;
    }
    if (_PyTrace_Facts[fact].versioned) {
        /* A fact of the type at the logged version, which the recorder
         * decided */
        return object && ((f->versioned >> fact) & 1);
    }
    return -1;
}

/* Whether candidate t of a generic word stands in for it on the logged
 * path (§6.3, trace-local specialization): its member and the slot classes
 * it fixes are the word's, it reads no feedback (its admission is by tag
 * tests alone), its admission facts decide its guards (t->decided: every
 * guard of its entry is a deciding test of what the log records), and the
 * logged facts satisfy every one (_PyTrace_TplAdmits).  A fact the log
 * lacks does not admit: the generic word stays, which is right for every
 * operand. */
static int
admits(compiler *c, const _PyTraceTpl *t)
{
    if (!t->decided) {
        return 0;
    }
    const _PyIRWord *w = &c->words[c->entry->word];
    for (int i = 0; i < t->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        if (o->kind == _PyTRACE_TPLOPD_FB) {
            return 0;
        }
        if (o->kind == _PyTRACE_TPLOPD_HOME && o->local && o->flag &&
            (int)((w[0] >> o->flag) & 1) != (o->local == 1)) {
            return 0;
        }
    }
    if (t->member != 0xFF) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, t->member);
        if ((int64_t)field_bits(w, o->offset, o->bits) != c->consts[t->member_value]) {
            return 0;
        }
    }
    /* The required admits (group 0), then each group of alternatives,
     * which the generator writes in order: a group holds when every admit
     * of one of its alternatives does */
    int group = 0, alt = 0, alt_holds = 1, group_holds = 0;
    for (int i = 0; i < t->nadmits; i++) {
        const _PyTraceTplAdmit *a = &_PyTrace_TplAdmits[t->admits + i];
        if (a->group != group || a->alt != alt) {
            group_holds |= alt_holds;
            if (a->group != group) {
                if (group != 0 && !group_holds) {
                    return 0;
                }
                group_holds = 0;
            }
            group = a->group;
            alt = a->alt;
            alt_holds = 1;
        }
        int holds = -1;
        for (int m = 0; m < c->entry->nfacts && holds < 0; m++) {
            const _PyTraceFact *f = &c->entry->facts[m];
            if (f->operand == a->position) {
                holds = fact_holds(f, a->fact, (uintptr_t)a->type);
            }
        }
        if (holds != 1 && group == 0) {
            return 0;
        }
        alt_holds &= holds == 1;
    }
    return group == 0 || group_holds || alt_holds;
}

/* Whether the logged facts do not contradict t's admission facts: a word
 * that holds t's arm and whose facts fail them missed (template_for_entry) */
static int
facts_admit(compiler *c, const _PyTraceTpl *t)
{
    for (int i = 0; i < t->nadmits; i++) {
        const _PyTraceTplAdmit *a = &_PyTrace_TplAdmits[t->admits + i];
        if (a->group != 0) {
            /* An alternative is sufficient, not necessary */
            continue;
        }
        for (int m = 0; m < c->entry->nfacts; m++) {
            const _PyTraceFact *f = &c->entry->facts[m];
            if (f->operand == a->position && !fact_holds(f, a->fact, (uintptr_t)a->type)) {
                return 0;
            }
        }
    }
    return 1;
}

/* The template of the generic arm of handler's family (the arm with
 * candidates), or NULL */
static const _PyTraceTpl *
generic_template(int handler)
{
    int family = _PyRop_Arms[handler - ROP_FIRST_HANDLER].family;
    for (int i = 0; i < ROP_NUM_ARMS; i++) {
        if (_PyRop_Arms[i].family == family && _PyTrace_Templates[i].ncands > 0) {
            return &_PyTrace_Templates[i];
        }
    }
    return NULL;
}

/* A bound arm's template for the binding that the word's entry holds
 * (rop_bind.bound_variant): the arm with the binding's body in place of its
 * call.Bound<n>.  The entry's binding and definition are read now, as the
 * template reads them, so its guard on the callee's definition is the
 * binding's.  t itself when the arm is not bound or the variant is not
 * traceable: it calls the body through the binding.  A word that adapted
 * after the log holds another arm's entry: refused. */
static const _PyTraceTpl *
bound_template(compiler *c, const _PyTraceTpl *t)
{
    int handler = ROP_FIRST_HANDLER + (int)(t - _PyTrace_Templates);
    const _PyIRWord *w = &c->words[c->entry->word];
    const _PyFbCall *fb = NULL;
    for (int i = 0; i < _PyTRACE_TPL_NBOUND; i++) {
        if (_PyTrace_BoundTemplates[i].handler != handler) {
            continue;
        }
        if (fb == NULL) {
            if ((int)IR_HANDLER(w[0]) != handler) {
                (void)refuse(c, "the bound word adapted after the log");
                return NULL;
            }
            for (int j = 0; j < t->noperands && fb == NULL; j++) {
                const _PyTraceTplOperand *o = TPL_OPERAND(t, j);
                if (o->kind == _PyTRACE_TPLOPD_FB) {
                    uint32_t k = (uint32_t)field_bits(w, o->offset, o->bits);
                    fb = (const _PyFbCall *)_PyIR_FbEntry(c->words, k);
                }
            }
            if (fb == NULL || fb->bound.binding == NULL) {
                return t;
            }
        }
        if (_PyTrace_BoundTemplates[i].binding == fb->bound.binding->id) {
            const _PyTraceTpl *v = &_PyTrace_Templates[_PyTrace_BoundTemplates[i].slot];
            return v->traceable ? v : t;
        }
    }
    return t;
}

/* The template to expand for the logged word: its arm's, or for a generic
 * arm the first candidate, in the adaptation's order (those that call
 * last), that admits it, else the generic arm's own.  A word whose arm's
 * admission facts the log contradicts missed: the family's generic arm ran
 * it (as _PyEval_JitMiss does), which the log compiles as that arm's
 * admitted candidate. */
static const _PyTraceTpl *
template_for_entry(compiler *c, int quiet)
{
    const _PyTraceTpl *t = template_of(c->entry->arm);
    if (t == NULL) {
        (void)refuse(c, "handler %u has no arm", (unsigned)c->entry->arm);
        return NULL;
    }
    if (t->traceable && t->ncands == 0 && !facts_admit(c, t)) {
        const _PyTraceTpl *g = generic_template(c->entry->arm);
        if (g != NULL) {
            t = g;
        }
    }
    c->tpl = t;
    /* A candidate that calls is admitted after every one that does not: its
       admission facts do not cover what the call decides */
    for (int calls = 0; calls < 2; calls++) {
        for (int i = 0; i < t->ncands; i++) {
            const _PyTraceTpl *cand = template_of(_PyTrace_TplCandidates[t->cands + i]);
            if (cand != NULL && cand->traceable && !cand->backedge && cand->calls == calls &&
                admits(c, cand)) {
                return bound_template(c, cand);
            }
        }
    }
    /* A generic arm that runs Python is its own last candidate, unless the
     * logged word was the generic arm and has adapted since: the trace
     * would run the generic arm where the interpreter runs the arm it
     * chose, and a later log records that arm.  A word that missed stays
     * as it was, and the generic arm runs it for these operands. */
    if (t->traceable && t == template_of(c->entry->arm) && t->ncands > 0 &&
        !c->entry->missed &&
        (int)IR_HANDLER(c->words[c->entry->word]) != c->entry->arm) {
        if (!quiet) {
            (void)refuse(c, "the generic word adapted after the log");
        }
        return NULL;
    }
    if (t->traceable) {
        return bound_template(c, t);
    }
    if (quiet) {
        return NULL;
    }
    if (t->ncands > 0) {
        (void)refuse(c, "no candidate of the generic arm admits the logged facts");
    }
    else {
        (void)refuse(c, "the arm is not traceable: %s", _PyTrace_TplStrings[t->reason]);
    }
    return NULL;
}

/* ---- Residual calls ---------------------------------------------------

   A call whose callee the log entered (ENTER .. RETURN) or ran unrecorded
   (RESIDUAL), or whose arm has no template, runs as a nested activation
   (§6.6): the family's generic arm from its block that calls a native
   callable, which calls a Python function through its vectorcall as it
   calls any other.  A guard that the C stack has room for the activation
   comes first (trace.CStackOk); when it fails the interpreter makes the
   call in place.  The callee's entries are not compiled: the trace goes on
   at the caller's word after the call. */

static const struct {
    uint8_t family;
    uint16_t generic;       // the arm whose template has the block
    uint16_t native;        // the row its block calls
} residual_arms[] = {
    {ROP_FAMILY_Call, ROP_HANDLER_Call_Generic, _PyTRACE_OP_call_Native},
    {ROP_FAMILY_CallKw, ROP_HANDLER_CallKw_Generic, _PyTRACE_OP_call_Native},
};

/* The template and block that run entry's call residually, or NULL */
static const _PyTraceTpl *
residual_template(const _PyTraceLogEntry *entry, int *block)
{
    int family = _PyRop_Arms[entry->arm - ROP_FIRST_HANDLER].family;
    for (size_t i = 0; i < Py_ARRAY_LENGTH(residual_arms); i++) {
        if (residual_arms[i].family != family) {
            continue;
        }
        const _PyTraceTpl *t = template_of(residual_arms[i].generic);
        /* The block that calls the native row (after it reads the callable) */
        for (int b = 0; t != NULL && b < t->nblocks; b++) {
            const _PyTraceTplBlock *tb = TPL_BLOCK(t, b);
            for (int j = 0; j < tb->nops; j++) {
                const _PyTraceTplOp *op = TPL_OP(t, tb->ops + j);
                if (op->code == _PyTRACE_TPL_CASES && op->op == residual_arms[i].native) {
                    *block = b;
                    return t;
                }
            }
        }
    }
    return NULL;
}

/* The template of entry k and the block it starts at; for a residual call,
   c->knext and c->next become the caller's word after it */
static const _PyTraceTpl *
entry_template(compiler *c, int *block)
{
    const _PyTraceLog *log = c->log;
    const _PyTraceLogEntry *e = c->entry;
    const _PyTraceLogEntry *after = c->k + 1 < log->nentries ? &log->entries[c->k + 1] : NULL;
    int r = -1;
    if (after != NULL && after->event == _PyTrace_EVENT_ENTER) {
        for (r = c->k + 1; r < log->nentries && log->entries[r].depth > e->depth; r++) {
        }
        if (r == log->nentries || log->entries[r].event != _PyTrace_EVENT_RETURN) {
            (void)refuse(c, "the callee entered at entry %d does not return in the log",
                         c->k + 1);
            return NULL;
        }
    }
    else if (after != NULL && after->event == _PyTrace_EVENT_RESIDUAL) {
        r = c->k + 1;
    }
    *block = 0;
    int residual = 0;
    for (int i = 0; i < c->nresidual; i++) {
        residual |= c->residual[i] == c->k;
    }
    if (r >= 0 && after->event == _PyTrace_EVENT_ENTER && _PyTrace_InlinesCall(e->arm) &&
        c->depth + 1 < MAX_LEVELS && !residual) {
        /* An inlined call: the word's own template pushes and enters the
         * callee, whose words follow */
        const _PyTraceTpl *own = template_of(e->arm);
        if (own != NULL && own->traceable) {
            c->tpl = own;
            c->inlining = 1;
            return own;
        }
    }
    int native = 0;
    const _PyTraceTpl *t = residual_template(e, &native);
    /* The generic call arm runs its own native block: its candidates are
       admitted by the logged facts, which do not decide the word's own
       conditions (a self operand) */
    int generic = t != NULL && template_of(e->arm) == t;
    if (r < 0 && !generic) {
        const _PyTraceTpl *own = template_for_entry(c, 1);
        if (own != NULL || failed(c)) {
            return own;
        }
    }
    *block = native;
    if (t == NULL) {
        if (r >= 0) {
            (void)refuse(c, "a callee entered from py.%s, which has no residual form",
                         _PyRop_Arms[e->arm - ROP_FIRST_HANDLER].name);
        }
        else {
            (void)template_for_entry(c, 0);
        }
        return NULL;
    }
    c->tpl = t;
    if (r >= 0) {
        uint32_t next = e->word + word_length(c);
        if (log->entries[r].word != next) {
            (void)refuse(c, "the caller goes on at w%u after the callee, not w%u",
                         (unsigned)log->entries[r].word, (unsigned)next);
            return NULL;
        }
        c->knext = r;
        c->next = next;
    }
    return t;
}

/* The C stack guard, then the generic arm's template from block */
static int
expand_residual(compiler *c, int block)
{
    c->effect = c->python = 0;
    _PyTraceRef ok = emit_node(c, _PyTraceB_trace_CStackOk(), _PyTRACE_REP_BOOL, 0,
                               _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    if (failed(c) || guard_with(c, ok, 1, 0) < 0) {
        return -1;
    }
    return expand_from(c, block);
}

/* The guards an inlined call's words need before them: the call's
 * recursion budget (which frame.EnterLinks takes and IR_ENTER_FRAME tests), and the
 * return's head of a caller that waited while a row ran Python */
static int
prepare_word(compiler *c)
{
    c->effect = 0;
    c->npending = 0;
    const _PyTraceLog *log = c->log;
    if (c->depth > 0 && c->knext < log->nentries) {
        /* A callee's backedge: its loop is its own trace's, and the trace
         * runs the call residually instead (_PyTrace_CompileLog) */
        const _PyTraceLogEntry *n = &log->entries[c->knext];
        if (n->event == _PyTrace_EVENT_NONE && n->depth == c->entry->depth &&
            n->code == c->entry->code && n->word <= c->entry->word) {
            return refuse(c, "a loop in an inlined callee");
        }
    }
    if (c->inlining) {
        _PyTraceRef left = emit_node(
            c, _PyTraceB_obj_LoadField(c->thread, _PyTRACE_NO_REF,
                                       _PyTRACE_FIELD_Thread_recursion_remaining, 0),
            _PyTRACE_REP_I64, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        _PyTraceRef ok = emit_node(c, _PyTraceB_arith_Lt(konst(c, _PyTRACE_REP_I64, 0), left),
                                   _PyTRACE_REP_BOOL, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF,
                                   _PyTRACE_NO_SNAP);
        if (failed(c) || guard_with(c, ok, 1, 0) < 0) {
            return -1;
        }
        c->recursion_left = left;
        /* The push reads the site's callee entry when the trace compiles,
         * and frame_exec_init reads it when the trace runs: the entry still
         * describes the function the version guard admits, which a
         * respecialisation of the site changes */
        decode_operands(c);
        const _PyFbCall *fb = (const _PyFbCall *)fb_entry(c);
        if (fb == NULL) {
            return refuse(c, "an inlined call without its feedback entry");
        }
        /* The words inlined are the function's the log entered, and the
         * word's guard admits the function the entry names: the two agree
         * (a site that saw two functions may have respecialised between
         * the recording and the compile).  An __init__ call's entry names
         * the class (its type_version); its frame's guard checks the code */
        if (c->entry->arm != ROP_HANDLER_Call_Init &&
            log->codes[log->entries[c->knext].code].func_version != fb->func_version) {
            (void)refuse(c, "the call's entry names another function than the log entered");
            /* A retry runs this call residually (_PyTrace_CompileLog) */
            c->refused_call = c->k;
            return -1;
        }
        _PyTraceRef seen = emit_node(
            c, _PyTraceB_obj_LoadField(konst(c, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)fb),
                                       _PyTRACE_NO_REF, _PyTRACE_FIELD_CallEntry_func_version, 0),
            _PyTRACE_REP_I64, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        _PyTraceRef same = emit_node(
            c, _PyTraceB_arith_Eq(seen, konst(c, _PyTRACE_REP_I64, fb->func_version)),
            _PyTRACE_REP_BOOL, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        if (failed(c) || guard_with(c, same, 1, 0) < 0) {
            return -1;
        }
    }
    if (c->depth > 0 && c->lv[c->depth - 1].python && c->knext < log->nentries &&
        log->entries[c->knext].event == _PyTrace_EVENT_RETURN) {
        const level *l = &c->lv[c->depth - 1];
        uint32_t ret_word = c->ir->lframes[c->lv[c->depth].lframe].ret_word;
        _PyTraceRef head = emit_node(
            c, _PyTraceB_obj_LoadField(l->frame, _PyTRACE_NO_REF,
                                       _PyTRACE_FIELD_Frame_return_pc, 0),
            _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        _PyTraceRef want = konst(c, _PyTRACE_REP_PTR,
                                 (int64_t)(uintptr_t)&l->words[ret_word]);
        _PyTraceRef same = emit_node(c, _PyTraceB_arith_Eq(head, want), _PyTRACE_REP_BOOL,
                                     _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        if (failed(c) || guard_with(c, same, 1, 0) < 0) {
            return -1;
        }
        c->lv[c->depth - 1].python = 0;
    }
    return 0;
}

/* At an __init__ frame's first word: the frame runs the code the log
 * entered.  push_init takes the initializer from the class's cache, which
 * the class's version guard keeps, but the function's code may be
 * replaced */
static int
init_code_guard(compiler *c)
{
    _PyTraceRef ex = emit_node(c, _PyTraceB_obj_LoadField(c->frame, _PyTRACE_NO_REF,
                                                          _PyTRACE_FIELD_Frame_executable, 0),
                               _PyTRACE_REP_PTR, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF,
                               _PyTRACE_NO_SNAP);
    _PyTraceRef same = emit_node(
        c, _PyTraceB_arith_Eq(ex, konst(c, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)c->code)),
        _PyTRACE_REP_BOOL, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    return failed(c) || guard_with(c, same, 1, 0) < 0 ? -1 : 0;
}

static int
walk(compiler *c)
{
    const _PyTraceLog *log = c->log;
    for (c->k = 0; c->k < log->nentries; c->k = c->knext) {
        c->entry = &log->entries[c->k];
        c->knext = c->k + 1;
        c->next = c->entry->next;
        c->tpl = NULL;
        /* An inlined return is the word's own: a guard before the next
         * word's template, or a walk that runs again, does not see it */
        c->returned = 0;
        if (c->entry->depth != c->depth) {
            return refuse(c, "a word of depth %d at the trace's level %d",
                          (int)c->entry->depth, c->depth);
        }
        int block;
        c->inlining = 0;
        if (c->depth > 0 && c->entry->event == _PyTrace_EVENT_ENTER &&
            _PyRop_Arms[c->entry->arm - ROP_FIRST_HANDLER].family == ROP_FAMILY_Resume) {
            c->tpl = template_of(c->entry->arm);
            c->ir->loc = LOC(c->k, c->tpl, 0);
            /* An inlined callee's RESUME: its poll.  Its instrumentation
             * test is the trace's: a code that becomes observed unlinks
             * every trace that inlines it */
            if (!c->analysis) {
                c->effect = 0;
                c->npending = 0;
                uint16_t snap = snapshot(c, _PyTRACE_SNAP_BEFORE, c->entry->word);
                emit_node(c, _PyTraceB_trace_PollGuard(), _PyTRACE_REP_NONE, 0,
                          _PyTRACE_NO_REF, snap);
                if (c->depth > 0 &&
                    c->ir->lframes[c->lv[c->depth - 1].lframe].kind == _PyTRACE_LFRAME_SHIM &&
                    init_code_guard(c) < 0) {
                    return -1;
                }
            }
            if (failed(c)) {
                return -1;
            }
            continue;
        }
        c->tpl = entry_template(c, &block);
        if (c->tpl == NULL) {
            return -1;
        }
        c->ir->loc = LOC(c->k, c->tpl, 0);
        if (prepare_word(c) < 0) {
            return -1;
        }
        int status = c->tpl->backedge ? expand_backedge(c, c->k == log->nentries - 1)
                   : c->tpl->traceable && block == 0 ? expand_from(c, 0)
                   : expand_residual(c, block);
        if (status < 0) {
            return -1;
        }
        if (c->k == log->nentries - 1 && !c->tpl->backedge && !c->side) {
            return refuse(c, "the loop closes at a word that is not a backedge");
        }
    }
    if (c->side && c->entry->next != log->header) {
        return refuse(c, "the side trace does not end at the root's header");
    }
    return 0;
}

/* Back to the root's level: a refused walk may stop inside a callee */
static void
root_level(compiler *c)
{
    if (c->depth == 0) {
        return;
    }
    save_level(c);
    c->depth = 0;
    load_level(c);
}

/* The trace's first code and logical frame, the root's */
static void
root_lframe(compiler *c)
{
    (void)_PyTraceIR_Code(c->ir, c->code);
    (void)_PyTraceIR_LFrame(c->ir, &(_PyTraceLFrame){
        .code = 0, .caller = _PyTRACE_NO_LFRAME, .kind = _PyTRACE_LFRAME_ROOT,
        .exc = _PyTRACE_EXC_THREAD, .nlocals = (uint16_t)c->code->co_nlocalsplus});
}

static void
reset_frame_state(compiler *c)
{
    root_level(c);
    c->lv[0].lframe = 0;
    c->recursion_left = _PyTRACE_NO_REF;
    c->push_frame = _PyTRACE_NO_REF;
    for (int i = 0; i < c->nslots; i++) {
        c->home[i] = _PyTRACE_NO_REF;
        c->phi[i] = _PyTRACE_NO_REF;
    }
    memset(c->dirty, 0, c->nslots);
    c->ndirty = 0;
    c->entry = NULL;
    c->tpl = NULL;
}

/* A loop's entry: the loads and kind guards of the homes the loop reads or
 * writes, and the unbox of each home of an unboxed phi or that the loop only
 * reads */
static int
emit_entry(compiler *c)
{
    c->ir->loc = LOC_HEADER;
    c->thread = emit_node(c, _PyTraceB_trace_Thread(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
                          _PyTRACE_NO_SNAP);
    c->frame = emit_node(c, _PyTraceB_trace_Frame(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
                         _PyTRACE_NO_SNAP);
    for (int slot = 0; slot < c->nslots; slot++) {
        if (c->cleared[slot]) {
            /* Not loop-carried: NULL at the header as at the iteration's
             * end, with no phi.  A flush in the body may have stored a
             * value there that the iteration's end cleared in the trace
             * only: the exits store the NULL. */
            c->home[slot] = konst(c, _PyTRACE_REP_WORD, 0);
            if (c->flushes) {
                set_home(c, slot, c->home[slot]);
            }
        }
        else if (c->read_first[slot] || c->written[slot]) {
            c->home[slot] = load_home(c, slot, c->tag[slot], c->written[slot], c->start);
            /* Phi selection: a loop-carried home whose word is of an
             * unboxed rep's kind at the entry, and which the iteration
             * leaves holding a value of that rep, is carried unboxed; a
             * home the loop only reads is held unboxed too.  The entry
             * converts once; a read that wants the word boxes it */
            const _PyTraceRepInfo *ri = _PyTraceIR_RepOfKind(tag_kind(c->tag[slot]));
            if (ri != NULL && (c->written[slot] ? c->back_rep[slot] == ri->rep
                                                : c->read_first[slot])) {
                _PyTraceRef w = c->home[slot];
                c->home[slot] = emit_pure(c, ri->unbox, _PyTRACE_REP_NONE, _PyTRACE_OWN_NONE,
                                          0, 0, &w, 1);
            }
            if (failed(c)) {
                return -1;
            }
        }
    }
    return 0;
}

/* trace.Loop and a phi per loop-carried home, whose entry value is
 * entry[slot]: it takes the home's count, and the slot is dirty from here
 * on (the backedge value replaces the second operand) */
static int
emit_header(compiler *c, const _PyTraceRef *entry)
{
    c->ir->loc = LOC_HEADER;
    emit_node(c, _PyTraceB_trace_Loop(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
              _PyTRACE_NO_SNAP);
    for (int slot = 0; slot < c->nslots; slot++) {
        if (c->cleared[slot] && c->flushes) {
            /* NULL at the header, and dirty there: the backedge comes from
             * an iteration whose flush may have stored a value in the slot
             * that its end cleared in the trace only */
            set_home(c, slot, c->home[slot]);
        }
        if (!c->written[slot] || c->cleared[slot]) {
            continue;
        }
        _PyTraceRef v = entry[slot];
        const _PyTraceIns *e = &c->ir->ins[v];
        /* A word phi owns its word unless its kind, the one fact it
         * carries, is an inline number's (as the kind guard makes the entry
         * load uncounted) */
        uint8_t own = e->own;
        if (e->rep == _PyTRACE_REP_WORD) {
            int kind = kind_of(c, v);
            own = kind == _PyTRACE_KIND_INT || kind == _PyTRACE_KIND_FLOAT ||
                  kind == _PyTRACE_KIND_INDEX ? _PyTRACE_OWN_UNCOUNTED : _PyTRACE_OWN_OWNED;
        }
        /* A double phi claims not NaN, which its entry's unbox and its
         * back value's FloatWord guard prove (the verifier checks both) */
        _PyTraceRef phi = emit_node(c, _PyTraceB_trace_Phi(v, v, e->rep == _PyTRACE_REP_F64),
                                    e->rep, own, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        c->phi[slot] = phi;
        set_home(c, slot, phi);
    }
    return 0;
}

/* The second walk of a loop not peeled: the entry, trace.Loop, a phi per
 * written home, then the iteration */
static int
emit_loop(compiler *c)
{
    if (emit_entry(c) < 0 || emit_header(c, c->home) < 0) {
        return -1;
    }
    return walk(c);
}

/* The second walk of a peeled loop: the entry; the peeled iteration, from
 * the entry's homes, the written ones dirty from the start; the phis'
 * entry values; trace.Loop and the phis; the iteration again */
static int
emit_peeled(compiler *c)
{
    if (emit_entry(c) < 0) {
        return -1;
    }
    /* A written home's load took the slot's count: exits write it back
     * until the iteration writes the home */
    for (int slot = 0; slot < c->nslots; slot++) {
        if (c->written[slot] && !c->cleared[slot]) {
            set_home(c, slot, c->home[slot]);
        }
    }
    c->ir->peeled = 1;
    _PyTraceEmit_Peel(c->em);
    c->peeling = 1;
    c->nenters = 0;
    int status = walk(c);
    c->peeling = 0;
    c->nenters = 0;
    if (status < 0 || emit_header(c, c->phi) < 0 || walk(c) < 0) {
        return -1;
    }
    _PyTraceRef x = _PyTraceEmit_Hoisted(c->em);
    if (x != _PyTRACE_NO_REF) {
        return refuse(c, "the loop writes the field of %%%u, which it took from the "
                      "peeled iteration", (unsigned)x);
    }
    return 0;
}

/* The second walk of a side log: the loads of the homes it reads or
 * writes, the written ones dirty from the start, then the words and the
 * link at the root's header */
static int
emit_side(compiler *c)
{
    c->thread = emit_node(c, _PyTraceB_trace_Thread(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
                          _PyTRACE_NO_SNAP);
    c->frame = emit_node(c, _PyTraceB_trace_Frame(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
                         _PyTRACE_NO_SNAP);
    for (int slot = 0; slot < c->nslots; slot++) {
        if (c->cleared[slot]) {
            c->home[slot] = konst(c, _PyTRACE_REP_WORD, 0);
        }
        else if (c->read_first[slot] || c->written[slot]) {
            c->home[slot] = load_home(c, slot, c->tag[slot], c->written[slot], c->start);
            if (failed(c)) {
                return -1;
            }
        }
    }
    /* A written home's load took the slot's count: exits write it back
     * until the trace writes the home */
    for (int slot = 0; slot < c->nslots; slot++) {
        if (c->written[slot] && !c->cleared[slot]) {
            set_home(c, slot, c->home[slot]);
        }
    }
    if (walk(c) < 0) {
        return -1;
    }
    uint16_t snap = snapshot(c, _PyTRACE_SNAP_BEFORE, c->log->header);
    emit_node(c, _PyTraceB_trace_Link(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, snap);
    return failed(c) ? -1 : 0;
}

static int
check_log(compiler *c)
{
    const _PyTraceLog *log = c->log;
    if (log->status != _PyTrace_CLOSED) {
        return refuse(c, "the log is not closed (%s)", _PyTrace_StatusName(log->status));
    }
    if (log->nentries < 1 || log->ncodes < 1) {
        return refuse(c, "an empty log");
    }
    /* The callees' entries are skipped (residual calls); a RESIDUAL entry
       names its callee's code */
    for (int k = 0; k < log->nentries; k++) {
        const _PyTraceLogEntry *e = &log->entries[k];
        if (e->depth == 0 && e->code != 0 && e->event != _PyTrace_EVENT_RESIDUAL) {
            return refuse(c, "entry %d is of code %u at depth 0", k, (unsigned)e->code);
        }
    }
    return 0;
}

/* The whole-trace passes on the emitted trace, then the verifier
 * (Python/trace_pass.c).  An assert build verifies after emission and
 * after each pass, so that a refusal names the emitter or the pass. */
static int
optimize(_PyTraceIR **ir, char *why, size_t size)
{
    /* -X trace_dump=passes: the trace after emission and each pass */
    PyInterpreterState *interp = _PyInterpreterState_GET();
    const wchar_t *opt = _Py_get_xoption(&interp->config.xoptions, L"trace_dump");
    FILE *dump = opt != NULL && wcscmp(opt, L"trace_dump=passes") == 0 ? stderr : NULL;
    _PyTraceOptStats stats = (*ir)->opt;
    if (_PyTracePasses_Run(ir, _PyTraceOpt_Passes(), &stats, dump, why, size) < 0) {
        return -1;
    }
    (*ir)->opt = stats;
    return 0;
}

static _PyTraceIR *
compile_log(_PyTraceZone *zone, const _PyTraceLog *log, char *why, size_t size,
            const int *residual, int nresidual, int *refused_call)
{
    compiler c;
    memset(&c, 0, sizeof(c));
    c.zone = zone;
    c.residual = residual;
    c.nresidual = nresidual;
    c.refused_call = -1;
    c.log = log;
    c.why = why;
    c.whysize = size;
    why[0] = '\0';
    _PyTraceIR scratch_check = {0};
    c.ir = &scratch_check;  // refusals before any trace exists
    if (check_log(&c) < 0) {
        goto fail;
    }
    c.code = log->codes[0].code;
    _PyCodeExec *exec = c.code->_co_exec;
    if (exec == NULL) {
        (void)refuse(&c, "the root code has no executing copy");
        goto fail;
    }
    c.words = exec->words;
    c.nslots = _PyFrame_NumSlotsForCodeObject(c.code);
    tpl_init_consts(c.consts);
    /* One block for the slot arrays */
    size_t n = (size_t)c.nslots;
    char *mem = _PyTraceZone_Alloc(zone, n * (3 * sizeof(_PyTraceRef) + sizeof(uint16_t) + 6) + 16);
    if (mem == NULL) {
        (void)refuse(&c, "no memory");
        goto fail;
    }
    c.home = (_PyTraceRef *)mem;
    c.phi = c.home + n;
    c.dirty_list = (uint16_t *)(c.phi + n);
    c.dirty = (uint8_t *)(c.dirty_list + n);
    c.read_first = c.dirty + n;
    c.written = c.read_first + n;
    c.tag = c.written + n;
    c.cleared = c.tag + n;
    c.back_rep = c.cleared + n;
    c.side = log->side;
    c.start = log->side ? log->entries[0].word : log->header;

    /* The first walk, into a scratch trace */
    _PyTraceIR *ir = _PyTraceIR_New(zone, 0);
    c.em = ir == NULL ? NULL : _PyTraceEmit_New(ir, _PyTraceOpt_Passes());
    if (c.em == NULL) {
        (void)refuse(&c, "no memory");
        goto fail;
    }
    c.ir = ir;
    c.analysis = 1;
    root_lframe(&c);
    reset_frame_state(&c);
    c.thread = emit_node(&c, _PyTraceB_trace_Thread(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
                         _PyTRACE_NO_SNAP);
    c.frame = emit_node(&c, _PyTraceB_trace_Frame(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
                        _PyTRACE_NO_SNAP);
    int status = walk(&c);
    for (int slot = 0; status == 0 && slot < c.nslots; slot++) {
        _PyTraceRef h = c.home[slot];
        if (!c.written[slot] || h == _PyTRACE_NO_REF) {
            continue;
        }
        /* A loop's temporary that is NULL at the iteration's end is NULL at
           the header.  A side trace carries nothing round a loop; a
           temporary it writes before it reads is dead at its start, and a
           dead temporary is NULL (a word writes a temporary without closing
           it) */
        c.cleared[slot] = c.side ? !c.read_first[slot] && slot >= _PyCode_IRFixed(c.code)
                                 : is_const(&c, h) && ir->ins[h].rep == _PyTRACE_REP_WORD &&
                                   const_value(&c, h) == 0;
        /* A home the iteration writes before it reads it has no logged tag:
           its entry is guarded with the kind of the value the iteration
           leaves there, so that the phi has one kind round the loop */
        if (c.tag[slot] == 0) {
            c.tag[slot] = kind_tag(home_kind(&c, h));
        }
        c.back_rep[slot] = ir->ins[h].rep;
    }
    if (status < 0) {
        c.ir = &scratch_check;
        goto fail;
    }
    int peel = !c.side && (_PyTraceOpt_Passes() & _PyTRACE_PASS_PEEL) &&
               ir->nins <= _PyTRACE_PEEL_MAX_INS;

    /* The second walk, into the trace */
    ir = _PyTraceIR_New(zone, 0);
    c.em = ir == NULL ? NULL : _PyTraceEmit_New(ir, _PyTraceOpt_Passes());
    if (c.em == NULL) {
        c.ir = &scratch_check;
        (void)refuse(&c, "no memory");
        goto fail;
    }
    c.ir = ir;
    c.analysis = 0;
    root_lframe(&c);
    reset_frame_state(&c);
    uint64_t work = _PyTraceWork_Total();
    status = c.side ? emit_side(&c) : peel ? emit_peeled(&c) : emit_loop(&c);
    if (status == 0) {
        c.em->stats.emit_work = (uint32_t)(_PyTraceWork_Total() - work);
        ir->opt = c.em->stats;
        /* The guards guard() found passed are the engine's too */
        ir->opt.guards_elided = ir->nelided;
    }
    status = status < 0 ? -1 : optimize(&ir, why, size);
    if (status < 0) {
        goto fail;
    }
    ir->opt.zone_bytes = (uint32_t)zone->used;
    return ir;
fail:
    *refused_call = c.refused_call;
    return NULL;
}

_PyTraceIR *
_PyTrace_CompileLog(_PyTraceZone *zone, const _PyTraceLog *log, char *why, size_t size)
{
    /* A refusal inside an inlined callee: the call runs residually instead,
     * except in the default mode, which traces no loop that calls Python
     * residually */
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int retry = interp->ceval.trace == NULL || interp->ceval.trace->mode != _PyTRACE_ON;
    int residual[MAX_RESIDUAL_RETRIES];
    int nresidual = 0;
    for (;;) {
        int refused_call = -1;
        _PyTraceIR *ir = compile_log(zone, log, why, size, residual, nresidual, &refused_call);
        if (ir != NULL || !retry || refused_call < 0 || nresidual == MAX_RESIDUAL_RETRIES) {
            return ir;
        }
        residual[nresidual++] = refused_call;
    }
}

/* ---- Dumps ------------------------------------------------------------ */

/* The macro chain of template location loc of handler's template */
static const char *
loc_chain(const _PyTraceTpl *t, int loc)
{
    return loc == 0 ? "" : _PyTrace_TplStrings[_PyTrace_TplLocs[t->locs + loc].chain];
}

int
_PyTrace_WriteTrace(FILE *out, const _PyTraceLog *log, const _PyTraceIR *ir, int full)
{
    if (fprintf(out, "pytrace-trace 1\ninstructions %u snapshots %u\n",
                (unsigned)ir->nins, (unsigned)ir->nsnaps) < 0) {
        return -1;
    }
    /* What the optimizer removed (_PyTraceOptStats) */
    const _PyTraceOptStats *o = &ir->opt;
    if (fprintf(out, "opt: folds %u cse %u loads %u forwarded %u guards %u dups %u closes %u "
                "pairs %u dead %u shared %u hoisted %u zone %u\n", (unsigned)o->folds,
                (unsigned)o->pure_cse, (unsigned)o->loads_cse, (unsigned)o->loads_forwarded,
                (unsigned)o->guards_elided, (unsigned)o->dups, (unsigned)o->closes,
                (unsigned)o->pairs, (unsigned)o->dead, (unsigned)o->snaps_shared,
                (unsigned)o->hoisted, (unsigned)o->zone_bytes) < 0) {
        return -1;
    }
    /* The work of emission and of each whole-trace pass that ran */
    if (fprintf(out, "work: emit %u", (unsigned)o->emit_work) < 0) {
        return -1;
    }
    for (int i = 0; i < _PyTrace_NPasses && i < _PyTRACE_MAX_PASSES; i++) {
        if (o->work[i] && fprintf(out, " %s %u", _PyTrace_Passes[i].name,
                                  (unsigned)o->work[i]) < 0) {
            return -1;
        }
    }
    if (fputc('\n', out) == EOF) {
        return -1;
    }
    /* Collapsed: one line per log entry with the instructions it gave;
     * full: one line per instruction with its macro chain.  A dump without
     * memory for the facts prints no kinds. */
    _PyTraceFacts facts;
    const _PyTraceFacts *known = _PyTraceFacts_Build(&facts, ir) < 0 ? NULL : &facts;
    int rc = -1;
    int entry = -2;
    uint32_t loop = ir->nins;
    for (uint32_t j = 0; j < ir->nins; j++) {
        if (ir->ins[j].op == _PyTRACE_OP_trace_Loop) {
            loop = j;
        }
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint32_t loc = ir->locs != NULL ? ir->locs[k] : 0;
        int e = -1, l = 0;
        const _PyTraceTpl *t = NULL;
        /* The entry, trace.Loop and the phis; a peeled iteration prints by
         * its log entries */
        if (loc != LOC_HEADER && (ir->peeled || k > loop) &&
            ir->ins[k].op != _PyTRACE_OP_trace_Phi) {
            e = LOC_ENTRY(loc);
            l = LOC_MACRO(loc);
            t = LOC_TEMPLATE(loc);
        }
        if (e != entry || full) {
            if (k && fputc('\n', out) == EOF) {
                goto done;
            }
            if (e < 0) {
                if (fprintf(out, "  entry:") < 0) {
                    goto done;
                }
            }
            else {
                const _PyTraceLogEntry *le = &log->entries[e];
                const char *arm = _PyRop_Arms[le->arm - ROP_FIRST_HANDLER].name;
                /* A generic arm expands the candidate the facts admit */
                int as = strcmp(t->name, arm) != 0;
                if (fprintf(out, "  e%d w%u py.%s%s%s:", e, (unsigned)le->word, arm,
                            as ? " as " : "", as ? t->name : "") < 0) {
                    goto done;
                }
                if (full && l && fprintf(out, " (%s)", loc_chain(t, l)) < 0) {
                    goto done;
                }
            }
            entry = e;
        }
        else if (fputc(';', out) == EOF) {
            goto done;
        }
        if (fputc(' ', out) == EOF || _PyTraceIR_WriteIns(out, ir, known, k) < 0) {
            goto done;
        }
    }
    rc = fputc('\n', out) == EOF ? -1 : 0;
done:
    return rc;
}

#endif
