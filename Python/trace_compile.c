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
   second loads those homes and guards their logged kinds before trace.Loop,
   puts a phi for each written home after it, expands the iteration, and
   closes the loop at the backedge word with trace.PollGuard.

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
#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject()
#include "pycore_ir.h"            // _PyIR_FbEntry()
#include "pycore_object.h"
#include "pycore_rop_metadata.h"  // ROP_HANDLER_*, _PyRop_Arms
#include "pycore_trace.h"
#include "pycore_trace_ir.h"
#include "pycore_value.h"

#include <stdarg.h>
#include <stdio.h>

#if _Py_TRACE_RECORDING && defined(_PY_JIT_SUPPORTED)

#include "generated_trace_templates.h"

/* ---- The templates ---------------------------------------------------- */

static const _PyTraceTpl *
template_of(int handler)
{
    if (handler < ROP_FIRST_HANDLER || handler >= ROP_FIRST_HANDLER + ROP_NUM_ARMS) {
        return NULL;
    }
    return &tpl_templates[handler - ROP_FIRST_HANDLER];
}

const char *
_PyTrace_TemplateReason(int handler, int *calls)
{
    const _PyTraceTpl *t = template_of(handler);
    *calls = t != NULL && t->calls;
    return t == NULL ? "no arm" : tpl_strings[t->reason];
}

/* An instruction's location (_PyTraceIR.locs): its log entry, the template
 * expanded there (a generic arm's candidate) and the macro instance in it */
#define LOC(k, tpl, l) \
    (((uint32_t)(k) << 21) | ((uint32_t)((tpl) - tpl_templates) << 12) | (uint32_t)(l))
#define LOC_ENTRY(loc) ((int)((loc) >> 21))
#define LOC_TEMPLATE(loc) (&tpl_templates[((loc) >> 12) & 0x1FF])
#define LOC_MACRO(loc) ((int)((loc) & 0xFFF))
static_assert(_PyTrace_MAX_ENTRIES <= 1 << 11 && ROP_NUM_ARMS <= 1 << 9,
              "a location holds an entry and a template");

#define TPL_OP(t, i) (&tpl_ops[(t)->ops + (i)])
#define TPL_ARG(t, op, i) (&tpl_args[(t)->args + (op)->args + (i)])
#define TPL_EDGE(t, i) (&tpl_edges[(t)->edges + (i)])
#define TPL_EDGE_ARG(t, e, i) (&tpl_args[(t)->args + (e)->args + (i)])
#define TPL_BLOCK(t, i) (&tpl_blocks[(t)->blocks + (i)])
#define TPL_PARAM(t, b, i) (tpl_params[(t)->params + (b)->params + (i)])
#define TPL_VALUE(t, v) (tpl_values[(t)->values + (v)])
#define TPL_OPERAND(t, i) (&tpl_operands[(t)->operands + (i)])

/* ---- The compiler's state --------------------------------------------- */

#define MAX_PENDING 32
#define MAX_RECIPES 8
#define MAX_RECIPE_FIELDS 8
#define MAX_ROOTS 16
/* A value of the template that is a recipe (fb.MakeRecipe): an index into
 * the word's recipes, which have no trace instruction */
#define REF_RECIPE 0xFF00

/* What the trace knows of a value from its definition on */
typedef struct {
    uintptr_t type;         // the exact type, or 0
    uint8_t kind;           // _PyTraceKind
    uint8_t truth;          // a Bool: 0 unknown, 1 false, 2 true
    uint32_t root1;         // an own.Dup's canonical root, plus one; 0 if it has none
} known_t;

typedef struct {
    uint16_t field[MAX_RECIPE_FIELDS];
    _PyTraceRef value[MAX_RECIPE_FIELDS];
    int n;
} recipe_t;

typedef struct {
    const _PyTraceLog *log;
    PyCodeObject *code;
    const _PyIRWord *words;
    int nslots;
    int analysis;           // the first walk, into a scratch trace
    int side;               // a side trace's log
    uint32_t start;         // the word the trace starts at, where its entry
                            // guards resume
    _PyTraceIR *ir;
    int64_t consts[_PyTRACE_TPL_NCONSTS];
    known_t *known;
    uint32_t known_cap;
    _PyTraceOpt *opt;       // the forward rules (trace_opt.c) of the walk's trace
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
    /* The old values of a span's homes that the word's PUBLISH_ITEMS read,
     * in element order, which its CLOSE_ITEMS closes */
    _PyTraceRef items_old[MAX_PENDING];
    int nitems_old;
    int effect;             // the word had an effect: a guard now is post-action
    int published;          // the word's homes are written (frame.Publish's point)
    int python;             // the word ran a row that runs Python (Calls into Python)
    int cur_block, cur_op;  // the template op being expanded
    int ncases;             // the case trail's entries used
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

static int
grow_known(compiler *c)
{
    if (c->ir->nins < c->known_cap) {
        return 0;
    }
    uint32_t cap = c->known_cap ? c->known_cap * 2 : 256;
    known_t *more = PyMem_RawRealloc(c->known, cap * sizeof(known_t));
    if (more == NULL) {
        return -1;
    }
    memset(more + c->known_cap, 0, (cap - c->known_cap) * sizeof(known_t));
    c->known = more;
    c->known_cap = cap;
    return 0;
}

/* The word an own.Dup chain ends in, recorded when each own.Dup is emitted */
static _PyTraceRef
known_root(compiler *c, _PyTraceRef r)
{
    uint32_t root1 = c->known[r].root1;
    return root1 ? (_PyTraceRef)(root1 - 1) : r;
}

static _PyTraceRef
emit(compiler *c, int op, uint8_t rep, uint8_t kind, uint8_t own, _PyTraceRef keeper,
     uint16_t snap, uint16_t field, int64_t imm, const _PyTraceRef *args, int nargs)
{
    if (failed(c) || grow_known(c) < 0) {
        c->ir->error = 1;
        return _PyTRACE_NO_REF;
    }
    _PyTraceIns proto = {
        .op = (uint16_t)op, .rep = rep, .kind = kind, .own = own, .nargs = (uint8_t)nargs,
        .snap = snap, .keeper = keeper, .field = field, .imm = imm};
    uint32_t before = c->ir->nins;
    _PyTraceRef r = _PyTraceOpt_Emit(c->opt, &proto, args);
    if (r == _PyTRACE_NO_REF) {
        c->ir->error = 1;
        return r;
    }
    /* The engine may return an earlier value: what the trace knows of it
     * stays */
    if (r >= before) {
        c->known[r] = (known_t){0, kind, 0, 0};
        if (op == _PyTRACE_OP_own_Dup) {
            c->known[r].root1 = known_root(c, args[0]) + 1;
        }
    }
    return r;
}

/* What the trace knows of the word r is: an own.Dup's result is its
 * operand's word, so a kind or type a guard proves of one is of both */
static known_t *
known_of(compiler *c, _PyTraceRef r)
{
    return &c->known[known_root(c, r)];
}

static int
is_const(compiler *c, _PyTraceRef r)
{
    return r < c->ir->nins && c->ir->ins[r].op == _PyTRACE_OP_trace_Const;
}

static int64_t
const_value(compiler *c, _PyTraceRef r)
{
    return c->ir->ins[r].imm;
}

/* A pure instruction: the earlier one that computes the same, or a new one
 * (the engine's CSE) */
static _PyTraceRef
emit_pure(compiler *c, int op, uint8_t rep, uint8_t kind, uint8_t own, uint16_t field,
          int64_t imm, const _PyTraceRef *args, int nargs)
{
    return emit(c, op, rep, kind, own, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP, field, imm, args,
                nargs);
}

static _PyTraceRef
konst(compiler *c, uint8_t rep, int64_t v)
{
    if (rep == _PyTRACE_REP_NONE || rep == _PyTRACE_REP_ANY) {
        rep = _PyTRACE_REP_I64;
    }
    uint8_t own = rep == _PyTRACE_REP_WORD ? _PyTRACE_OWN_UNCOUNTED : _PyTRACE_OWN_NONE;
    uint8_t kind = _PyTRACE_KIND_ANY;
    if (rep == _PyTRACE_REP_WORD) {
        /* Only a word that owns no count is a constant: NULL, or the result
         * of a pure row (an inline number or an immortal object) */
        kind = v == 0 ? _PyTRACE_KIND_IMMORTAL : _PyTRACE_KIND_ANY;
    }
    return emit_pure(c, _PyTRACE_OP_trace_Const, rep, kind, own, 0, v, NULL, 0);
}

static int
uncounted(compiler *c, _PyTraceRef r)
{
    const _PyTraceIns *ins = &c->ir->ins[r];
    if (ins->rep != _PyTRACE_REP_WORD || ins->own == _PyTRACE_OWN_UNCOUNTED) {
        return 1;
    }
    uint8_t k = known_of(c, r)->kind;
    return k == _PyTRACE_KIND_INT || k == _PyTRACE_KIND_FLOAT || k == _PyTRACE_KIND_INDEX;
}

/* The builtin arithmetic on constants, as the backend computes it */
static int
fold_builtin(int op, uint8_t rep, int64_t a, int64_t b, int64_t *out)
{
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    switch (op) {
        case _PyTRACE_OP_arith_Add: *out = (int64_t)(ua + ub); return 1;
        case _PyTRACE_OP_arith_Sub: *out = (int64_t)(ua - ub); return 1;
        case _PyTRACE_OP_arith_Mul: *out = (int64_t)(ua * ub); return 1;
        case _PyTRACE_OP_arith_And: *out = (int64_t)(ua & ub); return 1;
        case _PyTRACE_OP_arith_Or: *out = (int64_t)(ua | ub); return 1;
        case _PyTRACE_OP_arith_Shl: *out = (int64_t)(ua << (ub & 63)); return 1;
        case _PyTRACE_OP_arith_Shr:
            if (rep == _PyTRACE_REP_I64 || rep == _PyTRACE_REP_SCALED) {
                *out = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, a, (int)(ub & 63));
            }
            else {
                *out = (int64_t)(ua >> (ub & 63));
            }
            return 1;
        case _PyTRACE_OP_arith_Eq: *out = a == b; return 1;
        case _PyTRACE_OP_arith_Ne: *out = a != b; return 1;
        case _PyTRACE_OP_arith_Lt: *out = a < b; return 1;
        case _PyTRACE_OP_arith_LtU: *out = ua < ub; return 1;
    }
    return 0;
}

/* A row's out-of-line copy called with its operands: integers in order in
 * the integer registers and doubles in order in the vector registers, as
 * the SysV ABI passes the row's C parameters, whatever their order */
typedef _PyTraceRet (*row_thunk)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                 double, double, double, double,
                                 double, double, double, double);

static int
call_row(int op, const uint64_t *args, int nargs, _PyTraceRet *ret)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op];
    if (info->call == NULL) {
        return -1;
    }
    uint64_t g[6] = {0};
    double x[8] = {0};
    int ng = 0, nx = 0;
    for (int i = 0; i < nargs; i++) {
        if (info->args[i] == _PyTRACE_REP_F64) {
            if (nx == 8) {
                return -1;
            }
            memcpy(&x[nx++], &args[i], sizeof(double));
        }
        else {
            if (ng == 6) {
                return -1;
            }
            g[ng++] = args[i];
        }
    }
    *ret = ((row_thunk)info->call)(g[0], g[1], g[2], g[3], g[4], g[5],
                                   x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7]);
    return 0;
}

/* Fold a pure op on constants: 1 with *index (the case) and *value, or 0 */
static int
fold_const(compiler *c, int op, const _PyTraceRef *args, int nargs, int64_t *index,
           int64_t *value)
{
    if (!_PyTrace_Ops[op].pure) {
        return 0;
    }
    uint64_t v[_PyTRACE_MAX_ARGS];
    for (int i = 0; i < nargs; i++) {
        if (!is_const(c, args[i])) {
            return 0;
        }
        v[i] = (uint64_t)const_value(c, args[i]);
    }
    *index = 0;
    uint8_t rep = nargs ? c->ir->ins[args[0]].rep : _PyTRACE_REP_I64;
    if (nargs == 2 && fold_builtin(op, rep, (int64_t)v[0], (int64_t)v[1], value)) {
        return 1;
    }
    _PyTraceRet ret;
    if (call_row(op, v, nargs, &ret) < 0) {
        return 0;
    }
    *index = ret.index;
    *value = (int64_t)ret.payload;
    return 1;
}

/* Whether fact holds of value r as the trace knows it: 1, 0, or -1 */
static int
known_fact(compiler *c, int fact, _PyTraceRef r, uintptr_t type)
{
    uint8_t k = known_of(c, r)->kind;
    int number = k == _PyTRACE_KIND_INT || k == _PyTRACE_KIND_FLOAT;
    int object = k == _PyTRACE_KIND_OBJECT;
    if (k == _PyTRACE_KIND_ANY || k == _PyTRACE_KIND_IMMORTAL) {
        if (fact == _PyTRACE_FACT_EXACT && known_of(c, r)->type != 0) {
            return known_of(c, r)->type == type;
        }
        return -1;
    }
    switch (fact) {
        case _PyTRACE_FACT_INLINE_INT: return k == _PyTRACE_KIND_INT;
        case _PyTRACE_FACT_INLINE_FLOAT: return k == _PyTRACE_KIND_FLOAT;
        case _PyTRACE_FACT_INLINE_NUMBER: return number;
        case _PyTRACE_FACT_OBJECT: return object;
        case _PyTRACE_FACT_TAGGED_INDEX: return k == _PyTRACE_KIND_INDEX;
        case _PyTRACE_FACT_PRESENT: return 1;
        case _PyTRACE_FACT_EXACT:
            if (k == _PyTRACE_KIND_INT) {
                return type == (uintptr_t)&PyLong_Type;
            }
            if (k == _PyTRACE_KIND_FLOAT) {
                return type == (uintptr_t)&PyFloat_Type;
            }
            if (known_of(c, r)->type != 0) {
                return known_of(c, r)->type == type;
            }
            return -1;
    }
    return -1;
}

/* The op table's declared test facts of op (_PyTraceOpInfo.tests), or NULL */
static const _PyTraceOpInfo *
test_of(int op)
{
    return _PyTrace_Ops[op].ntests ? &_PyTrace_Ops[op] : NULL;
}

/* A test row (declared `test(...)`) on values whose facts the trace knows:
 * 1 or 0, or -1 */
static int
fold_test(compiler *c, int op, const _PyTraceRef *args)
{
    const _PyTraceOpInfo *test = test_of(op);
    if (test == NULL) {
        return -1;
    }
    int all = 1;
    for (int i = 0; i < test->ntests; i++) {
        uintptr_t type = (uintptr_t)test->tests[i].type;
        int v = known_fact(c, test->tests[i].fact, args[test->tests[i].arg], type);
        if (v == 0) {
            return 0;
        }
        all &= v == 1;
    }
    return all ? 1 : -1;
}

/* After a guard that test op of Bool cond holds: what it says of its
 * operands holds from here on */
static void
learn(compiler *c, _PyTraceRef cond)
{
    const _PyTraceIns *ins = &c->ir->ins[cond];
    const _PyTraceOpInfo *test = test_of(ins->op);
    if (test == NULL) {
        return;
    }
    const _PyTraceRef *args = _PyTraceIR_Args(c->ir, ins);
    for (int i = 0; i < test->ntests; i++) {
        known_t *k = known_of(c, args[test->tests[i].arg]);
        switch (test->tests[i].fact) {
            case _PyTRACE_FACT_INLINE_INT: k->kind = _PyTRACE_KIND_INT; break;
            case _PyTRACE_FACT_INLINE_FLOAT: k->kind = _PyTRACE_KIND_FLOAT; break;
            case _PyTRACE_FACT_OBJECT: k->kind = _PyTRACE_KIND_OBJECT; break;
            case _PyTRACE_FACT_TAGGED_INDEX: k->kind = _PyTRACE_KIND_INDEX; break;
            case _PyTRACE_FACT_EXACT:
                k->type = (uintptr_t)test->tests[i].type;
                break;
        }
    }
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

static void
set_home(compiler *c, int slot, _PyTraceRef r)
{
    c->home[slot] = r;
    if (c->nwrote < MAX_PENDING) {
        c->wrote[c->nwrote++] = (uint16_t)slot;
    }
    if (c->dirty[slot] == HOME_UNTOUCHED) {
        c->dirty_list[c->ndirty++] = (uint16_t)slot;
    }
    c->dirty[slot] = HOME_DIRTY;
    if (c->analysis) {
        c->written[slot] = 1;
    }
}

/* A snapshot of the frame as the trace has it: every home of the root frame
 * that the trace has written, with its value (a committed one marked so), and,
 * with releases, the owners to close after them */
static uint16_t
snapshot_of(compiler *c, _PyTraceSnapKind kind, uint32_t word, int releases)
{
    _PyTraceHome homes[256];
    if (c->ndirty > (int)Py_ARRAY_LENGTH(homes)) {
        (void)refuse(c, "more than %d dirty homes", (int)Py_ARRAY_LENGTH(homes));
        return _PyTRACE_NO_SNAP;
    }
    for (int i = 0; i < c->ndirty; i++) {
        int slot = c->dirty_list[i];
        uint8_t flags = c->dirty[slot] == HOME_COMMITTED ? _PyTRACE_HOME_COMMITTED : 0;
        homes[i] = (_PyTraceHome){(uint16_t)slot, 0, flags, c->home[slot]};
    }
    return _PyTraceIR_Snapshot(c->ir, kind, word, 0, homes, (uint32_t)c->ndirty,
                               c->pending, releases ? (uint32_t)c->npending : 0);
}

static uint16_t
snapshot(compiler *c, _PyTraceSnapKind kind, uint32_t word)
{
    return snapshot_of(c, kind, word, 1);
}

static uint16_t cont_snapshot(compiler *c, int start, int block, int op, int ncase,
                              _PyTraceRef payload);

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
    if (c->known[cond].truth == (want ? 2 : 1)) {
        if (_PyTraceIR_Elide(c->ir, cond, want) < 0) {
            return refuse(c, "no memory");
        }
        return 0;
    }
    if (c->known[cond].truth != 0) {
        return refuse(c, "the logged path fails a test the trace has passed");
    }
    if (c->effect && !cont) {
        return refuse(c, "a guard after the word's effects needs an out-of-line path");
    }
    _PyTraceRef test = cond;
    if (!want) {
        _PyTraceRef args[2] = {cond, konst(c, _PyTRACE_REP_BOOL, 0)};
        test = emit_pure(c, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_NONE, 0, 0, 0, 0, args, 2);
    }
    uint16_t snap = cont ? cont_snapshot(c, _PyTRACE_CONT_AT, c->cur_block, c->cur_op, -1,
                                         _PyTRACE_NO_REF)
                         : snapshot(c, _PyTRACE_SNAP_BEFORE, c->entry->word);
    if (failed(c)) {
        return -1;
    }
    emit(c, _PyTRACE_OP_trace_Guard, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF, snap, 0, 0,
         &test, 1);
    c->known[cond].truth = want ? 2 : 1;
    if (want) {
        learn(c, cond);
    }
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
    _PyTraceRef cond = emit_pure(c, op, _PyTRACE_REP_NONE, 0, 0, 0, 0, args, nargs);
    uint16_t snap = snapshot(c, _PyTRACE_SNAP_BEFORE, word);
    if (failed(c)) {
        return -1;
    }
    emit(c, _PyTRACE_OP_trace_Guard, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF, snap, 0, 0,
         &cond, 1);
    known_of(c, r)->kind = (uint8_t)kind;
    c->known[cond].truth = 2;
    return failed(c) ? -1 : 0;
}

/* Load slot's value from the frame and guard the kind of its logged tag.
 * owned: the trace takes the slot's count (a home the loop writes). */
static _PyTraceRef
load_home(compiler *c, int slot, int tag, int owned)
{
    _PyTraceRef r = emit(c, _PyTRACE_OP_obj_LoadField, _PyTRACE_REP_WORD, _PyTRACE_KIND_ANY,
                         owned ? _PyTRACE_OWN_OWNED : _PyTRACE_OWN_BORROWED,
                         owned ? _PyTRACE_NO_REF : c->frame, _PyTRACE_NO_SNAP,
                         _PyTRACE_FIELD_Frame_slots, slot, &c->frame, 1);
    if (failed(c)) {
        return _PyTRACE_NO_REF;
    }
    /* A side trace guards its homes too: its parent's facts at the exit
     * (the log's entry facts) do not hold at its start, since the exit
     * drains finalizers, which may rebind a home, after it writes them */
    int kind = tag_kind(tag);
    if (kind_guard(c, r, kind, c->start) < 0) {
        return _PyTRACE_NO_REF;
    }
    /* No snapshot holds the value before its guard: the guard's kind holds
     * wherever the value is used */
    if (kind != _PyTRACE_KIND_ANY) {
        c->ir->ins[r].kind = (uint8_t)kind;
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

/* The value of home slot.  tag: the tag class its read logged, or 0 */
static _PyTraceRef
read_slot(compiler *c, int slot, int tag)
{
    if (slot >= c->nslots) {
        (void)refuse(c, "slot %d is not a slot of the frame", slot);
        return _PyTRACE_NO_REF;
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
        c->home[slot] = load_home(c, slot, c->tag[slot], 1);
    }
    return c->home[slot];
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

static uint64_t
field_bits(const _PyIRWord *w, int offset, int bits)
{
    uint64_t x = w[offset / 64] >> (offset % 64);
    return bits >= 64 ? x : x & ((UINT64_C(1) << bits) - 1);
}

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
                c->opd[i] = (uint64_t)_PyIR_CallOperand(w, _PyIR_CallHasSelf(w[0]) + o->offset);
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
        case _PyTRACE_TPLARG_HOME:
            /* A retiring leaf's home: only a failed call's path, which a
               trace leaves by a continuation, closes homes by address */
            (void)refuse(c, "a retiring leaf's home");
            return _PyTRACE_NO_REF;
        case _PyTRACE_TPLARG_NULL:
            return konst(c, _PyTRACE_REP_WORD, 0);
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
            r = emit(c, _PyTRACE_OP_own_Dup, _PyTRACE_REP_WORD, known_of(c, h)->kind,
                     _PyTRACE_OWN_OWNED, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP, 0, 0, &h, 1);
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

/* own.TakeRange %o, L.f[%d], s[%first], %n: the owners of n elements of
 * span s, each into an element of the new object's array */
static int
expand_take_range(compiler *c, const _PyTraceTplOp *op)
{
    _PyTraceRef o = arg_ref(c, TPL_ARG(c->tpl, op, 0), _PyTRACE_REP_PTR);
    int64_t d, first, n;
    if (failed(c) || span_const(c, op, 1, &d) < 0 || span_const(c, op, 2, &first) < 0 ||
        span_const(c, op, 3, &n) < 0) {
        return -1;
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
        _PyTraceRef args[2] = {o, r};
        emit(c, _PyTRACE_OP_obj_InitField, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF,
             _PyTRACE_NO_SNAP, op->aux, d + i, args, 2);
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
    _PyTraceRef args[2] = {items, konst(c, _PyTRACE_REP_I64, -(int64_t)f->offset)};
    _PyTraceRef base = emit_pure(c, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR, 0, 0, 0, 0,
                                 args, 2);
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
        _PyTraceRef item = emit(c, _PyTRACE_OP_obj_LoadField, _PyTRACE_REP_WORD,
                                _PyTRACE_KIND_ANY, _PyTRACE_OWN_BORROWED, base,
                                _PyTRACE_NO_SNAP, _PyTRACE_FIELD_InlineValues_values, i,
                                &base, 1);
        _PyTraceRef dup = emit(c, _PyTRACE_OP_own_Dup, _PyTRACE_REP_WORD, _PyTRACE_KIND_ANY,
                               _PyTRACE_OWN_OWNED, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP, 0, 0,
                               &item, 1);
        if (failed(c)) {
            return -1;
        }
        set_home(c, slot, dup);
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

/* ---- Body ops --------------------------------------------------------- */

static int
is_field_op(int op)
{
    return op == _PyTRACE_OP_obj_LoadField || op == _PyTRACE_OP_obj_StoreField ||
           op == _PyTRACE_OP_obj_InitField;
}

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
        args[n++] = arg_ref(c, a, rep);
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

static void
consume(compiler *c, const _PyTraceTplOp *op, const _PyTraceRef *args, int nargs)
{
    for (int i = 0; i < nargs && i < 8; i++) {
        if (op->consume & (1 << i)) {
            pending_remove(c, args[i]);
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
    emit(c, _PyTRACE_OP_own_Close, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF, snap, 0, 0,
         &r, 1);
    c->effect = 1;
    return failed(c) ? -1 : 0;
}

/* ---- Calls into Python ------------------------------------------------

   A row that runs Python or polls reads the frame as the interpreter's arm
   leaves it, its Args parameter (the call's operands) through the word's
   address: trace.Flush before it stores the dirty homes and the word's
   instr_ptr, and the homes it stored are committed from then on.  A row that
   runs Python drains the finalizer queue where it returns, as the arm does
   (ROP_LEAF_DRAIN), and a guard that the frame is not disturbed (a write
   through f_locals while it ran) follows.  The edges such a row does not
   follow, and that guard, leave through continuation snapshots: the exit
   runs the rest of the word's template concretely (_PyTrace_EvalContinuation()). */

/* The most blocks of a template that a continuation walks */
#define MAX_CONT_BLOCKS 512

static int
python_row(int op)
{
    return (_PyTrace_Ops[op].effects &
            (_PyTRACE_EFFECT_runs_python | _PyTRACE_EFFECT_polls)) != 0;
}

/* Whether a row reads the frame: it runs Python or reads the call's
   operands through the word */
static int
reads_frame(const _PyTraceTplOp *op)
{
    return python_row(op->op) || _PyTrace_Ops[op->op].frame_args;
}

static int
flush(compiler *c)
{
    for (int i = 0; i < c->ndirty; i++) {
        int slot = c->dirty_list[i];
        if (c->dirty[slot] == HOME_DIRTY &&
            c->ir->ins[c->home[slot]].rep != _PyTRACE_REP_WORD) {
            return refuse(c, "a flush of slot %d, whose value is not a word", slot);
        }
    }
    uint16_t snap = snapshot(c, _PyTRACE_SNAP_BEFORE, c->entry->word);
    if (failed(c)) {
        return -1;
    }
    emit(c, _PyTRACE_OP_trace_Flush, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF, snap, 0, 0,
         NULL, 0);
    c->flushes |= c->analysis;
    for (int i = 0; i < c->ndirty; i++) {
        int slot = c->dirty_list[i];
        if (c->dirty[slot] == HOME_DIRTY) {
            c->dirty[slot] = HOME_COMMITTED;
        }
    }
    return failed(c) ? -1 : 0;
}

/* Whether the evaluation mode runs row op: a builtin it computes, or a row
   with an out-of-line copy whose operands fit the registers call_row() fills */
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
    if (op->nargs == 2 && fold_builtin(op->op, op->rep, 0, 0, &out)) {
        return 1;
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    if (info->call == NULL) {
        return 0;
    }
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
                    !fold_builtin(op->op, op->rep, x, y, &out)) {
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
        w->defined[TPL_PARAM(t, b, i)] = 1;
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
                return refuse(w->c, "a continuation reaches: %s", tpl_strings[op->aux]);
            case _PyTRACE_TPL_MISS:
                return refuse(w->c, "a continuation reaches the generic arm");
            case _PyTRACE_TPL_CHECK:
                return refuse(w->c, "a continuation reaches a check (a restart after "
                              "the word's effects)");
            case _PyTRACE_TPL_EXIT:
                if (op->aux == 2) {
                    return refuse(w->c, "a continuation reaches %s", tpl_strings[op->flags]);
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

/* A continuation snapshot of the word at template op (block, op): AT runs
   op on, CASE takes edge ncase of CASES op with payload, RETURNED takes the
   edge of the case the call at op returned (every edge but ncase, the one
   the trace follows) */
static uint16_t
cont_snapshot(compiler *c, int start, int block, int op, int ncase, _PyTraceRef payload)
{
    const _PyTraceTpl *t = c->tpl;
    if (t->nblocks > MAX_CONT_BLOCKS) {
        (void)refuse(c, "a continuation in a template of %u blocks", (unsigned)t->nblocks);
        return _PyTRACE_NO_SNAP;
    }
    cont_walk w;
    memset(&w, 0, sizeof(w));
    w.c = c;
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
        .handler = (uint16_t)(ROP_FIRST_HANDLER + (t - tpl_templates)),
        .block = (uint16_t)block, .op = (uint16_t)op, .start = (uint8_t)start,
        .ncase = (uint8_t)(ncase < 0 ? 0 : ncase), .payload = payload,
    };
    if (_PyTraceIR_Continue(c->ir, snap, &cont, values, nvalues) < 0) {
        (void)failed(c);
        return _PyTRACE_NO_SNAP;
    }
    return snap;
}

/* After a row that ran Python, whose continuation is (start, block, op,
   ncase, payload): the drain where the arm drains, then the guard that the
   frame is not disturbed */
static int
after_python(compiler *c, const _PyTraceTplOp *row, int start, int block, int op, int ncase,
             _PyTraceRef payload)
{
    c->python = 1;
    if ((_PyTrace_Ops[row->op].effects & _PyTRACE_EFFECT_runs_python) &&
        row->op != _PyTRACE_OP_leaf_drain_finalizers) {
        emit(c, _PyTRACE_OP_leaf_drain_finalizers, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF,
             _PyTRACE_NO_SNAP, 0, 0, &c->thread, 1);
    }
    _PyTraceRef d = emit(c, _PyTRACE_OP_obj_LoadField, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF,
                         _PyTRACE_NO_SNAP, _PyTRACE_FIELD_Frame_disturbed, 0, &c->frame, 1);
    if (failed(c)) {
        return -1;
    }
    _PyTraceRef args[2] = {d, konst(c, c->ir->ins[d].rep, 0)};
    _PyTraceRef test = emit_pure(c, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_NONE, 0, 0, 0, 0, args, 2);
    uint16_t snap = cont_snapshot(c, start, block, op, ncase, payload);
    if (failed(c)) {
        return -1;
    }
    emit(c, _PyTRACE_OP_trace_Guard, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF, snap, 0, 0,
         &test, 1);
    return failed(c) ? -1 : 0;
}

/* A load of the field that the allocator of its object set from its size
 * operand (the op table's sets): that operand, or NO_REF */
static _PyTraceRef
allocated_field(compiler *c, const _PyTraceTplOp *op, const _PyTraceRef *args, int n,
                int64_t imm)
{
    if (op->op != _PyTRACE_OP_obj_LoadField || n != 1 || imm != -1) {
        return _PyTRACE_NO_REF;
    }
    const _PyTraceIns *o = &c->ir->ins[args[0]];
    if (o->op == _PyTRACE_OP_val_AsObject) {
        o = &c->ir->ins[_PyTraceIR_Args(c->ir, o)[0]];
    }
    if (o->op >= _PyTRACE_OP_COUNT || _PyTrace_Ops[o->op].sets != op->aux || o->nargs < 1) {
        return _PyTRACE_NO_REF;
    }
    return _PyTraceIR_Args(c->ir, o)[0];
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
        int known = known_fact(c, fact, v, (uintptr_t)info->requires[i].type);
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

static int
expand_op(compiler *c, const _PyTraceTplOp *op)
{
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
            r = emit(c, op->op, _PyTRACE_REP_WORD, known_of(c, args[0])->kind, _PyTRACE_OWN_OWNED,
                     _PyTRACE_NO_REF, _PyTRACE_NO_SNAP, 0, 0, args, 1);
            c->known[r] = c->known[args[0]];
            c->known[r].truth = 0;
            c->known[r].root1 = known_root(c, args[0]) + 1;
            pending_add(c, r);
        }
    }
    else {
        int64_t index, value;
        int t;
        if (is_field_op(op->op)) {
            /* A field op's result has its field's rep (_PyTraceIR_Emit) */
            rep = op->rep;
        }
        else if (rep == _PyTRACE_REP_ANY) {
            rep = n ? c->ir->ins[args[0]].rep : _PyTRACE_REP_I64;
        }
        if (fold_const(c, op->op, args, n, &index, &value)) {
            r = konst(c, rep, value);
        }
        else if ((t = fold_test(c, op->op, args)) >= 0) {
            r = konst(c, _PyTRACE_REP_BOOL, t);
        }
        else if (_PyTrace_Ops[op->op].pure && !is_field_op(op->op)) {
            uint16_t v = op->dst == _PyTRACE_TPL_NO_VALUE ? 0 : TPL_VALUE(c->tpl, op->dst);
            _PyTraceRef keeper;
            uint8_t own = own_of(c, op->dst, rep, &keeper);
            if (own == _PyTRACE_OWN_BORROWED && n && c->ir->ins[args[0]].rep == _PyTRACE_REP_PTR) {
                /* A pure row's borrowed word (val.FromObject) is the
                 * object's, which may be counted: its keeper is the pointer
                 * it views, so an own.Dup of it takes a count */
                keeper = args[0];
            }
            r = emit(c, op->op, _PyTRACE_REP_NONE, (uint8_t)_PyTRACE_TPLV_KIND(v), own,
                     keeper, _PyTRACE_NO_SNAP, 0, 0, args, n);
        }
        else if ((r = allocated_field(c, op, args, n, imm)) != _PyTRACE_NO_REF) {
            /* The init field its allocator set from its size operand */
        }
        else {
            if (reads_frame(op) && flush(c) < 0) {
                return -1;
            }
            uint16_t v = op->dst == _PyTRACE_TPL_NO_VALUE ? 0 : TPL_VALUE(c->tpl, op->dst);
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
            r = emit(c, op->op, _PyTRACE_REP_NONE, (uint8_t)_PyTRACE_TPLV_KIND(v), own, keeper,
                     snap, is_field_op(op->op) ? op->aux : 0, imm, args, n);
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
        return after_python(c, op, _PyTRACE_CONT_AT, c->cur_block, c->cur_op + 1, -1,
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
        r = emit_pure(c, _PyTRACE_OP_val_AsObject, _PyTRACE_REP_NONE, 0, 0, 0, 0, &r, 1);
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
    return emit_pure(c, _PyTRACE_OP_trace_Const, _PyTRACE_REP_WORD, _PyTRACE_KIND_ANY,
                     w == 0 ? _PyTRACE_OWN_UNCOUNTED : _PyTRACE_OWN_BORROWED, 0, w, NULL, 0);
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
        trails &= e->trail != _PyTRACE_TPL_NO_TRAIL;
        if (e->freq != 2) {
            hot++;
            last_hot = i;
        }
    }
    if (live == 1) {
        return last_live;
    }
    if (hot == 1) {
        return last_hot;
    }
    if (live > 1 && trails && c->ncases < c->entry->ncases) {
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

/* A test row's facts on the logged operands: 1, 0, or -1 */
static int fact_holds(const _PyTraceFact *f, int fact, uintptr_t type);

static int
logged_test(compiler *c, _PyTraceRef cond)
{
    const _PyTraceIns *ins = &c->ir->ins[cond];
    const _PyTraceOpInfo *test = test_of(ins->op);
    if (test == NULL) {
        return -1;
    }
    const _PyTraceRef *args = _PyTraceIR_Args(c->ir, ins);
    for (int i = 0; i < test->ntests; i++) {
        const _PyTraceFact *f = logged_fact_of(c, args[test->tests[i].arg]);
        if (f == NULL) {
            return -1;
        }
        uintptr_t type = (uintptr_t)test->tests[i].type;
        if (!fact_holds(f, test->tests[i].fact, type)) {
            return 0;
        }
    }
    return 1;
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
    if (npayload == 1) {
        if (payload == _PyTRACE_NO_REF) {
            return refuse(c, "an edge with a payload from an op without one");
        }
        c->val[TPL_PARAM(c->tpl, b, 0)] = payload;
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
    int chosen;
    if (is_const(c, cond)) {
        chosen = const_value(c, cond) ? 0 : 1;
    }
    else if (c->known[cond].truth) {
        chosen = c->known[cond].truth == 2 ? 0 : 1;
    }
    else {
        chosen = settle(c, op->aux, 2);
        if (chosen < 0) {
            int t = logged_test(c, cond);
            chosen = t < 0 ? -1 : !t;
        }
        if (chosen < 0) {
            return refuse(c, "the case edge at block %u is not settled by the log",
                          (unsigned)(op - TPL_OP(c->tpl, 0)));
        }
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
    if (fold_const(c, op->op, args, n, &index, &value)) {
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
        /* A row that runs Python, and a call after one or with a
           post-action case it does not follow, leave by the cases they do
           not follow through a continuation (Calls into Python) */
        int python = python_row(op->op);
        int post = post_action_untaken(c, op->aux, op->flags, chosen);
        int returned = python || ((c->python || post) &&
                                  info->lowering == _PyTRACE_LOWER_CALL);
        if (post && !returned) {
            return refuse(c, "a post-action case not taken of %s, which is not a call",
                          info->name);
        }
        if (reads_frame(op) && flush(c) < 0) {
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
        uint8_t kind = pvalue == _PyTRACE_TPL_NO_VALUE ? 0
                       : (uint8_t)_PyTRACE_TPLV_KIND(TPL_VALUE(c->tpl, pvalue));
        payload = emit(c, op->op, _PyTRACE_REP_NONE, kind, own, keeper, snap, 0, chosen,
                       args, n);
        if (own == _PyTRACE_OWN_OWNED) {
            pending_add(c, payload);
        }
        consume(c, op, args, n);
        if (effectful(op->op)) {
            c->effect = 1;
        }
        if (pvalue == _PyTRACE_TPL_NO_VALUE) {
            payload = _PyTRACE_NO_REF;
        }
        if (python && after_python(c, op, _PyTRACE_CONT_CASE, c->cur_block, c->cur_op, chosen,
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
        t = template_of(tpl_candidates[t->cands]);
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
                uint8_t have = known_of(c, c->home[slot])->kind;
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
    c->effect = c->published = c->ncases = c->python = 0;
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
                            r = emit(c, _PyTRACE_OP_own_Dup, _PyTRACE_REP_WORD,
                                     known_of(c, h)->kind, _PyTRACE_OWN_OWNED, _PyTRACE_NO_REF,
                                     _PyTRACE_NO_SNAP, 0, 0, &h, 1);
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
                    if (c->ir->ins[r].rep != _PyTRACE_REP_WORD ||
                        c->ir->ins[r].own == _PyTRACE_OWN_BORROWED) {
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
                case _PyTRACE_TPL_TAKE_RANGE:
                    status = expand_take_range(c, op);
                    break;
                case _PyTRACE_TPL_PUBLISH_ITEMS:
                    status = expand_publish_items(c, op);
                    break;
                case _PyTRACE_TPL_CLOSE_ITEMS:
                    status = expand_close_items(c);
                    break;
                case _PyTRACE_TPL_UNSUPPORTED:
                    status = refuse(c, "%s", tpl_strings[op->aux]);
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
                    if (op->aux == 0) {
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
                        return refuse(c, "%s", tpl_strings[op->flags]);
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

/* The backedge word: the loop's poll (trace.PollGuard) and, at the log's
 * end, the phis' backedge values with the kind guards they need */
static int
expand_backedge(compiler *c, int last)
{
    if (!last || c->side) {
        if (c->analysis) {
            return 0;
        }
        uint16_t snap = snapshot(c, _PyTRACE_SNAP_BEFORE, c->entry->word);
        emit(c, _PyTRACE_OP_trace_PollGuard, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF, snap,
             0, 0, NULL, 0);
        return failed(c) ? -1 : 0;
    }
    if (c->next != c->log->header) {
        return refuse(c, "the loop does not close at its header");
    }
    if (c->analysis) {
        return 0;
    }
    for (int slot = 0; slot < c->nslots; slot++) {
        _PyTraceRef phi = c->phi[slot];
        if (c->cleared[slot] && !(is_const(c, c->home[slot]) &&
                                  const_value(c, c->home[slot]) == 0)) {
            return refuse(c, "slot %d is not NULL at the iteration's end", slot);
        }
        if (phi == _PyTRACE_NO_REF) {
            continue;
        }
        _PyTraceRef back = c->home[slot];
        /* kind_guard emits, which may move c->ir->ins: read the phi first */
        uint8_t phi_kind = c->ir->ins[phi].kind;
        uint8_t phi_own = c->ir->ins[phi].own;
        if (phi_kind != _PyTRACE_KIND_ANY && known_of(c, back)->kind != phi_kind) {
            if (kind_guard(c, back, phi_kind, c->entry->word) < 0) {
                return -1;
            }
        }
        if (phi_own == _PyTRACE_OWN_OWNED && !uncounted(c, back) &&
            c->ir->ins[back].own != _PyTRACE_OWN_OWNED) {
            return refuse(c, "slot %d carries a borrow round the loop", slot);
        }
        c->ir->operands[c->ir->ins[phi].args + 1] = back;
    }
    uint16_t snap = snapshot(c, _PyTRACE_SNAP_BEFORE, c->entry->word);
    emit(c, _PyTRACE_OP_trace_PollGuard, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF, snap, 0, 0,
         NULL, 0);
    return failed(c) ? -1 : 0;
}

/* The facts of a logged operand: whether fact holds of it */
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
        case _PyTRACE_FACT_EXACT:
            return object ? f->type == type
                   : tag == _PyTrace_TAG_INT ? type == (uintptr_t)&PyLong_Type
                   : tag == _PyTrace_TAG_FLOAT ? type == (uintptr_t)&PyFloat_Type
                   : 0;
    }
    return 1;
}

/* Whether candidate t of a generic word stands in for it on the logged
 * path (§6.3, trace-local specialization): its member and the slot classes
 * it fixes are the word's, it reads no feedback (its admission is by tag
 * tests alone), and no fact that its guards require of an operand
 * (tpl_admits, from the declared tests) is contradicted by the logged
 * facts */
static int
admits(compiler *c, const _PyTraceTpl *t)
{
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
    for (int i = 0; i < t->nadmits; i++) {
        const _PyTraceTplAdmit *a = &tpl_admits[t->admits + i];
        for (int m = 0; m < c->entry->nfacts; m++) {
            const _PyTraceFact *f = &c->entry->facts[m];
            if (f->operand == a->position && !fact_holds(f, a->fact, (uintptr_t)a->type)) {
                return 0;
            }
        }
    }
    return 1;
}

/* Whether the logged facts satisfy t's admission facts */
static int
facts_admit(compiler *c, const _PyTraceTpl *t)
{
    for (int i = 0; i < t->nadmits; i++) {
        const _PyTraceTplAdmit *a = &tpl_admits[t->admits + i];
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
        if (_PyRop_Arms[i].family == family && tpl_templates[i].ncands > 0) {
            return &tpl_templates[i];
        }
    }
    return NULL;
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
            const _PyTraceTpl *cand = template_of(tpl_candidates[t->cands + i]);
            if (cand != NULL && cand->traceable && !cand->backedge && cand->calls == calls &&
                admits(c, cand)) {
                return cand;
            }
        }
    }
    /* A generic arm that runs Python is its own last candidate */
    if (t->traceable) {
        return t;
    }
    if (quiet) {
        return NULL;
    }
    if (t->ncands > 0) {
        (void)refuse(c, "no candidate of the generic arm admits the logged facts");
    }
    else {
        (void)refuse(c, "the arm is not traceable: %s", tpl_strings[t->reason]);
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
    {ROP_FAMILY_Call, ROP_HANDLER_Call_Generic, _PyTRACE_OP_leaf_call_native},
    {ROP_FAMILY_CallKw, ROP_HANDLER_CallKw_Generic, _PyTRACE_OP_leaf_call_native},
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
    _PyTraceRef ok = emit(c, _PyTRACE_OP_trace_CStackOk, _PyTRACE_REP_BOOL, 0, 0,
                          _PyTRACE_NO_REF, _PyTRACE_NO_SNAP, 0, 0, NULL, 0);
    if (failed(c) || guard_with(c, ok, 1, 0) < 0) {
        return -1;
    }
    return expand_from(c, block);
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
        if (c->entry->depth != 0) {
            return refuse(c, "a callee's word the compiler does not skip");
        }
        int block;
        c->tpl = entry_template(c, &block);
        if (c->tpl == NULL) {
            return -1;
        }
        c->ir->loc = LOC(c->k, c->tpl, 0);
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

static void
reset_frame_state(compiler *c)
{
    for (int i = 0; i < c->nslots; i++) {
        c->home[i] = _PyTRACE_NO_REF;
        c->phi[i] = _PyTRACE_NO_REF;
    }
    memset(c->dirty, 0, c->nslots);
    c->ndirty = 0;
    c->entry = NULL;
    c->tpl = NULL;
}

/* The second walk: the loads and kind guards of the homes the loop reads
 * or writes, trace.Loop, a phi per written home, then the iteration */
static int
emit_loop(compiler *c)
{
    c->thread = emit(c, _PyTRACE_OP_trace_Thread, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF,
                     _PyTRACE_NO_SNAP, 0, 0, NULL, 0);
    c->frame = emit(c, _PyTRACE_OP_trace_Frame, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF,
                    _PyTRACE_NO_SNAP, 0, 0, NULL, 0);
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
            c->home[slot] = load_home(c, slot, c->tag[slot], c->written[slot]);
            if (failed(c)) {
                return -1;
            }
        }
    }
    emit(c, _PyTRACE_OP_trace_Loop, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF,
         _PyTRACE_NO_SNAP, 0, 0, NULL, 0);
    for (int slot = 0; slot < c->nslots; slot++) {
        if (!c->written[slot] || c->cleared[slot]) {
            continue;
        }
        /* The entry value takes the home's count; the slot is dirty from
         * here on (the backedge value replaces the second operand) */
        _PyTraceRef entry = c->home[slot];
        const _PyTraceIns *e = &c->ir->ins[entry];
        _PyTraceRef args[2] = {entry, entry};
        _PyTraceRef phi = emit(c, _PyTRACE_OP_trace_Phi, e->rep, e->kind, e->own,
                               _PyTRACE_NO_REF, _PyTRACE_NO_SNAP, 0, 0, args, 2);
        if (failed(c)) {
            return -1;
        }
        known_of(c, phi)->kind = known_of(c, entry)->kind;
        c->phi[slot] = phi;
        set_home(c, slot, phi);
    }
    return walk(c);
}

/* The second walk of a side log: the loads of the homes it reads or
 * writes, the written ones dirty from the start, then the words and the
 * link at the root's header */
static int
emit_side(compiler *c)
{
    c->thread = emit(c, _PyTRACE_OP_trace_Thread, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF,
                     _PyTRACE_NO_SNAP, 0, 0, NULL, 0);
    c->frame = emit(c, _PyTRACE_OP_trace_Frame, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF,
                    _PyTRACE_NO_SNAP, 0, 0, NULL, 0);
    for (int slot = 0; slot < c->nslots; slot++) {
        if (c->cleared[slot]) {
            c->home[slot] = konst(c, _PyTRACE_REP_WORD, 0);
        }
        else if (c->read_first[slot] || c->written[slot]) {
            c->home[slot] = load_home(c, slot, c->tag[slot], c->written[slot]);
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
    emit(c, _PyTRACE_OP_trace_Link, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF, snap, 0, 0,
         NULL, 0);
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

/* Passes 5, 6 and snapshot sharing on the emitted trace, then pass 7.  An
 * assert build verifies the emitted trace first, so that a refusal names
 * the emitter or the passes. */
static int
optimize(_PyTraceIR **ir, char *why, size_t size)
{
#ifndef NDEBUG
    if (_PyTraceIR_Verify(*ir, why, size) < 0) {
        return -1;
    }
#endif
    _PyTraceOptStats stats = (*ir)->opt;
    if (_PyTraceOpt_Run(ir, _PyTraceOpt_Passes(), &stats) < 0) {
        PyOS_snprintf(why, size, "the optimizer failed (memory)");
        return -1;
    }
    (*ir)->opt = stats;
    return _PyTraceIR_Verify(*ir, why, size);
}

static void
free_compiler(compiler *c)
{
    PyMem_RawFree(c->known);
    _PyTraceOpt_Free(c->opt);
    c->opt = NULL;
    PyMem_RawFree(c->home);
}

_PyTraceIR *
_PyTrace_CompileLog(PyThreadState *tstate, const _PyTraceLog *log, char *why, size_t size)
{
    (void)tstate;
    compiler c;
    memset(&c, 0, sizeof(c));
    c.log = log;
    c.why = why;
    c.whysize = size;
    why[0] = '\0';
    _PyTraceIR scratch_check = {0};
    c.ir = &scratch_check;  // refusals before any trace exists
    if (check_log(&c) < 0) {
        return NULL;
    }
    c.code = log->codes[0].code;
    _PyCodeExec *exec = c.code->_co_exec;
    if (exec == NULL) {
        (void)refuse(&c, "the root code has no executing copy");
        return NULL;
    }
    c.words = exec->words;
    c.nslots = _PyFrame_NumSlotsForCodeObject(c.code);
    tpl_init_consts(c.consts);
    /* One block for the slot arrays */
    size_t n = (size_t)c.nslots;
    char *mem = PyMem_RawCalloc(1, n * (3 * sizeof(_PyTraceRef) + sizeof(uint16_t) + 5) + 16);
    if (mem == NULL) {
        (void)refuse(&c, "no memory");
        return NULL;
    }
    c.home = (_PyTraceRef *)mem;
    c.phi = c.home + n;
    c.dirty_list = (uint16_t *)(c.phi + n);
    c.dirty = (uint8_t *)(c.dirty_list + n);
    c.read_first = c.dirty + n;
    c.written = c.read_first + n;
    c.tag = c.written + n;
    c.cleared = c.tag + n;
    c.side = log->side;
    c.start = log->side ? log->entries[0].word : log->header;

    /* The first walk, into a scratch trace */
    _PyTraceIR *ir = _PyTraceIR_New(0);
    if (ir == NULL) {
        (void)refuse(&c, "no memory");
        free_compiler(&c);
        return NULL;
    }
    c.ir = ir;
    c.opt = _PyTraceOpt_New(ir, _PyTraceOpt_Passes());
    if (c.opt == NULL) {
        _PyTraceIR_Free(ir);
        c.ir = &scratch_check;
        (void)refuse(&c, "no memory");
        free_compiler(&c);
        return NULL;
    }
    c.analysis = 1;
    reset_frame_state(&c);
    c.thread = emit(&c, _PyTRACE_OP_trace_Thread, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF,
                    _PyTRACE_NO_SNAP, 0, 0, NULL, 0);
    c.frame = emit(&c, _PyTRACE_OP_trace_Frame, _PyTRACE_REP_NONE, 0, 0, _PyTRACE_NO_REF,
                   _PyTRACE_NO_SNAP, 0, 0, NULL, 0);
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
            c.tag[slot] = kind_tag(known_of(&c, h)->kind);
        }
    }
    _PyTraceOpt_Free(c.opt);
    c.opt = NULL;
    _PyTraceIR_Free(ir);
    if (status < 0) {
        c.ir = &scratch_check;
        free_compiler(&c);
        return NULL;
    }

    /* The second walk, into the trace */
    ir = _PyTraceIR_New(0);
    if (ir == NULL) {
        c.ir = &scratch_check;
        (void)refuse(&c, "no memory");
        free_compiler(&c);
        return NULL;
    }
    c.ir = ir;
    c.opt = _PyTraceOpt_New(ir, _PyTraceOpt_Passes());
    if (c.opt == NULL) {
        _PyTraceIR_Free(ir);
        c.ir = &scratch_check;
        (void)refuse(&c, "no memory");
        free_compiler(&c);
        return NULL;
    }
    c.analysis = 0;
    reset_frame_state(&c);
    memset(c.known, 0, c.known_cap * sizeof(known_t));
    status = c.side ? emit_side(&c) : emit_loop(&c);
    if (status == 0) {
        ir->opt = *_PyTraceOpt_Stats(c.opt);
        /* The guards guard() found passed are the engine's too */
        ir->opt.guards_elided = ir->nelided;
    }
    free_compiler(&c);
    status = status < 0 ? -1 : optimize(&ir, why, size);
    if (status < 0) {
        _PyTraceIR_Free(ir);
        return NULL;
    }
    return ir;
}

/* ---- The evaluation mode (§6.3, §7) ------------------------------------

   The walker's concrete form: it runs one word's template on the frame's
   homes, calling the rows' out-of-line copies, so that a differential test
   compares each traceable arm's template with the interpreter's own arm on
   the same state (Tools/cases_generator/rop_differential.py). */

typedef struct {
    PyThreadState *tstate;
    _PyInterpreterFrame *frame;
    const _PyIRWord *words;
    uint32_t word;
    const _PyTraceTpl *tpl;
    int64_t consts[_PyTRACE_TPL_NCONSTS];
    uint64_t opd[_PyTRACE_TPL_MAX_OPERANDS];
    uint8_t opd_local[_PyTRACE_TPL_MAX_OPERANDS];
    uint64_t val[_PyTRACE_TPL_MAX_VALUES];
    recipe_t recipes[MAX_RECIPES];
    uint64_t recipe_values[MAX_RECIPES][MAX_RECIPE_FIELDS];
    int nrecipes;
    uint64_t items_old[MAX_PENDING];    // PUBLISH_ITEMS's old values
    int nitems_old;
    char *why;
    size_t whysize;
} evaluator;

#define EVAL_RECIPE (UINT64_C(0xFEED) << 48)

static int
eval_refuse(evaluator *e, const char *format, ...)
{
    va_list va;
    va_start(va, format);
    PyOS_vsnprintf(e->why, e->whysize, format, va);
    va_end(va);
    return -1;
}

static uint64_t
eval_arg(evaluator *e, const _PyTraceTplArg *a)
{
    switch (a->kind) {
        case _PyTRACE_TPLARG_VALUE: return e->val[a->index];
        case _PyTRACE_TPLARG_CONST: return (uint64_t)e->consts[a->index];
        case _PyTRACE_TPLARG_IMM: return e->opd[a->index];
        case _PyTRACE_TPLARG_TARGET: return (uint64_t)(uintptr_t)&e->words[e->opd[a->index]];
        case _PyTRACE_TPLARG_THREAD: return (uint64_t)(uintptr_t)e->tstate;
        case _PyTRACE_TPLARG_FRAME: return (uint64_t)(uintptr_t)e->frame;
        case _PyTRACE_TPLARG_SITE: return (uint64_t)(uintptr_t)&e->words[e->word];
        case _PyTRACE_TPLARG_HOME:
            return (uint64_t)(uintptr_t)&e->frame->base[e->opd[a->index]];
        case _PyTRACE_TPLARG_NEXT:
            return (uint64_t)(uintptr_t)&e->words[e->word + (e->tpl->size ? e->tpl->size
                : (uint32_t)_PyIR_WordLength(e->words[e->word]))];
        case _PyTRACE_TPLARG_FB:
            for (int i = 0; i < e->tpl->noperands; i++) {
                if (TPL_OPERAND(e->tpl, i)->kind == _PyTRACE_TPLOPD_FB) {
                    return (uint64_t)(uintptr_t)_PyIR_FbEntry(e->words, (uint32_t)e->opd[i]);
                }
            }
            return 0;
    }
    return 0;
}

static uint64_t
load_bytes(const char *p, int size, int is_signed)
{
    switch (size) {
        case 1: return is_signed ? (uint64_t)*(const int8_t *)p : *(const uint8_t *)p;
        case 2: return is_signed ? (uint64_t)*(const int16_t *)p : *(const uint16_t *)p;
        case 4: return is_signed ? (uint64_t)*(const int32_t *)p : *(const uint32_t *)p;
        default: return *(const uint64_t *)p;
    }
}

static void
store_bytes(char *p, int size, uint64_t v)
{
    switch (size) {
        case 1: *(uint8_t *)p = (uint8_t)v; break;
        case 2: *(uint16_t *)p = (uint16_t)v; break;
        case 4: *(uint32_t *)p = (uint32_t)v; break;
        default: *(uint64_t *)p = v;
    }
}

/* A field op: obj, its index (or -1 for the member itself) and, for a
 * store, the value; a store of an owning word yields the old owner */
static uint64_t
eval_field(int op, int field, uint64_t obj, int64_t index, uint64_t value)
{
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[field];
    char *base = (char *)(uintptr_t)obj + f->offset;
    if (f->shape == _PyTRACE_SHAPE_POINTED) {
        base = *(char **)base;
    }
    if (index < 0 && f->shape != _PyTRACE_SHAPE_SCALAR) {
        return (uint64_t)(uintptr_t)base;
    }
    char *at = index < 0 ? base : base + index * f->size;
    if (op == _PyTRACE_OP_obj_LoadField) {
        return load_bytes(at, f->size, f->is_signed);
    }
    uint64_t old = f->owned ? load_bytes(at, 8, 0) : 0;
    store_bytes(at, f->size, value);
    return old;
}

/* The operands of a template op as values, with a field op's index */
static int
eval_args(evaluator *e, const _PyTraceTplOp *op, uint64_t *args, int64_t *index)
{
    int n = 0;
    *index = -1;
    for (int i = 0; i < op->nargs; i++) {
        const _PyTraceTplArg *a = TPL_ARG(e->tpl, op, i);
        if (is_field_op(op->op) && i == 1) {
            if (a->kind != _PyTRACE_TPLARG_NOINDEX) {
                *index = (int64_t)eval_arg(e, a);
            }
            continue;
        }
        args[n++] = eval_arg(e, a);
    }
    return n;
}

/* Op op on args, or -1 with no copy to call: *index the case taken */
/* Close an owner where the arm drains: its finalizers run before the word
 * goes on */
static void
eval_close(evaluator *e, uint64_t word)
{
    if (_PyTrace_RefClose(word)) {
        _PyFinalizerQueue_DrainPending(e->tstate);
    }
}

static int
eval_row(evaluator *e, const _PyTraceTplOp *op, const uint64_t *args, int n, int64_t field_index,
         int64_t *index, uint64_t *out)
{
    *index = 0;
    switch (op->op) {
        case _PyTRACE_OP_obj_LoadField:
        case _PyTRACE_OP_obj_StoreField:
        case _PyTRACE_OP_obj_InitField:
            *out = eval_field(op->op, op->aux, args[0], field_index, n > 1 ? args[1] : 0);
            return 0;
        case _PyTRACE_OP_obj_AddressAt:
            *out = args[0] + args[1];
            return 0;
        case _PyTRACE_OP_own_Dup:
            _PyTrace_RefDup(args[0]);
            *out = args[0];
            return 0;
        case _PyTRACE_OP_own_Close:
            eval_close(e, args[0]);
            return 0;
    }
    int64_t v;
    if (n == 2 && fold_builtin(op->op, op->rep, (int64_t)args[0], (int64_t)args[1], &v)) {
        *out = (uint64_t)v;
        return 0;
    }
    _PyTraceRet ret;
    if (call_row(op->op, args, n, &ret) < 0) {
        return eval_refuse(e, "%s has no out-of-line copy", _PyTrace_Ops[op->op].name);
    }
    *index = ret.index;
    *out = ret.payload;
    return 0;
}

static int
eval_edge(evaluator *e, int edge, uint64_t payload, int *block)
{
    const _PyTraceTplEdge *ed = TPL_EDGE(e->tpl, edge);
    if (ed->block == _PyTRACE_TPL_NO_BLOCK) {
        *block = -2;            // a miss
        return 0;
    }
    const _PyTraceTplBlock *b = TPL_BLOCK(e->tpl, ed->block);
    int npayload = b->nparams - ed->nargs;
    uint64_t bound[_PyTRACE_TPL_MAX_VALUES];
    for (int i = 0; i < ed->nargs; i++) {
        bound[i] = eval_arg(e, TPL_EDGE_ARG(e->tpl, ed, i));
    }
    if (npayload == 1) {
        e->val[TPL_PARAM(e->tpl, b, 0)] = payload;
    }
    for (int i = 0; i < ed->nargs; i++) {
        e->val[TPL_PARAM(e->tpl, b, npayload + i)] = bound[i];
    }
    *block = ed->block;
    return 0;
}

static PyValue *
eval_home(evaluator *e, int operand)
{
    return &e->frame->base[e->opd[operand]];
}

/* Home j of span operand i, as span_slot() finds it */
static PyValue *
eval_span_home(evaluator *e, int i, int j)
{
    int first = 0;
    for (int p = TPL_OPERAND(e->tpl, i)->prior; p != _PyTRACE_TPL_NO_OPERAND;
         p = TPL_OPERAND(e->tpl, p)->prior) {
        first += (int)e->opd[p];
    }
    const _PyTraceTplOperand *o = TPL_OPERAND(e->tpl, i);
    return &e->frame->base[_PyIR_SpanElementAt(&e->words[e->word], o->nhead, o->fixed,
                                               first + j)];
}

static int
eval_take_range(evaluator *e, const _PyTraceTplOp *op)
{
    const _PyTraceTplArg *a = TPL_ARG(e->tpl, op, 0);
    uint64_t o = eval_arg(e, a);
    int64_t d = (int64_t)eval_arg(e, TPL_ARG(e->tpl, op, 1));
    int64_t first = (int64_t)eval_arg(e, TPL_ARG(e->tpl, op, 2));
    int64_t n = (int64_t)eval_arg(e, TPL_ARG(e->tpl, op, 3));
    int nlocals = _PyCode_IRFixed(_PyFrame_GetCode(e->frame));
    for (int64_t i = 0; i < n; i++) {
        PyValue *home = eval_span_home(e, op->flags, (int)(first + i));
        uint64_t w;
        if (home - e->frame->base < nlocals) {
            w = _PyTrace_HomeWord(home);
            _PyTrace_RefDup(w);
        }
        else {
            w = _PyTrace_TakeHomeWord(e->frame, home);
        }
        (void)eval_field(_PyTRACE_OP_obj_InitField, op->aux, o, d + i, w);
    }
    return 0;
}

static int
eval_publish_items(evaluator *e, const _PyTraceTplOp *op)
{
    const PyValue *items = (const PyValue *)(uintptr_t)eval_arg(e, TPL_ARG(e->tpl, op, 0));
    int n = (int)e->opd[op->aux];
    if (n > MAX_PENDING) {
        return eval_refuse(e, "a span of more than %d homes", MAX_PENDING);
    }
    for (int i = 0; i < n; i++) {
        PyValue *home = eval_span_home(e, op->aux, i);
        e->items_old[e->nitems_old++] = _PyTrace_HomeWord(home);
        uint64_t w = _PyTrace_HomeWord(&items[i]);
        _PyTrace_RefDup(w);
        _PyTrace_WriteHomeWord(e->frame, home, w);
    }
    return 0;
}

/* The release of a call's temporaries (Python/ceval_call.c), which
   ARGS_SPEND names */
extern void _PyRop_SpendArgs(_PyInterpreterFrame *frame, const _PyIRWord *head,
                             const PyValue *kept);

/* Decode the operands of the word at index word of frame for template t */
static void
eval_init(evaluator *e, PyThreadState *tstate, _PyInterpreterFrame *frame, uint32_t word,
          const _PyTraceTpl *t, char *why, size_t size)
{
    memset(e, 0, offsetof(evaluator, val));
    e->nrecipes = 0;
    e->nitems_old = 0;
    e->tstate = tstate;
    e->frame = frame;
    e->words = frame->ir_words;
    e->word = word;
    e->why = why;
    e->whysize = size;
    why[0] = '\0';
    e->tpl = t;
    tpl_init_consts(e->consts);
    /* Decode as the compiler does */
    const _PyIRWord *w = &e->words[word];
    for (int i = 0; i < t->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        uint64_t v = field_bits(w, o->offset, o->bits);
        if (o->kind == _PyTRACE_TPLOPD_HOME) {
            e->opd[i] = v + o->part;
            e->opd_local[i] = o->local == 1 || (o->local == 0 && ((w[0] >> o->flag) & 1));
        }
        else if (o->kind == _PyTRACE_TPLOPD_TARGET) {
            int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, (int64_t)(v << (64 - o->bits)),
                                                  64 - o->bits);
            e->opd[i] = (uint64_t)((int64_t)word + 1 + d);
        }
        else if (o->kind == _PyTRACE_TPLOPD_CALL_HOME) {
            e->opd[i] = (uint64_t)_PyIR_CallOperand(w, _PyIR_CallHasSelf(w[0]) + o->offset);
            e->opd_local[i] = 0;
        }
        else {
            e->opd[i] = v;
        }
    }
}

/* Run the template from op first of block: 0, the word went on to *next;
   1, a miss or a failed check; 2, a raise at the error entry *entry whose
   origin is the word *next; -1, a refusal */
static int
eval_run(evaluator *e, int block, int first, uint32_t *next, uint32_t *entry)
{
    const _PyTraceTpl *t = e->tpl;
    _PyInterpreterFrame *frame = e->frame;
    uint32_t word = e->word;
    for (;;) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, block);
        int to = -1;
        for (int i = first; i < b->nops && to == -1; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            uint64_t args[_PyTRACE_MAX_ARGS + 1], out = 0;
            int64_t index, field_index;
            switch (op->code) {
                case _PyTRACE_TPL_OP: {
                    int n = eval_args(e, op, args, &field_index);
                    if (eval_row(e, op, args, n, field_index, &index, &out) < 0) {
                        return -1;
                    }
                    if (index != 0) {
                        /* A case the body does not name (expand_op) */
                        _PyTrace_DropPayload(index, out, _PyTrace_Ops[op->op].owned);
                        return eval_refuse(e, "%s took case %lld, which traces leave by",
                                           _PyTrace_Ops[op->op].name, (long long)index);
                    }
                    break;
                }
                case _PyTRACE_TPL_COUNT:
                    out = e->opd[op->aux];
                    break;
                case _PyTRACE_TPL_TAKE_RANGE:
                    eval_take_range(e, op);
                    break;
                case _PyTRACE_TPL_PUBLISH_ITEMS:
                    if (eval_publish_items(e, op) < 0) {
                        return -1;
                    }
                    break;
                case _PyTRACE_TPL_CLOSE_ITEMS:
                    for (int k = 0; k < e->nitems_old; k++) {
                        eval_close(e, e->items_old[k]);
                    }
                    e->nitems_old = 0;
                    break;
                case _PyTRACE_TPL_CONST:
                    out = eval_arg(e, TPL_ARG(t, op, 0));
                    break;
                case _PyTRACE_TPL_VIEW: {
                    const _PyTraceTplArg *a = TPL_ARG(t, op, 0);
                    out = eval_arg(e, a);
                    if (op->rep == _PyTRACE_REP_PTR && a->kind == _PyTRACE_TPLARG_VALUE &&
                        _PyTRACE_TPLV_REP(TPL_VALUE(t, a->index)) == _PyTRACE_REP_WORD) {
                        /* A layout's view of an object's word is its pointer */
                        out = _PyTrace_ObjectOfWord(out);
                    }
                    break;
                }
                case _PyTRACE_TPL_USE:
                    out = _PyTrace_HomeWord(eval_home(e, op->aux));
                    break;
                case _PyTRACE_TPL_TAKE:
                    if (e->opd_local[op->aux]) {
                        out = _PyTrace_HomeWord(eval_home(e, op->aux));
                        _PyTrace_RefDup(out);
                    }
                    else {
                        out = _PyTrace_TakeHomeWord(frame, eval_home(e, op->aux));
                    }
                    break;
                case _PyTRACE_TPL_FB_LOAD: {
                    const _PyTraceTplArg *a = TPL_ARG(t, op, 0);
                    uint64_t base = eval_arg(e, a);
                    if ((base & (UINT64_C(0xFFFF) << 48)) == EVAL_RECIPE) {
                        int r = (int)(base & 0xFF);
                        for (int k = 0; k < e->recipes[r].n; k++) {
                            if (e->recipes[r].field[k] == op->aux) {
                                out = e->recipe_values[r][k];
                            }
                        }
                        if (op->flags & _PyTRACE_TPL_FB_GUARDED) {
                            out = load_bytes((const char *)(uintptr_t)out, 8, 0);
                        }
                        break;
                    }
                    const _PyTraceFieldInfo *f = &_PyTrace_Fields[op->aux];
                    const char *at = (const char *)(uintptr_t)base + f->offset;
                    out = (op->flags & _PyTRACE_TPL_FB_GUARDED) ? load_bytes(at, 8, 0)
                          : f->shape == _PyTRACE_SHAPE_INLINE ? (uint64_t)(uintptr_t)at
                          : load_bytes(at, f->size, f->is_signed);
                    break;
                }
                case _PyTRACE_TPL_RECIPE: {
                    if (e->nrecipes == MAX_RECIPES) {
                        return eval_refuse(e, "too many recipes");
                    }
                    recipe_t *rec = &e->recipes[e->nrecipes];
                    rec->n = 0;
                    for (int k = 0; k + 1 < op->nargs && rec->n < MAX_RECIPE_FIELDS; k += 2) {
                        rec->field[rec->n] = (uint16_t)eval_arg(e, TPL_ARG(t, op, k));
                        e->recipe_values[e->nrecipes][rec->n++] =
                            eval_arg(e, TPL_ARG(t, op, k + 1));
                    }
                    out = EVAL_RECIPE | (uint64_t)e->nrecipes++;
                    break;
                }
                case _PyTRACE_TPL_HOME_WRITE:
                    _PyTrace_WriteHomeWord(frame, eval_home(e, op->aux),
                                           eval_arg(e, TPL_ARG(t, op, 0)));
                    break;
                case _PyTRACE_TPL_HOME_TAKE:
                    if (!e->opd_local[op->aux]) {
                        out = _PyTrace_TakeHomeWord(frame, eval_home(e, op->aux));
                    }
                    break;
                case _PyTRACE_TPL_HOME_CLEAR:
                    if (!e->opd_local[op->aux]) {
                        _PyFrame_WriteHome(frame, eval_home(e, op->aux), PyValue_NULL);
                    }
                    break;
                case _PyTRACE_TPL_HOME_OLD:
                    out = _PyTrace_HomeWord(eval_home(e, op->aux));
                    break;
                case _PyTRACE_TPL_POINT:
                    break;
                case _PyTRACE_TPL_CLOSE:
                    eval_close(e, eval_arg(e, TPL_ARG(t, op, 0)));
                    break;
                case _PyTRACE_TPL_ARGS_SPEND:
                    _PyRop_SpendArgs(frame, &e->words[word],
                                     op->aux == _PyTRACE_TPL_NO_VALUE ? NULL
                                                                      : eval_home(e, op->aux));
                    break;
                case _PyTRACE_TPL_RETIRE: {
                    uint32_t slots[_PyTRACE_MAX_ARGS];
                    uint8_t local[_PyTRACE_MAX_ARGS];
                    for (int j = 0; j < op->nargs; j++) {
                        int i = TPL_ARG(t, op, j)->index;
                        slots[j] = (uint32_t)e->opd[i];
                        local[j] = e->opd_local[i];
                    }
                    _PyTrace_RetireFailed(frame, slots, local, op->nargs);
                    break;
                }
                case _PyTRACE_TPL_UNSUPPORTED:
                    return eval_refuse(e, "%s", tpl_strings[op->aux]);
                case _PyTRACE_TPL_CHECK:
                    if (eval_arg(e, TPL_ARG(t, op, 0)) == 0) {
                        return 1;
                    }
                    break;
                case _PyTRACE_TPL_BRANCH:
                    eval_edge(e, op->aux + (eval_arg(e, TPL_ARG(t, op, 0)) ? 0 : 1), 0, &to);
                    break;
                case _PyTRACE_TPL_CASES: {
                    int n = eval_args(e, op, args, &field_index);
                    if (eval_row(e, op, args, n, field_index, &index, &out) < 0) {
                        return -1;
                    }
                    if (index < 0 || index >= op->flags) {
                        return eval_refuse(e, "%s took case %lld", _PyTrace_Ops[op->op].name,
                                           (long long)index);
                    }
                    eval_edge(e, op->aux + (int)index, out, &to);
                    break;
                }
                case _PyTRACE_TPL_GOTO:
                    eval_edge(e, op->aux, 0, &to);
                    break;
                case _PyTRACE_TPL_EXIT:
                    switch (op->aux) {
                        case 0:
                            *next = word + (t->size ? t->size
                                                    : (uint32_t)_PyIR_WordLength(e->words[word]));
                            return 0;
                        case 1:
                            *next = (uint32_t)e->opd[TPL_ARG(t, op, 0)->index];
                            return 0;
                        case _PyTRACE_TPL_EXIT_RAISE:
                            *entry = (uint32_t)eval_arg(e, TPL_ARG(t, op, 0));
                            *next = eval_arg(e, TPL_ARG(t, op, 1))
                                    ? (uint32_t)(frame->instr_ptr - e->words) : word;
                            return 2;
                        case _PyTRACE_TPL_EXIT_REDIRECT:
                            *next = (uint32_t)(frame->return_pc - e->words);
                            return 0;
                    }
                    return eval_refuse(e, "%s", tpl_strings[op->flags]);
                case _PyTRACE_TPL_MISS:
                    return 1;
                default:
                    return eval_refuse(e, "template op %u", op->code);
            }
            if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                e->val[op->dst] = out;
            }
        }
        if (to == -2) {
            return 1;
        }
        if (to < 0) {
            return eval_refuse(e, "block %d has no terminator", block);
        }
        block = to;
        first = 0;
    }
}

int
_PyTrace_EvalTemplate(PyThreadState *tstate, _PyInterpreterFrame *frame, uint32_t word,
                      uint32_t *next, char *why, size_t size)
{
    const _PyTraceTpl *t = template_of(IR_HANDLER(frame->ir_words[word]));
    if (t == NULL || !t->traceable || t->backedge) {
        PyOS_snprintf(why, size, "the arm has no template to evaluate");
        return -1;
    }
    evaluator ev;
    eval_init(&ev, tstate, frame, word, t, why, size);
    uint32_t entry = 0;
    int r = eval_run(&ev, 0, 0, next, &entry);
    if (r == 2) {
        return eval_refuse(&ev, "the template raised at checkpoint %u", (unsigned)entry);
    }
    return r;
}

static_assert(_PyTRACE_TPL_MAX_VALUES <= _PyTRACE_MAX_CONT_VALUES,
              "a continuation exit holds every value of a template");

int
_PyTrace_EvalContinuation(PyThreadState *tstate, _PyInterpreterFrame *frame, uint32_t word,
                          int handler, int block, int op, int start, uint64_t index,
                          uint64_t payload, const uint16_t *indices, const uint64_t *values,
                          uint32_t nvalues, uint32_t *next, uint32_t *entry, char *why,
                          size_t size)
{
    const _PyTraceTpl *t = template_of(handler);
    if (t == NULL) {
        PyOS_snprintf(why, size, "handler %d has no template", handler);
        return -1;
    }
    evaluator ev;
    evaluator *e = &ev;
    eval_init(e, tstate, frame, word, t, why, size);
    for (uint32_t i = 0; i < nvalues; i++) {
        e->val[indices[i]] = values[i];
    }
    if (start == _PyTRACE_CONT_AT) {
        return eval_run(e, block, op, next, entry);
    }
    const _PyTraceTplOp *o = TPL_OP(t, TPL_BLOCK(t, block)->ops + op);
    if ((int64_t)index < 0 || (int64_t)index >= o->flags) {
        return eval_refuse(e, "%s took case %lld", _PyTrace_Ops[o->op].name, (long long)index);
    }
    int to = -1;
    eval_edge(e, o->aux + (int)index, payload, &to);
    if (to < 0) {
        return 1;
    }
    return eval_run(e, to, 0, next, entry);
}

/* ---- Dumps ------------------------------------------------------------ */

static int
write_ins(FILE *out, const _PyTraceIR *ir, uint32_t k)
{
    const _PyTraceIns *ins = &ir->ins[k];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    if (fprintf(out, "%%%u = %s", (unsigned)k, info->name) < 0) {
        return -1;
    }
    if (ins->op == _PyTRACE_OP_obj_LoadField || ins->op == _PyTRACE_OP_obj_StoreField ||
        ins->op == _PyTRACE_OP_obj_InitField) {
        if (fprintf(out, " %s", _PyTrace_Fields[ins->field].name) < 0) {
            return -1;
        }
    }
    const _PyTraceRef *args = _PyTraceIR_Args(ir, ins);
    for (int i = 0; i < ins->nargs; i++) {
        if (fprintf(out, i ? ", %%%u" : " %%%u", (unsigned)args[i]) < 0) {
            return -1;
        }
    }
    if ((ins->op == _PyTRACE_OP_trace_Const || info->ncases > 1 ||
         (ins->imm != 0 && ins->op != _PyTRACE_OP_trace_Guard)) &&
        fprintf(out, " #%lld", (long long)ins->imm) < 0) {
        return -1;
    }
    /* A loop-carried value's kind and ownership, which the backedge's
     * guards and the optimizer's elisions rest on */
    if (ins->op == _PyTRACE_OP_trace_Phi && ins->rep == _PyTRACE_REP_WORD) {
        static const char *const kinds[] = {"any", "int", "float", "index", "object", "immortal"};
        static const char *const owns[] = {"", "owned", "borrowed", "uncounted"};
        if (fprintf(out, " : %s %s", kinds[ins->kind % 6], owns[ins->own % 4]) < 0) {
            return -1;
        }
    }
    if (ins->snap != _PyTRACE_NO_SNAP) {
        const _PyTraceSnap *s = &ir->snaps[ins->snap];
        static const char *const kinds[] = {"before", "at", "raise", "cont"};
        if (fprintf(out, " [%s w%u", kinds[s->kind % 4], (unsigned)s->word) < 0) {
            return -1;
        }
        /* A committed home (stored by a trace.Flush) is s<slot>~ */
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyTraceHome *home = &ir->homes[s->homes + h];
            if (fprintf(out, " s%u%s%%%u", (unsigned)home->slot,
                        home->flags & _PyTRACE_HOME_COMMITTED ? "~" : "=",
                        (unsigned)home->value) < 0) {
                return -1;
            }
        }
        for (uint32_t r = 0; r < s->nreleases; r++) {
            if (fprintf(out, " close %%%u", (unsigned)ir->releases[s->releases + r]) < 0) {
                return -1;
            }
        }
        if (s->kind == _PyTRACE_SNAP_CONT) {
            /* The template op it runs from, and its values: v<index>=%ref */
            const _PyTraceCont *ct = &ir->conts[s->cont];
            static const char *const starts[] = {"at", "case", "returned"};
            if (fprintf(out, " from %s b%u.%u", starts[ct->start % 3], (unsigned)ct->block,
                        (unsigned)ct->op) < 0 ||
                (ct->start == _PyTRACE_CONT_CASE &&
                 fprintf(out, " #%u", (unsigned)ct->ncase) < 0) ||
                (ct->payload != _PyTRACE_NO_REF &&
                 fprintf(out, " payload %%%u", (unsigned)ct->payload) < 0)) {
                return -1;
            }
            for (uint32_t i = 0; i < ct->nvalues; i++) {
                const _PyTraceContValue *v = &ir->cont_values[ct->values + i];
                if (fprintf(out, " v%u=%%%u", (unsigned)v->index, (unsigned)v->value) < 0) {
                    return -1;
                }
            }
        }
        if (fputc(']', out) == EOF) {
            return -1;
        }
    }
    return 0;
}

/* The macro chain of template location loc of handler's template */
static const char *
loc_chain(const _PyTraceTpl *t, int loc)
{
    return loc == 0 ? "" : tpl_strings[tpl_locs[t->locs + loc].chain];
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
    if (fprintf(out, "opt: loads %u forwarded %u guards %u dups %u closes %u pairs %u "
                "dead %u shared %u\n", (unsigned)o->loads_cse, (unsigned)o->loads_forwarded,
                (unsigned)o->guards_elided, (unsigned)o->dups, (unsigned)o->closes,
                (unsigned)o->pairs, (unsigned)o->dead, (unsigned)o->snaps_shared) < 0) {
        return -1;
    }
    /* Collapsed: one line per log entry with the instructions it gave;
     * full: one line per instruction with its macro chain */
    int entry = -2;
    uint32_t loop = ir->nins;
    for (uint32_t j = 0; j < ir->nins; j++) {
        if (ir->ins[j].op == _PyTRACE_OP_trace_Loop) {
            loop = j;
        }
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint32_t loc = ir->locs != NULL ? ir->locs[k] : 0;
        int e = LOC_ENTRY(loc), l = LOC_MACRO(loc);
        const _PyTraceTpl *t = LOC_TEMPLATE(loc);
        if (k <= loop || ir->ins[k].op == _PyTRACE_OP_trace_Phi) {
            e = -1;
        }
        if (e != entry || full) {
            if (k && fputc('\n', out) == EOF) {
                return -1;
            }
            if (e < 0) {
                if (fprintf(out, "  entry:") < 0) {
                    return -1;
                }
            }
            else {
                const _PyTraceLogEntry *le = &log->entries[e];
                const char *arm = _PyRop_Arms[le->arm - ROP_FIRST_HANDLER].name;
                /* A generic arm expands the candidate the facts admit */
                int as = strcmp(t->name, arm) != 0;
                if (fprintf(out, "  e%d w%u py.%s%s%s:", e, (unsigned)le->word, arm,
                            as ? " as " : "", as ? t->name : "") < 0) {
                    return -1;
                }
                if (full && l && fprintf(out, " (%s)", loc_chain(t, l)) < 0) {
                    return -1;
                }
            }
            entry = e;
        }
        else if (fputc(';', out) == EOF) {
            return -1;
        }
        if (fputc(' ', out) == EOF || write_ins(out, ir, k) < 0) {
            return -1;
        }
    }
    return fputc('\n', out) == EOF ? -1 : 0;
}

#endif
