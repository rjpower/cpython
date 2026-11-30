#ifndef Py_INTERNAL_TRACE_PASS_H
#define Py_INTERNAL_TRACE_PASS_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_trace_ir.h"

/* The trace compiler's pass framework (InternalDocs/trace_passes.md,
   pyjit/design/jit.md 6.8).

   A trace is a line with at most one loop, so every earlier instruction
   dominates every later one.  Passes are of two forms in one registry:
   rules, which the emitter runs on each instruction as a builder emits it
   (Python/trace_fold.c, Python/trace_mem.c), and whole-trace passes, which
   the driver runs in the registry's order on the finished trace
   (Python/trace_pass.c).  A whole-trace pass reads the trace, asks the
   analyses below rather than scanning, and edits through the rewriter,
   whose edits the driver commits in one compaction after the pass.

   Every pass is linear or n log n in the trace's length and its recovery
   payload, by construction: a pass reaches instructions only through
   _PyTracePass_ForIns() and the walker (_PyTraceUses), and asks the
   analyses, whose queries cost O(1) or O(log n).  _PyTrace_Work counts
   those primitives, and the scaling test (Lib/test/test_trace_passes.py)
   fails a registered pass whose work grows faster than n log n. */

/* ---- Analyses --------------------------------------------------------- */

/* The analyses a pass asks for (_PyTracePassInfo.requires, .preserves) */
enum {
    _PyTRACE_AN_ROOTS = 1 << 0,
    _PyTRACE_AN_FACTS = 1 << 1,      // FACTS, in the KINDS slot
    _PyTRACE_AN_USES = 1 << 2,
    _PyTRACE_AN_WRITES = 1 << 3,
    _PyTRACE_AN_ALL = (1 << 4) - 1,
};

/* ROOTS: the value at the start of each value's chain of views.  word: an
 * own.Dup's operand (the same word with another count); object:
 * val.AsObject's and obj.AddressAt's operand (the same object); source:
 * val.FromObject's operand (the pointer a borrowed word views).  Begin()
 * starts it empty and Add(k) extends it by instruction k, which follows
 * every instruction added before (a builder's emission); Build() adds the
 * whole trace.  Invalidated by any renumbering (a commit). */
typedef struct {
    const _PyTraceIR *ir;
    _PyTraceRef *word, *object, *source;
    uint32_t n, cap;
} _PyTraceRoots;

PyAPI_FUNC(void) _PyTraceRoots_Begin(_PyTraceRoots *r, const _PyTraceIR *ir);
PyAPI_FUNC(int) _PyTraceRoots_Add(_PyTraceRoots *r, uint32_t k);
PyAPI_FUNC(int) _PyTraceRoots_Build(_PyTraceRoots *r, const _PyTraceIR *ir);
PyAPI_FUNC(void) _PyTraceRoots_Fini(_PyTraceRoots *r);

static inline _PyTraceRef
_PyTraceRoots_Word(const _PyTraceRoots *r, _PyTraceRef v)
{
    _PyTrace_Work.queries++;
    return v < r->n ? r->word[v] : v;
}

static inline _PyTraceRef
_PyTraceRoots_Object(const _PyTraceRoots *r, _PyTraceRef v)
{
    _PyTrace_Work.queries++;
    return v < r->n ? r->object[v] : v;
}

static inline _PyTraceRef
_PyTraceRoots_Source(const _PyTraceRoots *r, _PyTraceRef v)
{
    _PyTrace_Work.queries++;
    return v < r->n ? r->source[v] : v;
}

/* FACTS (the KINDS slot): what is known of each value at each position
 * (Python/trace_facts.c; jit.md 3.2, 4.6).  One analysis states it and
 * every consumer asks it: the log compiler as it emits (Init, then Add
 * after each instruction it appends), the passes and the verifier after
 * (Build).
 *
 * A fact is of a value's word, so it is of its root: an own.Dup is its
 * operand's word.  The facts are the op table's (_PyTRACE_FACT_*: tag
 * classes, an exact type) and a Bool's truth.  None is of memory, so a fact
 * never dies: it holds from the instruction that establishes it to the end
 * of the trace.  Instruction k establishes its own kind (ins->kind), and
 * for a trace.Guard on c: c is true, and c's row's test facts of its
 * operands; on arith.Eq(b, 0): b is false.  A trace.Phi has its entry
 * value's kind.
 *
 * Every query names a position: a fact that instruction j establishes holds
 * at `at` when j < at.  A query after the last instruction passes
 * ir->nins.  Build is one walk, each query O(1); a commit invalidates it. */

/* A set of facts: bit f is _PyTRACE_FACT_f */
typedef uint16_t _PyTraceFactSet;
#define _PyTRACE_FACT_BIT(f) ((_PyTraceFactSet)(1u << (f)))
#define _PyTRACE_FACT_SLOTS 16

/* What is known of one root, and where each fact starts */
typedef struct {
    _PyTraceFactSet facts;
    uint8_t truth;                          // a Bool: 0 unknown, 1 false, 2 true
    uint32_t at[_PyTRACE_FACT_SLOTS];       // the instruction that establishes fact f
    uint32_t truth_at;
    const void *type;                       // EXACT: the type object
} _PyTraceFactRoot;

typedef struct {
    const _PyTraceIR *ir;
    uint32_t n, cap;            // the instructions added, the capacity
    _PyTraceRef *root;          // each value's root
    _PyTraceFactRoot *of;       // by root
    uint32_t loop;              // trace.Loop, or UINT32_MAX
} _PyTraceFacts;

/* An empty analysis of ir, whose instructions Add() takes in order (the
 * compiler's), or one that has added every instruction (Build).  -1 on no
 * memory. */
PyAPI_FUNC(int) _PyTraceFacts_Init(_PyTraceFacts *f, const _PyTraceIR *ir);
PyAPI_FUNC(int) _PyTraceFacts_Build(_PyTraceFacts *f, const _PyTraceIR *ir);
PyAPI_FUNC(void) _PyTraceFacts_Fini(_PyTraceFacts *f);
/* Apply instruction k, the next one; -1 on no memory */
PyAPI_FUNC(int) _PyTraceFacts_Add(_PyTraceFacts *f, uint32_t k);

/* The root of v (own.Dup chains) */
PyAPI_FUNC(_PyTraceRef) _PyTraceFacts_Root(const _PyTraceFacts *f, _PyTraceRef v);
/* Whether every fact of facts holds of v at at */
PyAPI_FUNC(int) _PyTraceFacts_Has(const _PyTraceFacts *f, _PyTraceRef v, _PyTraceFactSet facts,
                                  uint32_t at);
/* Whether v owns no count at at: not a word, or a word of an uncounted fact
 * (an inline number, a tagged index, an immortal or NULL) */
PyAPI_FUNC(int) _PyTraceFacts_Uncounted(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at);
/* The first position at which _PyTraceFacts_Uncounted(v) holds, or
 * UINT32_MAX (the verifier's buckets) */
PyAPI_FUNC(uint32_t) _PyTraceFacts_UncountedFrom(const _PyTraceFacts *f, _PyTraceRef v);
/* v's exact type at at, or NULL */
PyAPI_FUNC(const void *) _PyTraceFacts_Type(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at);
/* The truth of Bool v at at: 1, 0, or -1 if unknown */
PyAPI_FUNC(int) _PyTraceFacts_Truth(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at);
/* The kind (jit.md 4.6) of v at at: a tag class, IMMORTAL, or ANY */
PyAPI_FUNC(_PyTraceKind) _PyTraceFacts_Kind(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at);
/* Whether fact (of type, for EXACT) holds of v at at: 1, 0 when v's facts
 * exclude it (the tag classes are disjoint; an exact type is one type), or
 * -1 if unknown */
PyAPI_FUNC(int) _PyTraceFacts_Decide(const _PyTraceFacts *f, int fact, const void *type,
                                     _PyTraceRef v, uint32_t at);
/* Whether Bool cond, the result of a row with test facts, is true at at by
 * its operands' facts: 1, 0, or -1 if unknown (the log compiler's fold, an
 * elided guard's proof) */
PyAPI_FUNC(int) _PyTraceFacts_Test(const _PyTraceFacts *f, _PyTraceRef cond, uint32_t at);

/* USES: each value's uses, in trace order: the instruction, the use's role
 * (_PyTraceUseRole) and whether it takes the owner.  Built in two walks
 * (a count, a fill).  A pass asks through _PyTracePass_UsesOf(), which
 * keeps it consistent with the rewriter's Replace and Erase; invalidated
 * by a commit. */
typedef struct {
    uint32_t ins;
    uint8_t role;
    uint8_t takes;
} _PyTraceUseOf;

typedef struct {
    const _PyTraceIR *ir;
    uint32_t n;
    uint32_t *start;        // by value: its first use; start[n] is the end
    _PyTraceUseOf *uses;
} _PyTraceDefUse;

PyAPI_FUNC(int) _PyTraceDefUse_Build(_PyTraceDefUse *du, const _PyTraceIR *ir);
PyAPI_FUNC(void) _PyTraceDefUse_Fini(_PyTraceDefUse *du);

/* WRITES: a trace's writes by field, for "the first write after from that
 * may reach access a".  Begin() starts an empty index and Add(k) appends
 * instruction k, which follows every instruction added before (a
 * builder's emission); Build() adds every write of the trace.  For each
 * field it keeps the writes in order, cut into runs of one object (an op
 * that writes the field wholesale, such as a call, is an object of its
 * own, which every access may meet), and the stores of each object by
 * constant index, by variable index and in all.
 *
 * Between() is the first write w with from < w < to that may reach a, or
 * UINT32_MAX; with a loop and from < loop <= to, every write after from
 * counts, since the body runs again before the next use.  removed, if not
 * NULL, marks writes that do not count.  The stores of a's own object are
 * found by binary search in its lists (those of other constant indices are
 * never visited); other objects are decided once per run, and after
 * _PyTRACE_WRITES_BUDGET runs the query answers the next run's first write:
 * "may write", the conservative answer for every caller (no forwarding, no
 * pair cancelled, a refusal in the verifier).
 *
 * skip_home_keepers leaves out the writes of Frame.slots that leave the
 * homes a trace reads by borrow (trace.Flush, a row that runs Python), for
 * the verifier's borrow checks (pass 7). */
#define _PyTRACE_WRITES_BUDGET 64

typedef struct {
    uint32_t *pos;          // positions, in order
    uint32_t n, cap;
} _PyTraceWriteList;

typedef struct {
    _PyTraceWriteList all;  // every write of the field
    _PyTraceRef *obj;       // by entry of all: its object, or NO_REF (wholesale)
    uint32_t obj_cap;
    uint32_t *runs;         // the first entry of each run of one object
    uint32_t nruns, runs_cap;
} _PyTraceFieldWrites;

typedef struct _PyTraceWriteKey _PyTraceWriteKey;

typedef struct {
    const _PyTraceIR *ir;
    const _PyTraceRoots *roots;
    int skip_home_keepers;
    _PyTraceFieldWrites field[_PyTRACE_FIELD_COUNT];
    /* Open addressing by (field, object, index key) */
    _PyTraceWriteKey *keys;
    uint32_t nkeys, keys_cap;
} _PyTraceWrites;

PyAPI_FUNC(void) _PyTraceWrites_Begin(_PyTraceWrites *w, const _PyTraceIR *ir,
                                      const _PyTraceRoots *roots, int skip_home_keepers);
PyAPI_FUNC(int) _PyTraceWrites_Add(_PyTraceWrites *w, uint32_t k);
PyAPI_FUNC(int) _PyTraceWrites_Build(_PyTraceWrites *w, const _PyTraceIR *ir,
                                     const _PyTraceRoots *roots, int skip_home_keepers);
PyAPI_FUNC(void) _PyTraceWrites_Fini(_PyTraceWrites *w);
PyAPI_FUNC(uint32_t) _PyTraceWrites_Between(const _PyTraceWrites *w, const _PyTraceAccess *a,
                                            uint32_t from, uint32_t to, uint32_t loop,
                                            const uint8_t *removed);

/* ---- Whole-trace passes, the rewriter and the driver ------------------- */

/* What a whole-trace pass works on: the trace, read-only while the pass
 * runs; the rewriter's edits, in side tables until the driver commits
 * them; and the analyses, built on first request */
typedef struct _PyTracePass {
    const _PyTraceIR *ir;
    uint32_t n;
    uint32_t loop;              // trace.Loop, or UINT32_MAX
    unsigned mask;              // the optional passes that run
    _PyTraceOptStats *stats;
    /* The rewriter (Python/trace_rewrite.c) */
    _PyTraceRef *subst;         // what each value became (Replace), else itself
    uint8_t *erased;
    uint16_t *snap_of;          // each instruction's snapshot after ShareSnap
    /* By value: a list of the values whose uses are its own (itself, and
     * those Replace() made it), from members[v] through members_next to
     * members_tail[v] */
    _PyTraceRef *members, *members_next, *members_tail;
    void *inserts;              // InsertBefore's instructions
    uint32_t ninserts, inserts_cap;
    int edited;
    /* Why the pass failed: a memory failure, or the verifier's message */
    char *why;
    size_t whysize;
    /* The analyses */
    unsigned built;
    _PyTraceRoots roots;
    _PyTraceFacts facts;
    _PyTraceDefUse uses;
    _PyTraceWrites writes;
} _PyTracePass;

/* The analyses, built on first request: NULL on memory failure */
PyAPI_FUNC(const _PyTraceRoots *) _PyTracePass_Roots(_PyTracePass *p);
PyAPI_FUNC(const _PyTraceFacts *) _PyTracePass_Facts(_PyTracePass *p);
PyAPI_FUNC(const _PyTraceWrites *) _PyTracePass_Writes(_PyTracePass *p);
PyAPI_FUNC(const _PyTraceDefUse *) _PyTracePass_DefUse(_PyTracePass *p);

/* A pass steps over the trace's instructions only with these, which count
 * each step: for (k = 0; k < n; k++) and for (k = n; k-- > 0;) */
#define _PyTracePass_ForIns(p, k) \
    for (uint32_t k = 0; k < (p)->n && (_PyTrace_Work.steps++, 1); k++)
#define _PyTracePass_ForInsBackward(p, k) \
    for (uint32_t k = (p)->n; k-- > 0 && (_PyTrace_Work.steps++, 1);)

/* The uses of value v and of every value replaced by it, in trace order
 * for each, skipping erased instructions (_PyTracePass_DefUse() first) */
typedef struct {
    const _PyTracePass *p;
    _PyTraceRef v;          // the value whose own uses are being walked
    uint32_t i, end;
} _PyTraceUsesOf;

PyAPI_FUNC(void) _PyTracePass_UsesOf(_PyTracePass *p, _PyTraceUsesOf *it, _PyTraceRef v);
PyAPI_FUNC(int) _PyTracePass_NextUse(_PyTraceUsesOf *it, _PyTraceUseOf *u);

/* The rewriter.  Replace(old, new): every use of old is a use of new (new
 * is defined before old's first use).  Erase(k): k goes; its uses of other
 * values stop counting.  ShareSnap(k, s): k exits through snapshot s.
 * InsertBefore(k, proto, args): a new instruction placed before k at the
 * commit, whose value (numbered after the trace's) the pass may use in
 * later inserts and in Replace; NO_REF on memory failure or past the size
 * limit.  Resolve(v): what v became.  Edits keep USES consistent (an
 * inserted value has no uses until the commit) and invalidate nothing
 * until the commit; passes give WRITES p->erased as its removed marks. */
PyAPI_FUNC(void) _PyTraceRw_Replace(_PyTracePass *p, _PyTraceRef old, _PyTraceRef new_value);
PyAPI_FUNC(void) _PyTraceRw_Erase(_PyTracePass *p, uint32_t k);
PyAPI_FUNC(void) _PyTraceRw_ShareSnap(_PyTracePass *p, uint32_t k, uint16_t snap);
PyAPI_FUNC(_PyTraceRef) _PyTraceRw_InsertBefore(_PyTracePass *p, uint32_t k,
                                                const _PyTraceIns *proto,
                                                const _PyTraceRef *args);

static inline _PyTraceRef
_PyTraceRw_Resolve(const _PyTracePass *p, _PyTraceRef v)
{
    while (v < p->n && p->subst[v] != v) {
        v = p->subst[v];
    }
    return v;
}

static inline int
_PyTraceRw_Erased(const _PyTracePass *p, uint32_t k)
{
    return k < p->n && p->erased[k];
}

/* Start a pass over *ir: 0, or -1 on memory failure */
PyAPI_FUNC(int) _PyTracePass_Begin(_PyTracePass *p, const _PyTraceIR *ir, unsigned mask,
                                   _PyTraceOptStats *stats);
PyAPI_FUNC(void) _PyTracePass_End(_PyTracePass *p);
/* The trace with the pass's edits applied: a new trace, or NULL on memory
 * failure.  Removed instructions go, values are replaced, releases of
 * replaced values and unused snapshots go, elided-guard records follow. */
PyAPI_FUNC(_PyTraceIR *) _PyTraceRw_Commit(_PyTracePass *p);

/* The passes (jit.md 6.8), by mask bit; mandatory steps have none */
enum {
    _PyTRACE_PASS_LOAD_CSE = 1 << 0,    // load CSE
    _PyTRACE_PASS_FORWARD = 1 << 1,     // store-to-load forwarding
    _PyTRACE_PASS_REFCOUNT = 1 << 2,    // refcount elision
    _PyTRACE_PASS_DCE = 1 << 3,         // dead code elimination
    _PyTRACE_PASS_SHARE = 1 << 4,       // snapshot sharing
    _PyTRACE_PASS_FOLD = 1 << 5,        // constant arithmetic, tests from facts
    _PyTRACE_PASS_CSE = 1 << 6,         // pure CSE
    _PyTRACE_PASS_GUARDS = 1 << 7,      // repeated and proven guards
    _PyTRACE_PASS_ALL = (1 << 8) - 1,
};

typedef enum {
    _PyTRACE_FORM_RULES,    // rules the emitter runs as a builder emits
    _PyTRACE_FORM_TRACE,    // a whole-trace pass the driver runs
} _PyTracePassForm;

typedef enum {
    _PyTRACE_COST_LINEAR,
    _PyTRACE_COST_NLOGN,
} _PyTracePassCost;

/* A pass in the registry (Python/trace_pass.c) */
typedef struct {
    const char *name;
    unsigned bit;           // its mask bit; 0: mandatory
    uint8_t form;           // _PyTracePassForm
    uint8_t cost;           // _PyTracePassCost, which the scaling test enforces
    unsigned requires;      // the analyses it asks for
    unsigned preserves;     // those its edits leave valid
    int (*run)(_PyTracePass *p);    // the whole-trace form; -1 with p->why set
    const char *counters;   // its fields of _PyTraceOptStats
} _PyTracePassInfo;

PyAPI_DATA(const _PyTracePassInfo) _PyTrace_Passes[];
/* The whole-trace passes' run functions, one file each */
extern int _PyTracePass_Refcount(_PyTracePass *p);     // Python/trace_rc.c
extern int _PyTracePass_Dce(_PyTracePass *p);          // Python/trace_dce.c
extern int _PyTracePass_Share(_PyTracePass *p);        // Python/trace_share.c
PyAPI_DATA(const int) _PyTrace_NPasses;

/* The passes compilation runs: _PyTRACE_PASS_ALL, or what a test set */
PyAPI_FUNC(unsigned) _PyTraceOpt_Passes(void);
PyAPI_FUNC(void) _PyTraceOpt_SetPasses(unsigned passes);

/* The whole-trace passes that mask selects on *ir, in the registry's order,
 * each followed by its commit; then the verifier.  dump, if not NULL, gets
 * the trace after each pass that ran; assert builds verify (with pass 7)
 * after each pass.  *ir is replaced by the result and stats counts what
 * went.  Returns 0, or -1 with why set (*ir is then a valid trace or the
 * original). */
PyAPI_FUNC(int) _PyTracePasses_Run(_PyTraceIR **ir, unsigned mask, _PyTraceOptStats *stats,
                                   FILE *dump, char *why, size_t size);

/* The whole-trace pass named name alone on *ir, committed (the scaling
 * test, the template's tests): 0, or -1 on memory failure */
PyAPI_FUNC(int) _PyTracePasses_RunOne(_PyTraceIR **ir, const char *name,
                                      _PyTraceOptStats *stats);

/* ---- The emitter and its rules (Python/trace_fold.c, Python/trace_mem.c) -- */

/* A builder appends every instruction through _PyTraceEmit(), which runs
 * the rules for its op in the rule table's order, then appends it if no
 * rule answered.  A rule is LuaJIT's FOLD form: fn(em, proto, args) returns
 * - a value: the instruction is that earlier value (a constant, the
 *   instruction that computes the same, the value a store left);
 * - _PyTRACE_DROPPED: an instruction with no result that need not run (a
 *   guard the trace has proven);
 * - _PyTRACE_RULE_NEXT: the next rule;
 * - _PyTRACE_RULE_RETRY, after rewriting *proto and args in place: the
 *   rules again on the new instruction, at most _PyTRACE_RULE_DEPTH times.
 * A rule may emit helper instructions through _PyTraceEmit() (a constant).
 * The rules of a pass whose bit the emitter's mask lacks do not run; those
 * with bit 0 are mandatory lowering.  A rule reads the trace only through
 * its operands' definitions and the emitter's analyses (FACTS, ROOTS,
 * WRITES), each O(1) or O(log n) per question, so emission is linear or
 * n log n in the trace.
 *
 * The emitter keeps, as it appends: FACTS, ROOTS and WRITES of the trace
 * so far; the pure instructions by hash (CSE); and per field access the
 * value its last load or store left (load CSE and forwarding). */

#define _PyTRACE_DROPPED ((_PyTraceRef)0xFFFE)
#define _PyTRACE_RULE_NEXT ((_PyTraceRef)0xFFFD)
#define _PyTRACE_RULE_RETRY ((_PyTraceRef)0xFFFC)
#define _PyTRACE_RULE_DEPTH 4

/* What a load or a store left in a field: the value and where.  checked
 * counts the writes of the field that lookups have found unable to reach
 * it, and dead says one may. */
typedef struct {
    _PyTraceAccess access;
    _PyTraceRef value;
    uint32_t at;
    uint32_t checked;
    uint8_t used, dead;
} _PyTraceMemEntry;

typedef struct _PyTraceEmitter {
    _PyTraceIR *ir;
    unsigned passes;            // the mask
    uint32_t loop;              // trace.Loop, or UINT32_MAX
    int depth;                  // the rules' nesting (RETRY and helpers)
    _PyTraceRoots roots;
    _PyTraceFacts facts;
    _PyTraceWrites writes;
    _PyTraceRef *cse;           // open addressing over pure instructions
    uint32_t cse_cap, cse_used;
    _PyTraceMemEntry *mem;      // open addressing by access
    uint32_t mem_cap, mem_used;
    _PyTraceOptStats stats;
} _PyTraceEmitter;

typedef _PyTraceRef (*_PyTraceRuleFn)(_PyTraceEmitter *em, _PyTraceIns *proto,
                                      _PyTraceRef *args);

/* The rule's op, or one of these classes */
enum {
    _PyTRACE_RULE_ANY = _PyTRACE_OP_COUNT,      // every op
    _PyTRACE_RULE_ANY_PURE,                     // the op table's pure rows
    _PyTRACE_RULE_ANY_TEST,                     // the rows with test facts
};

typedef struct {
    uint16_t op;            // an op or a _PyTRACE_RULE_ANY* class
    unsigned pass;          // its pass's mask bit; 0: mandatory
    /* Its answer depends only on the operands' definitions and facts, not
     * on memory, so a builder may ask it (_PyTraceEmit_Try) before it
     * prepares the instruction (a flush, a snapshot) */
    uint8_t operands_only;
    _PyTraceRuleFn fn;
    const char *name;
} _PyTraceRule;

PyAPI_DATA(const _PyTraceRule) _PyTrace_Rules[];
PyAPI_DATA(const int) _PyTrace_NRules;

PyAPI_FUNC(_PyTraceEmitter *) _PyTraceEmit_New(_PyTraceIR *ir, unsigned passes);
PyAPI_FUNC(void) _PyTraceEmit_Free(_PyTraceEmitter *em);
/* Append proto with args, or what a rule made of it: a value,
 * _PyTRACE_DROPPED, or NO_REF with ir->error set on failure */
PyAPI_FUNC(_PyTraceRef) _PyTraceEmit(_PyTraceEmitter *em, const _PyTraceIns *proto,
                                     const _PyTraceRef *args);
/* The operands-only rules on proto: their answer, or NO_REF */
PyAPI_FUNC(_PyTraceRef) _PyTraceEmit_Try(_PyTraceEmitter *em, const _PyTraceIns *proto,
                                         const _PyTraceRef *args);
/* The constant v of rep */
PyAPI_FUNC(_PyTraceRef) _PyTraceEmit_Const(_PyTraceEmitter *em, uint8_t rep, int64_t v);
/* The truth of Bool cond that the guard rule elides a guard by: 1, 0, or
 * -1 if unknown or the rule is off */
PyAPI_FUNC(int) _PyTraceEmit_GuardKnown(const _PyTraceEmitter *em, _PyTraceRef cond);
/* Fold a pure row with cases on constant operands: 1 with the case *index
 * and its payload *value, or 0 (also when the fold rules are off and the
 * row has a lowering) */
PyAPI_FUNC(int) _PyTraceEmit_FoldCases(const _PyTraceEmitter *em, int op,
                                       const _PyTraceRef *args, int nargs, int64_t *index,
                                       int64_t *value);
static inline const _PyTraceFacts *
_PyTraceEmit_Facts(const _PyTraceEmitter *em)
{
    return &em->facts;
}

/* The builtin arithmetic on constants, as the backend computes it: 1 with
 * *out, or 0 for another op */
PyAPI_FUNC(int) _PyTraceFold_Builtin(int op, uint8_t rep, int64_t a, int64_t b, int64_t *out);
/* A row's out-of-line copy on args: 0 with *ret, or -1 if it has none or
 * its operands do not fit the registers */
PyAPI_FUNC(int) _PyTraceFold_CallRow(int op, const uint64_t *args, int nargs, _PyTraceRet *ret);

/* trace_mem.c: the load rules, and what the emitter notes of each
 * instruction it appends */
extern _PyTraceRef _PyTraceRule_InitField(_PyTraceEmitter *em, _PyTraceIns *proto,
                                          _PyTraceRef *args);
extern _PyTraceRef _PyTraceRule_Forward(_PyTraceEmitter *em, _PyTraceIns *proto,
                                        _PyTraceRef *args);
extern _PyTraceRef _PyTraceRule_LoadCse(_PyTraceEmitter *em, _PyTraceIns *proto,
                                        _PyTraceRef *args);
extern int _PyTraceMem_Note(_PyTraceEmitter *em, _PyTraceRef k);
extern void _PyTraceMem_Fini(_PyTraceEmitter *em);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_TRACE_PASS_H */
