/*
 * Shared SSA IR model (_PyJitIR, _PyJitIns, _PyJitSnap), op/field metadata
 * views, snapshot/continuation records, and uniform operand/use iterators.
 *
 * Consumed across ir/, method/, trace/, and backends/ for IR construction,
 * optimization passes, structural verification, and machine lowering. SSA
 * values are 16-bit indices (_PyJitRef, bounded by _PyJIT_MAX_INS), and
 * _PyTraceUses_* walks instruction, frame, home, release, and continuation
 * references uniformly.
 *
 * Fact analysis, constant simplification, and structural verification live
 * in sibling ir/api/ headers.
 */

#ifndef Py_JIT_IR_API_IR_H
#define Py_JIT_IR_API_IR_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include "pycore_structs.h"         // _PyIRWord
#include "pycore_feedback.h"        // _PyFbCall
#include "generated_jit_ops.h"      // _PyJitOpId, _PyJitFieldId
#include "jit_zone.h"               // _PyJitZone
#include "jit_loc.h"                // JitLocTable, JitLocId

/* The trace IR (Python/jit/ir/ir.c; pyjit/design/jit.md 4.3, 6.4, 6.5).

   A trace is a sequence of instructions in SSA order: instruction k defines
   the value %k.  Its ops are the body ops and the trace ops of the op table,
   which Tools/cases_generator/rop_jit_ops.py writes from the .rop model
   (Python/jit/generated/generated_jit_ops.h, generated_jit_ops.c.h).
   Each value has a machine form (its rep) and an ownership state (jit.md
   4.7).  What is known of a value (its facts, and the kind of a word's
   class, jit.md 4.6) is no annotation: _PyJitFacts derives it from the
   trace (Python/jit/ir/api/jit_facts.h).

   An op with cases (arith.AddChecked, val.FloatWord, a row called out of
   line that has cases) follows one case, its `ncase`: its result is that case's
   payload, and every other case leaves through the instruction's snapshot,
   the guard fused into the op (jit.md 6.4).  trace.Loop marks the loop
   header, and the trace.Phi instructions after it name the value each
   carried value has on entry and at the backedge, which follows the last
   instruction.

   A snapshot is the interpreter state an exit restores (jit.md 6.5): the
   stack of frames from the root to the innermost (each frame's pointer, its
   code and the word it resumes at: the innermost at the snapshot's word, a
   caller at its call word), the homes of those frames the trace has written
   since its entry, each with its value and the explicit action that makes
   the slot's word of it (_PyJitRestore), and the owners the trace holds
   that the interpreter state does not, closed after the homes are written.

   The dirty homes: between the trace's write of a home and the exit that
   stores it, the frame's slot still holds the old owner, which the trace
   has already closed (frame.Publish's retire).  Nothing reads a home in
   that window: the collector runs only at polls, Python runs only after a
   trace.Flush, and a deallocator reads no home.

   Committed homes: trace.Flush stores every dirty home of its snapshot
   over its slot and sets the frame's instr_ptr to the snapshot's word.  Its
   window (_PyTraceFlushKind) may narrow the stores: a window flush,
   before a call of class _PyJIT_REENTRY_FRAME, stores only the dirty
   homes of the call's window, and a frame flush, before an inlined
   frame's retirement, only the innermost frame's; either lists every home
   in its snapshot, stores what _PyJitIR_FlushStores() names and leaves
   instr_ptr, and the other homes stay dirty.  A
   home it stored is committed until the trace writes it again: the
   frame's slot holds the value, and the slot's count is the value's
   owner, as a dirty home's is.  Later snapshots list it with the action
   _PyJIT_RESTORE_KEEP (role _PyTRACE_USE_COMMITTED): the ownership verifier
   counts it as the home's owner, checks that the last trace.Flush
   before the snapshot stored that value there, and no exit stores it, so
   an exit after a call keeps a write that a frame-locals proxy made during
   the call (the proxy parks the old owner and disturbs the frame).  The
   verifier refuses a call of class DRAINS or PYTHON unless a flush of
   every frame comes after the last write of a home, and a call of class
   FRAME whose snapshot names a dirty home of its window.

   Continuations: a continuation snapshot (CONT) resumes inside the word.
   Its exit writes the dirty homes, sets instr_ptr to the word, takes the
   frame's disturbed bit, then runs the rest of the word's template in the
   evaluation mode (_PyTrace_EvalContinuation()):
   - entry: the template of the arm `handler` at op (block, op); AT runs
     that op on, CASE takes the op's edge ncase with the payload value,
     RETURNED takes the edge of the case the call at that op returned (the
     exit's primary return word R0) with its payload (secondary word R1) and,
     for an edge of two payload
     words, the word at the call's out slot as the second;
   - captures: the template values the paths from the entry read and do
     not define, each with the trace value it is;
   - ownership: the template disposes of every owner the word holds on
     those paths, a captured owner and an owned payload included (so a
     call's lowering passes an unfollowed case's payload on, not drops
     it), and the snapshot has no releases;
   - exception state: none set at entry, but for a RETURNED error case,
     whose exception the call set;
   - exits: the next word, a target, the frame's return_pc (a redirect),
     or a raise at a template's error entry with the exception set.  A
     check, a miss, an unsupported op or another exit on the paths makes
     the compiler refuse the trace, as the word's effects cannot be undone.
   It is the exit of a case or edge that a post-action call does not
   follow, of a guard after a row that ran Python, and of the
   frame.Disturbed guard.  Stress forcing (exits, deopt) takes a
   continuation guard after the call it follows, never before a call whose
   continuation reads what the call returned.

   A value is a 16-bit index: a trace of more than 65,535 instructions
   fails to build (_PyJitIR_Emit() returns _PyJIT_NO_REF and sets
   ir->error). */

/* The machine form of a value */
typedef enum {
    _PyJIT_REP_NONE,
    _PyJIT_REP_WORD,      // a PyValue word
    _PyJIT_REP_PTR,       // a pointer: an object, a frame, a field's address
    _PyJIT_REP_I64,       // an integer
    _PyJIT_REP_BOOL,      // 0 or 1
    _PyJIT_REP_SCALED,    // an inline int's value shifted left by Py_INT_SHIFT
    _PyJIT_REP_SIZE,      // a size or index
    _PyJIT_REP_F64,       // a double, in a floating-point register
    _PyJIT_REP_ANY,       // (op table only) whatever the operands are
} _PyJitRep;

/* What is known of a word's class (jit.md 4.6) */
typedef enum {
    _PyJIT_KIND_ANY,
    _PyJIT_KIND_INT,      // an inline int
    _PyJIT_KIND_FLOAT,    // an inline float
    _PyJIT_KIND_INDEX,    // a tagged index
    _PyJIT_KIND_OBJECT,   // an object pointer
    _PyJIT_KIND_IMMORTAL, // an immortal object, or NULL
} _PyJitKind;

/* The ownership of a word (jit.md 4.7) */
typedef enum {
    _PyJIT_OWN_NONE,      // not a word
    _PyJIT_OWN_OWNED,     // the trace holds one count
    _PyJIT_OWN_BORROWED,  // uncounted; the keeper keeps it alive
    _PyJIT_OWN_UNCOUNTED, // an inline number, NULL or an immortal
} _PyJitOwn;

typedef enum {
    _PyJIT_LOWER_NONE,    // not lowered: a trace that holds it fails to compile
    _PyJIT_LOWER_MACHINE, // machine code (Python/jit/backends/<arch>/trace.c)
    _PyJIT_LOWER_CALL,    // a call of the row's C function (_PyJitOpInfo.call)
} _PyJitLowering;

typedef enum {
    _PyJIT_MEM_NONE = 0,
    _PyJIT_MEM_LOAD = 1,
    _PyJIT_MEM_STORE = 2,
    _PyJIT_MEM_INIT = 3,
} _PyJitMemRole;

typedef enum {
    _PyJIT_MEMKIND_NONE = 0,
    _PyJIT_MEMKIND_FIELD = 1, // {obj,frame,thread,cache}.* field ops
    _PyJIT_MEMKIND_RAW = 2,   // mem.{Load,Store}{8,16,32,64}
    _PyJIT_MEMKIND_TPL = 3,   // tpl.{Load,Store}
} _PyJitMemKind;

enum {
    _PyJIT_ASPECT_GUARD            = 1u << 0,
    _PyJIT_ASPECT_RC               = 1u << 1,
    _PyJIT_ASPECT_NEEDS_SNAP       = 1u << 2,
    _PyJIT_ASPECT_HAS_IMM          = 1u << 3,
    _PyJIT_ASPECT_CONCRETE_REP     = 1u << 4,
    _PyJIT_ASPECT_DCE_ROOT         = 1u << 5,
    _PyJIT_ASPECT_PINNED           = 1u << 6,
    _PyJIT_ASPECT_METHOD_ONLY      = 1u << 7,
    _PyJIT_ASPECT_METHOD_FORBIDDEN = 1u << 8,
    _PyJIT_ASPECT_KERNEL_FORBIDDEN = 1u << 9,
    _PyJIT_ASPECT_LINK_WRITER      = 1u << 10,
    _PyJIT_ASPECT_INLINE_CASES     = 1u << 11,
    _PyJIT_ASPECT_RESTARTABLE      = 1u << 12,
    _PyJIT_ASPECT_COMMUTATIVE      = 1u << 13,
};

/* The effects of rop_catalog.Effect, in its order */
enum {
    _PyJIT_EFFECT_reads = 1 << 0,
    _PyJIT_EFFECT_writes = 1 << 1,
    _PyJIT_EFFECT_allocates = 1 << 2,
    _PyJIT_EFFECT_raises = 1 << 3,
    _PyJIT_EFFECT_releases = 1 << 4,
    _PyJIT_EFFECT_runs_python = 1 << 5,
    _PyJIT_EFFECT_polls = 1 << 6,
    _PyJIT_EFFECT_switches_frame = 1 << 7,
};

/* What a call may do to the trace's state, from its declared effects
 * (rop_jit_ops.reentry_class; pyjit/design/externs-and-call-backend.md
 * 5.2), in increasing order.  The log compiler materializes by the class
 * alone (Python/jit/trace/expand.c after_call):
 * - NONE: pure, reads, writes, allocates, raises or releases(nodrain):
 *   nothing before or after; the facts its declared writes name die.
 * - FRAME: it takes a call's Args and reads the homes the call names
 *   through the frame: the dirty homes of that window are stored before
 *   it (a window trace.Flush), and no other.
 * - DRAINS: releases, whose deallocations run C only and queue the
 *   finalizers: nothing before it; after it the finalizer queue is tested,
 *   leaving through the word's continuation, whose exit drains.  own.Close
 *   is in this class but machine-lowered: its zero path deallocates and
 *   tests the queue (_PyTrace_Dealloc()).  A release that leaves the drain
 *   to a later point of its arm declares releases(nodrain) (NONE): a
 *   frame's retirement, whose arm tests the queue after the deliver.
 * - PYTHON: runs_python, polls or switches_frame: every frame is flushed
 *   before it; after it the finalizer queue is tested and each frame's
 *   disturbed bit, both leaving through the word's continuation, and every
 *   heap fact dies (its writes are every field). */
typedef enum {
    _PyJIT_REENTRY_NONE,
    _PyJIT_REENTRY_FRAME,
    _PyJIT_REENTRY_DRAINS,
    _PyJIT_REENTRY_PYTHON,
} _PyJitReentry;

/* The case a row's call took, by position, and the case's payload word (a
 * double as its bits), decoded from what the call left
 * (_PyTrace_CallOutcome) */
typedef struct {
    int64_t index;
    uint64_t payload;
} _PyTraceRet;

/* The words a call leaves (pyjit/design/externs-and-call-backend.md 5.6):
 * its result registers (R0, R1: a scalar, or the two words of a pair), the
 * words of its result area (M0-M2: what an out parameter or a result of
 * three words wrote) and the address of the op's out slot (SLOT, its last
 * operand), indexed by _PyTRACE_PART_* */
#define _PyTRACE_PART_R0 0
#define _PyTRACE_PART_R1 1
#define _PyTRACE_PART_M0 2
#define _PyTRACE_PART_M1 3
#define _PyTRACE_PART_M2 4
#define _PyTRACE_PART_SLOT 5
#define _PyTRACE_NPARTS 6
#define _PyTRACE_PART_NONE 0xFF

/* _PyJitOpInfo.scope: the call sets an honesty scope (pycore_honesty.h);
 * the low bits are the events it forbids */
#define _PyTRACE_SCOPED 0x80

/* A test of a part at its C width (the bits above it are undefined) */
typedef enum {
    _PyTRACE_CT_TRUE,
    _PyTRACE_CT_FALSE,
    _PyTRACE_CT_NONNULL,
    _PyTRACE_CT_NULL,
    _PyTRACE_CT_ZERO,
    _PyTRACE_CT_NONZERO,
    _PyTRACE_CT_NEGATIVE,
    _PyTRACE_CT_POSITIVE,
    _PyTRACE_CT_NONNEGATIVE,
    _PyTRACE_CT_INDEX,      // the part is the case's position
} _PyTraceCTestKind;

typedef struct {
    uint8_t test;           // _PyTraceCTestKind
    uint8_t part;           // _PyTRACE_PART_*
    uint8_t width;          // bytes
    uint8_t is_signed;
} _PyTraceCTest;

/* A case of a call: its tests, which hold together exactly when the C
 * function took it (none for an op with one result), and the part that is
 * its payload, extended from width bytes, or _PyTRACE_PART_NONE */
typedef struct {
    uint8_t ntests;
    _PyTraceCTest tests[2];
    uint8_t payload;
    uint8_t width;
    uint8_t is_signed;
} _PyTraceCOutcome;

/* Where a C function's out parameter points */
typedef enum {
    _PyTRACE_OUT_NONE,
    _PyTRACE_OUT_SLOT,      // the op's out slot, its last operand
    _PyTRACE_OUT_AREA,      // the call's result area (M0)
} _PyTraceOutKind;

/* The C signature of what a trace calls (pyjit/design/
 * externs-and-call-backend.md 3.1), which the generator writes from the
 * callee's prototype; _PyJitAbi_Classify() (Python/jit/target/api/jit_target.h) maps it
 * to registers and stack slots. */
typedef enum {
    _PyTRACE_C_INT,         // an integer of width bytes
    _PyTRACE_C_PTR,         // a pointer
    _PyTRACE_C_F64,         // a double
    _PyTRACE_C_AGG,         // a struct by value (an argument only)
} _PyTraceCKind;

typedef struct {
    uint8_t kind;           // _PyTraceCKind
    uint8_t width;          // bytes: an integer's, 8 for a pointer or a double
    uint8_t is_signed;
    uint16_t size;          // an AGG: its bytes
    uint8_t f64_words;      // an AGG: bit k, its eightbyte k holds only doubles
} _PyTraceCScalar;

#define _PyTRACE_CS_INT(width, is_signed) {_PyTRACE_C_INT, (width), (is_signed), 0, 0}
#define _PyTRACE_CS_PTR {_PyTRACE_C_PTR, 8, 0, 0, 0}
#define _PyTRACE_CS_F64 {_PyTRACE_C_F64, 8, 1, 0, 0}
#define _PyTRACE_CS_AGG(size, f64_words) {_PyTRACE_C_AGG, 0, 0, (size), (f64_words)}

#define _PyTRACE_MAX_C_ARGS 8

typedef struct {
    uint8_t nargs;
    uint8_t nresult;        // 0: void; 1: a scalar; 2 or 3: the words of a struct
    _PyTraceCScalar result[3];
    _PyTraceCScalar args[_PyTRACE_MAX_C_ARGS];
} _PyTraceCSig;

/* The test externs (Python/jit/target/abi.c): C functions of the call shapes
 * that Lib/test/test_trace_abi.py compiles kernels against, through the
 * test-only ops trace.TestArgs7, TestArgs8, TestMixed and TestStructs */
typedef struct {
    int64_t i;
    double x;
} _PyTraceTestPair;

typedef struct {
    int64_t w[4];
} _PyTraceTestQuad;

extern int64_t _PyTraceTest_Args7(int64_t a0, int64_t a1, int64_t a2, int64_t a3,
                                  int64_t a4, int64_t a5, int64_t a6);
extern int64_t _PyTraceTest_Args8(int64_t a0, int64_t a1, int64_t a2, int64_t a3,
                                  int64_t a4, int64_t a5, int64_t a6, int64_t a7);
extern double _PyTraceTest_Mixed(int64_t a0, double x, int64_t a1, int64_t a2, int64_t a3,
                                 int64_t a4, int64_t a5, int64_t a6);
/* x != 0, in al, with every other bit of rax set: a C bool whose upper bits
 * are undefined (trace.TestBoolDirty, TestBoolCases) */
extern bool _PyTraceTest_BoolDirty(int64_t x);
/* a, after creating an object when a is not 0: trace.TestDishonest, whose
 * scope forbids it */
extern int64_t _PyTraceTest_Dishonest(int64_t a);
extern int64_t _PyTraceTest_Structs(_PyTraceTestPair p, _PyTraceTestQuad q, int64_t a0,
                                    int64_t a1, int64_t a2, int64_t a3, int64_t a4,
                                    int64_t a5);

/* Caller-home transfer protocol for Args-taking call externs
 * (`call_homes(...)` in Python/register_ops/calls.rop). */
typedef enum {
    JIT_HOMES_NONE = 0,
    JIT_HOMES_BORROW = 1,
    JIT_HOMES_TRANSFER = 2,
    JIT_HOMES_PUSH_INIT = 3,
    JIT_HOMES_TRANSFER_INIT = 4,
    JIT_HOMES_BORROW_RETIRE_ERROR = 5,
} JitCallHomes;

typedef struct {
    const char *name;       // "val.IntScaled", "leaf.box_i64", "core.Guard"
    uint8_t lowering;       // _PyJitLowering
    uint8_t test_only;      // an op of the kernel form, which only tests use
    uint8_t nargs;
    uint8_t ncases;         // 1: one result (rep cases[0]); more: an op with cases
    uint8_t args[_PyJIT_MAX_ARGS];    // _PyJitRep of each operand
    uint8_t cases[_PyJIT_MAX_CASES];  // _PyJitRep of each case's payload
    uint8_t owned;          // bit i: case i's payload is an owner
    uint16_t effects;
    /* The row's C function, which _PyJIT_LOWER_CALL calls */
    const void *call;
    /* Its evaluation adapter: one signature for every row.  It takes the
     * operands as words (rop_jit_ops.adapter_lines), calls the C function
     * under its prototype and writes the parts the call leaves; the log
     * compiler's fold and evaluation mode call it, through
     * _PyJitFold_CallRow() */
    void (*eval)(const uint64_t *args, uint64_t *parts);
    /* The C signature of the C function: a parameter per operand (a struct
     * by value), then the out parameter, if it has one */
    _PyTraceCSig csig;
    /* Each case's outcome (ncases of them), or NULL for an op not called */
    const _PyTraceCOutcome *outcomes;
    /* Where the out parameter points (_PyTraceOutKind), and the bytes of
     * the result area the call uses: an out parameter's, or a result of
     * three words */
    uint8_t out;
    uint16_t area;
    /* The honesty scope of the call in an assert build: _PyTRACE_SCOPED
     * with the events it forbids (pycore_honesty.h), or 0 for none */
    uint8_t scope;
    /* The facts of the row's declared test(...), which its true result
     * proves and a log entry's facts decide: each of an operand, EXACT
     * with its type (the log compiler's fold, the optimizer) */
    uint8_t ntests;
    struct {
        uint8_t fact;       // _PyJIT_FACT_*
        uint8_t arg;        // the operand it is of
        const void *type;   // EXACT: the type object
    } tests[_PyJIT_MAX_TESTS];
    /* tests are necessary for true: a failed fact makes the row false.
     * tests_decide, from `test(...) decides`: they are sufficient too, and
     * the row is true when every one holds */
    uint8_t tests_decide;
    /* What the optimizer and the verifier read of the contract (jit.md 3.6,
     * 6.7).  writes: the fields it writes, bit i for field i, every field
     * for a bare `writes` or `runs_python`; obj.StoreField and
     * obj.InitField write their instruction's field instead.  spends: bit
     * i, it takes the owner of operand i (a field op takes its value's
     * owner when the field owns).  fresh: case 0's payload is a new object
     * (obj.Allocate's row).  pure: equal operands give an equal result, so
     * it folds and CSEs.  sets: the init field of the new object that an
     * allocator row sets from its size operand (its layout's
     * `alloc(SYM sets(f))`), or _PyJIT_FIELD_COUNT.  frame_args: it
     * takes a call's Args, the word's address, and reads the homes the call
     * names through the frame, which a trace.Flush before it stores.
     * new_frame: its declared result is a NewFrame, a frame it pushes on
     * the thread's arena (frame.Allocate, the push leaves), which a
     * snapshot may name as a callee frame.  dead_frame: the operand,
     * counting from 1, of declared type DeadFrame that it does not borrow
     * (the retire leaves), or 0: the frame it retires, closing every owner
     * in its slots, which no instruction or snapshot names after it.
     * nodrain: it releases without draining (`releases(nodrain)`): the
     * finalizers its closes queue wait for a later drain point.
     * writes_through: the operand, counting from 1, whose object its writes
     * are of (a row that `inits` every field it writes on the frame it is
     * passed new), or 0: its writes may reach any object. */
    uint64_t writes[_PyJIT_FIELD_WORDS];
    uint8_t spends;
    uint8_t fresh;
    uint8_t pure;
    uint8_t frame_args;
    uint8_t new_frame;
    uint8_t binds_args;
    uint8_t maybe_args;         // bit i: operand i accepts Maybe<B>/Maybe<O>
    uint8_t nonnull_results;    // bit i: case i yields non-optional B or O
    uint8_t call_homes;         // JitCallHomes protocol
    uint8_t dead_frame;
    uint8_t nodrain;
    uint8_t writes_through;
    uint16_t sets;
    /* Its facts, from the row's declarations (jit.md 3.2; the trace facts,
     * _PyJitFacts).  requires: what each operand must be before it runs,
     * which the verifier proves.  ensures: what case `case` guarantees of
     * subject, its payload (_PyJIT_FACT_RESULT) whenever the row gives
     * it, or an operand, which the case's fused guard establishes from the
     * instruction on.  A fact of a type, EXACT, names it.  A required fact
     * of a home the row takes by address (push_plan's callable, `home`) is
     * of the value the slot holds, which _PyJitIR_Verify() proves.  nwitness: the
     * requirements no value's facts state (a relation, a heap or context
     * fact), each of which the instruction depends on a check for
     * (_PyTraceDep, from the template's witnesses). */
    uint8_t nrequires;
    struct {
        uint8_t fact;       // _PyJIT_FACT_*
        uint8_t arg;        // the operand it is of
        const void *type;   // EXACT: the type object
        uint8_t home;       // arg is a home's address: the fact is of its value
    } requires[_PyJIT_MAX_REQUIRES];
    uint8_t nwitness;
    uint8_t nensures;
    struct {
        uint8_t ncase;      // the case that ensures it
        uint8_t fact;       // _PyJIT_FACT_*
        uint8_t subject;    // the operand, or _PyJIT_FACT_RESULT: the payload
        const void *type;   // EXACT: the type object
    } ensures[_PyJIT_MAX_ENSURES];
    /* What its copy passes by pointer (rop_jit_ops): structs, bit i,
     * operand i points to a struct of struct_size bytes (a recipe), which
     * the copy reads; out_size, its last operand is its out slot
     * (trace.Slot) of that many bytes, which the copy writes: a struct
     * whose address is a case's payload, or a case's second payload word.
     * held: the case that is a span of owners holding its container
     * (payload: the hold's owner), which stands for case held_of (payload:
     * the items); 0 if none */
    uint8_t structs;
    uint16_t struct_size;
    uint16_t out_size;
    uint8_t held;
    uint8_t held_of;
    /* Its declared sufficient(...) sets: the facts that make the row true
     * together, where its tests are necessary only.  Each entry is of one
     * set and one operand: the facts (bit f: _PyJIT_FACT_f) the operand
     * must have.  sufficient_decides, from `decides` after the last set:
     * the row is true exactly when one set holds, so it is false when every
     * set has a fact that fails.  The fold rule fold_test, the fact
     * analysis and the log compiler's logged_test apply them. */
    uint8_t nsufficient;
    struct {
        uint8_t set;
        uint8_t arg;
        uint32_t facts;
    } sufficient[_PyJIT_MAX_SUFFICIENT];
    uint8_t sufficient_decides;
    /* Its _PyJitReentry, from its declared effects */
    uint8_t reentry;
    /* Its declared `virtual(case)`: the index plus 1 of the case it takes
     * when its frame operand is a trace's virtual frame
     * (Python/jit/trace/passes/vframe.c); 0 if none */
    uint8_t virtual_case;
    /* Compact table-driven op aspects (Tools/cases_generator/rop_jit_ops.py) */
    uint8_t mem_role;       // _PyJitMemRole
    uint8_t mem_kind;       // _PyJitMemKind
    uint8_t mem_domain;     // _PyJitFieldDomain
    uint8_t mem_width;      // bytes (1/2/4/8), or 0 for field-dependent / non-mem
    uint16_t aspects;       // _PyJIT_ASPECT_* bitmask
    uint8_t writes_heap;    // bitwise OR of _PyJitHeapClass across writes[]
    uint8_t imm_kind;       // _PyJitOpImmKind
    uint8_t ns;             // _PyJitOpNamespace
} _PyJitOpInfo;

/* A fact of a value (_PyJIT_FACT_*): its name in lib/facts.rop, the facts
 * it implies as a set (bit f: _PyJIT_FACT_f), itself included, and the
 * exact type it implies (val.IsInlineInt: int), or NULL.  versioned: a
 * fact of an object's type at its version (lib/facts.rop `reads(...)`),
 * with decider the row that decides it, which the recorder runs to log it.
 * A trace never carries a versioned fact (Python/jit/ir/facts.c establish). */
typedef struct {
    const char *name;
    uint32_t implies;
    const void *type;
    uint8_t versioned;
    uint16_t decider;
} _PyJitFactInfo;

/* An exact type whose obj.IsExact implies more or less than an object:
 * an inline one (an inline int is exactly int) or an immortal one */
typedef struct {
    const void *type;
    uint32_t implies;
} _PyJitExactInfo;

/* How a field is reached */
typedef enum {
    _PyJIT_SHAPE_SCALAR,  // a scalar, word or pointer member
    _PyJIT_SHAPE_INLINE,  // Inline<...>: its address, or element i in place
    _PyJIT_SHAPE_POINTED, // Ptr<Array<K>>: element i of the array it points to
} _PyJitFieldShape;

/* How a field of a virtual frame derives (`virtual(...)` in
 * lib/layouts.rop; rop_catalog.Derive): a trace's inlined level that has no
 * frame in memory until it materializes (Python/jit/trace/passes/vframe.c).  NONE: the
 * field is not a frame's and no enter links it. */
typedef enum {
    _PyJIT_DERIVE_NONE,
    _PyJIT_DERIVE_CALLER,     // the caller's frame
    _PyJIT_DERIVE_DEPTH,      // the caller's depth plus one
    _PyJIT_DERIVE_CODE,       // the level's code
    _PyJIT_DERIVE_FUNCTION,   // the level's function
    _PyJIT_DERIVE_VIA,        // a field of the level's function (derive_via)
    _PyJIT_DERIVE_ZERO,       // 0 or NULL
    _PyJIT_DERIVE_HOMES,      // the level's homes
    _PyJIT_DERIVE_LINK,       // written when the frame materializes
    _PyJIT_DERIVE_ARENA,      // the arena top, counting the virtual frames
    _PyJIT_DERIVE_ESCAPE,     // none: a read materializes the frame
} _PyTraceDerive;

/* Stratified heap effect class for layout fields (_PyJitFieldInfo.heap_class)
 * and op write summaries (_PyJitOpInfo.writes_heap).  Bitmask values match
 * MJ_HEAP_* in Python/jit/method/opt.h. */
typedef enum {
    _PyJIT_HEAP_NONE = 0,
    _PyJIT_HEAP_CONTAINERS = 1 << 0,
    _PyJIT_HEAP_SHAPES = 1 << 1,
    _PyJIT_HEAP_PYTHON = 1 << 2,
    _PyJIT_HEAP_ALL = (1 << 0) | (1 << 1) | (1 << 2),
} _PyJitHeapClass;

typedef struct {
    const char *name;       // "Frame.slots"
    int32_t offset;         // of the C member in its struct
    uint8_t size;           // bytes of the member, or of an element
    uint8_t shape;          // _PyJitFieldShape
    uint8_t rep;            // _PyJitRep of what a load yields
    uint8_t is_signed;      // a narrow load sign-extends
    uint8_t owned;          // a word that owns: a store yields the old owner
    uint8_t is_init;        // immutable after publication (layout field `init`)
    uint8_t is_maybe;       // load may yield PyValue_NULL (Maybe<V> or Frame.slots)
    uint8_t domain;         // _PyJitFieldDomain: disjoint storage domain
    uint8_t heap_class;     // _PyJitHeapClass: stratified heap effect class
    uint8_t derive;         // _PyTraceDerive: how it derives for a virtual frame
    uint16_t derive_via;    // _PyJIT_DERIVE_VIA: the function's field
} _PyJitFieldInfo;

PyAPI_DATA(const _PyJitOpInfo) _PyJit_Ops[_PyJIT_OP_COUNT];

/* The case that op's call took and its payload, from the parts it left
 * (_PyTRACE_PART_*): -1 if no case's tests hold */
PyAPI_FUNC(int) _PyTrace_CallOutcome(int op, const uint64_t *parts, _PyTraceRet *ret);
PyAPI_DATA(const _PyJitFieldInfo) _PyJit_Fields[_PyJIT_FIELD_COUNT];
PyAPI_DATA(const _PyJitFactInfo) _PyJit_Facts[_PyJIT_FACT_COUNT];
PyAPI_DATA(const _PyJitExactInfo) _PyJit_ExactTypes[_PyJIT_EXACT_TYPES];

/* True if an object with known exact type `exact_tp` (or any PyObject when
 * `exact_tp` is NULL for PyObject header fields) owns the C layout of `field`. */
PyAPI_FUNC(int) _PyJitField_OwnerMatchesType(uint16_t field, const void *exact_tp);

typedef uint16_t _PyJitRef;
#define _PyJIT_NO_REF          ((_PyJitRef)0xFFFF)
#define _PyJIT_NO_SNAP         ((uint16_t)0xFFFF)
/* Disjoint _PyJitRef namespaces:
 *   [0x0000, 0xFF00): valid SSA instruction indices (< _PyJIT_MAX_INS)
 *   [0xFF00, 0xFF40): compile-time recipe sentinels (REF_RECIPE / MJ_REF_RECIPE)
 *   [0xFF40, 0xFF80): virtual-frame markers (VFRAME / MJ_INLINE_REF_VFRAME)
 *   [0xFFFC, 0xFFFF]: emitter rule & null sentinels (_PyTRACE_RULE_RETRY..NO_REF) */
#define _PyJIT_MAX_INS         0xFF00u
#define _PyJIT_REF_RECIPE_BASE 0xFF00u
#define _PyJIT_REF_VFRAME_BASE 0xFF40u
#define _PyJIT_REF_SENTINEL_BASE 0xFFFCu

/* Named own.Close immediate flags:
 *   bit 0: _PyJIT_CLOSE_NODRAIN — close without draining the finalizer queue
 *          (used inside Return.* before a subsequent drain point). Note: this
 *          does NOT prevent synchronous C tp_dealloc (which can release the
 *          GIL, e.g. mmap_object_dealloc) or guarantee frame/heap stability.
 *   bits 1..2: optional proven exact-type hint for typed freelist close stubs
 *              (_PyJIT_CLOSE_TYPE_SHIFT / _PyJIT_CLOSE_TYPE_MASK / _PyJIT_CLOSE_TYPE_*).
 *   bit 3: _PyJIT_CLOSE_SAFE_DEALLOC — proven that this own.Close cannot invoke
 *          a GIL-releasing, Python-running, or frame/heap-mutating tp_dealloc
 *          (either proven refcnt >= 2 or proven exact leaf no-finalizer builtin).
 *          Always implies _PyJIT_CLOSE_NODRAIN. */
#define _PyJIT_CLOSE_NODRAIN      1
#define _PyJIT_CLOSE_TYPE_SHIFT   1
#define _PyJIT_CLOSE_TYPE_MASK    0x3
#define _PyJIT_CLOSE_TYPE_TUPLE   1
#define _PyJIT_CLOSE_TYPE_UNICODE 2
#define _PyJIT_CLOSE_SAFE_DEALLOC 8

/* Canonical own.Close mode covering every valid combination of drain and
 * dealloc-safety flags. Makes the invalid state (SAFE_DEALLOC without
 * NODRAIN) unrepresentable and replaces raw imm bit tests in passes/backends. */
typedef enum {
    JIT_CLOSE_DRAINING     = 0, /* may dealloc and drain finalizers */
    JIT_CLOSE_NODRAIN      = 1, /* may dealloc; defers finalizer drain */
    JIT_CLOSE_SAFE_DEALLOC = 2, /* proven safe leaf/shared dealloc; implies nodrain */
} JitCloseMode;

typedef enum {
    JIT_CLOSE_TYPE_NONE    = 0,
    JIT_CLOSE_TYPE_TUPLE   = _PyJIT_CLOSE_TYPE_TUPLE,
    JIT_CLOSE_TYPE_UNICODE = _PyJIT_CLOSE_TYPE_UNICODE,
} JitCloseTypeHint;

static inline uint8_t
_PyJitClose_TypeHint(int64_t imm)
{
    return (uint8_t)((imm >> _PyJIT_CLOSE_TYPE_SHIFT) & _PyJIT_CLOSE_TYPE_MASK);
}

static inline int
_PyJitClose_ModeDrains(JitCloseMode mode)
{
    return mode == JIT_CLOSE_DRAINING;
}

static inline int
_PyJitClose_ModeMayDealloc(JitCloseMode mode)
{
    return mode != JIT_CLOSE_SAFE_DEALLOC;
}

/* Encode (mode, type_hint) into an own.Close instruction immediate. */
PyAPI_FUNC(int64_t) _PyJitClose_EncodeImm(JitCloseMode mode, uint8_t type_hint);

typedef struct {
    uint16_t op;            // _PyJitOpId
    uint8_t rep;            // _PyJitRep of the result
    uint8_t own;            // _PyJitOwn of a word result
    uint8_t nargs;
    uint16_t snap;          // the snapshot of a guard or fused guard, or _PyJIT_NO_SNAP
    uint32_t args;          // the first operand in _PyJitIR.operands
    _PyJitRef keeper;     // _PyJIT_OWN_BORROWED: what keeps the value alive;
                            // an obj.StoreField's owned old value: the load of
                            // the same access whose word it is, if known
    uint16_t field;         // field ops: _PyJitFieldId
    /* The immediate, which the op's view names: trace.Const `value` (a
     * double as its bits); a field op of an array field without an index
     * operand, `at`: the constant index, or -1 for the member itself (an
     * inline field's address, an array's pointer); an op with cases,
     * `ncase`: the case it follows; trace.Arg and trace.Result, `index`.
     * Readers use the view, not this field. */
    int64_t imm;
} _PyJitIns;
static_assert(sizeof(_PyJitIns) == 24, "_PyJitIns layout");

/* Decode the canonical JitCloseMode of an own.Close instruction. */
PyAPI_FUNC(JitCloseMode) _PyJitClose_Mode(const _PyJitIns *ins);

/* Single source of truth for whether an own.Close instruction may invoke a C
 * tp_dealloc that releases the GIL or mutates frame/heap state. */
static inline int
_PyJitClose_MayInvokeDealloc(const _PyJitIns *ins)
{
    assert(ins != NULL && ins->op == _PyJIT_OP_own_Close);
    return (ins->imm & _PyJIT_CLOSE_SAFE_DEALLOC) == 0;
}

/* The interpreter state an exit restores */
typedef enum {
    _PyJIT_SNAP_BEFORE,   // before word: the word runs again
    _PyJIT_SNAP_AT,       // at a point: execution goes on at word
    _PyJIT_SNAP_RAISE,    // at a raise point of word, with the exception set
    _PyJIT_SNAP_CONT,     // inside word: the rest of its template runs (cont)
    _PyJIT_SNAP_COMPLETE, // after word's callee returned: its completion runs
                            // in the interpreter, the result in the discard slot
} _PyJitSnapKind;

/* How a continuation starts at template op (block, op) */
typedef enum {
    _PyTRACE_CONT_AT,       // run op and what follows it
    _PyTRACE_CONT_CASE,     // op has cases: take case and payload's edge
    _PyTRACE_CONT_RETURNED, // op has cases: take the edge of the case the
                            // call returned (the exit's R0), its payload R1
} _PyTraceContStart;

/* A template value of a continuation and the trace value it has */
typedef struct {
    uint16_t index;
    _PyJitRef value;
} _PyTraceContValue;

typedef struct {
    uint16_t handler;       // the arm whose template runs (a candidate's own)
    uint16_t block, op;
    uint8_t start;          // _PyTraceContStart
    uint8_t ncase;          // CASE: the case
    _PyJitRef payload;    // CASE: its payload, or _PyJIT_NO_REF
    _PyJitRef out;        // RETURNED: the call's out slot (trace.Slot), whose
                            // word is the second payload of an edge that has
                            // two, or _PyJIT_NO_REF
    uint32_t values, nvalues;   // in _PyJitIR.cont_values
} _PyTraceCont;

/* What an exit does to make a home's slot word of its value.  The slot's
 * old content is never closed: the trace closed a dirty home's old owner. */
typedef enum {
    _PyJIT_RESTORE_KEEP,      // committed (stored by a trace.Flush, or by the
                                // push into a new frame, since its last
                                // write): the slot holds the value and its count
    _PyJIT_RESTORE_STORE,     // an owned or uncounted word: stored as it is
    _PyJIT_RESTORE_DUP,       // a borrowed word: counted, then stored
    _PyJIT_RESTORE_INT,       // a scaled int: its inline int word
    _PyJIT_RESTORE_INDEX,     // a size: its tagged index
    _PyJIT_RESTORE_BOOL,      // a Bool: True or False
    _PyJIT_RESTORE_DOUBLE,    // a double: PyValue_FromDouble, which cannot fail
} _PyJitRestore;

/* The slot of a virtual frame's home that is its function (Frame.funcobj),
 * which the exit's materialization takes */
#define _PyTRACE_SLOT_FUNC UINT16_MAX

typedef struct {
    uint16_t slot;          // the home's index in its frame's slots, or
                            // _PyTRACE_SLOT_FUNC
    uint8_t frame;          // its frame: an index in the snapshot's frames (0: the root)
    uint8_t restore;        // _PyJitRestore, checked against the value by the verifier
    _PyJitRef value;
} _PyJitHome;

typedef enum {
    _PyTRACE_LFRAME_ROOT,   // the trace's frame
    _PyTRACE_LFRAME_CALL,   // a callee that the trace entered
} _PyTraceLFrameKind;

typedef enum {
    _PyTRACE_EXC_THREAD,    // the frame shares the thread's exc_info
} _PyTraceExcState;

#define _PyTRACE_NO_LFRAME UINT16_MAX

/* A logical frame: an activation the trace runs, apart from the pointer
 * that materializes it (a snapshot frame's).  Lowering appends one at
 * each enter (two for __init__'s); 0 is the root's. */
typedef struct {
    uint16_t code;          // its code: an index in _PyJitIR.codes
    uint16_t caller;        // the logical frame it returns to (root: _PyTRACE_NO_LFRAME)
    uint8_t kind;           // _PyTraceLFrameKind
    uint8_t budget;         // the recursion units it holds: 0 for the root, 1 else
    uint8_t exc;            // _PyTraceExcState
    /* Its continuation in its caller */
    uint16_t return_slot;   // the caller's home that takes its result
    uint32_t call_word;     // the caller's word that waits for it
    uint32_t ret_word;      // the caller's word that goes on after it
    uint16_t complete;      // the template index of the completion that the
                            // caller runs between them (0: none)
    uint16_t nlocals;       // the slots that f_locals and tracebacks see
} _PyTraceLFrame;

/* A frame of a snapshot's stack.  A virtual frame (Python/jit/trace/passes/vframe.c),
 * an inlined callee with no frame in memory, has no pointer: the exit
 * materializes it from its logical frame and its function, a home of slot
 * _PyTRACE_SLOT_FUNC.  The real frames are a prefix of the stack. */
typedef struct {
    _PyJitRef frame;      // its pointer: trace.Frame for the root, else the
                            // result of the push or the materialization
                            // (a new_frame op); _PyJIT_NO_REF if virtual
    uint16_t lframe;        // its activation: an index in _PyJitIR.lframes
    uint32_t word;          // where it resumes: the innermost frame at the
                            // snapshot's word, a caller at its callee's call word
} _PyJitSnapFrame;

typedef struct {
    uint8_t kind;           // _PyJitSnapKind
    uint16_t npre_releases; // prefix of releases closed non-draining before finalizer drain
    uint32_t word;          // the innermost frame's word to resume at, or the raising word
    uint32_t raise_entry;   // _PYTRACE_SNAP_RAISE: the error entry (_PyIR_ERROR_ENTRY)
    uint32_t frames;        // the root's entry in _PyJitIR.frames
    uint32_t nframes;       // 0 only in a kernel, which has no frame
    uint32_t homes;         // the first home in _PyJitIR.homes
    uint32_t nhomes;
    uint32_t releases;      // the first release in _PyJitIR.releases
    uint32_t nreleases;
    uint32_t cont;          // CONT: its _PyJitIR.conts entry
} _PyJitSnap;

/* A row's dependence on the check that establishes one of its witnessed
 * requirements (_PyJitOpInfo.nwitness): instruction at needs Bool by to
 * have truth want there, as an elided guard would (jit.md 3.2, 6.7).  The
 * verifier proves it as it proves an elided guard, so a pass that moves the
 * row must keep it after its check. */
typedef struct {
    uint32_t at;
    _PyJitRef by;
    uint8_t want;
} _PyTraceDep;

/* A guard that the optimizer removed because an earlier one proves it: at
 * is the instruction it would have preceded, cond the Bool it tested and
 * want the truth it required.  The verifier checks that the facts behind it
 * still hold there (jit.md 6.8, _PyJitIR_Verify()). */
typedef struct {
    uint32_t at;
    _PyJitRef cond;
    uint8_t want;
} _PyTraceElided;

#define _PyTRACE_MAX_PASSES 16

/* What the passes removed (the registry's counters, Python/jit/trace/passes/pass.c) */
typedef struct _PyTraceOptStats {
    uint32_t folds;             // ops that fold to a constant
    uint32_t pure_cse;          // pure ops that an earlier one gave
    uint32_t loads_cse;         // 3: loads that an earlier load gave
    uint32_t loads_forwarded;   // 4: loads that an earlier store gave
    uint32_t guards_elided;     // guards an earlier guard proves
    uint32_t hoisted;           // values a peeled loop took from its peeled iteration
    uint32_t dups, closes;      // 5: refcount ops on uncounted values
    uint32_t pairs;             // 5: own.Dup/own.Close pairs cancelled
    uint32_t dead, dead_loads;  // 6: instructions removed, loads among them
    uint32_t nan_checks;        // NaN checks of doubles that never become words
    uint32_t snaps_shared;      // guards that took the previous snapshot
    uint32_t sunk;              // allocations that no instruction but their fields saw
    uint32_t materialized;      // virtual frames the trace materializes (Python/jit/trace/passes/vframe.c)
    uint32_t zone_bytes;        // what the compilation took from its zone
    /* The work (_PyTraceWork) of emission and of each whole-trace pass, by
     * its index in the registry (_PyTrace_Passes) */
    uint32_t emit_work;
    uint32_t work[_PyTRACE_MAX_PASSES];
} _PyTraceOptStats;

typedef struct _PyJitIR {
    /* The compilation's memory (Python/jit/core/api/jit_zone.h) */
    _PyJitZone *zone;
    _PyJitIns *ins;
    uint32_t nins, ins_cap;
    _PyJitRef *operands;
    uint32_t noperands, operands_cap;
    _PyJitSnap *snaps;
    uint32_t nsnaps, snaps_cap;
    _PyJitSnapFrame *frames;
    uint32_t nframes, frames_cap;
    _PyTraceLFrame *lframes;
    uint32_t nlframes, lframes_cap;
    _PyJitHome *homes;
    uint32_t nhomes, homes_cap;
    _PyJitRef *releases;
    uint32_t nreleases, releases_cap;
    _PyTraceCont *conts;
    uint32_t nconts, conts_cap;
    _PyTraceContValue *cont_values;
    uint32_t ncont_values, cont_values_cap;
    _PyTraceElided *elided;
    uint32_t nelided, elided_cap;
    /* The rows' witnesses, in the order of their instructions */
    _PyTraceDep *deps;
    uint32_t ndeps, deps_cap;
    /* The codes of its logical frames, the root's first
     * (PyCodeObject *, borrowed: the log holds them while it compiles; a
     * compiled trace holds the others, the codes it inlines) */
    void **codes;
    uint32_t ncodes, codes_cap;
    /* The feedback entries that the calls of observed callees stand on
     * (_PyTraceReduce, the log's callee records): the constants of the trace
     * point into them, and they are read when it runs.  A block of the zone's
     * that the compiled trace takes (_PyJitZone_AllocOwned); the code of
     * each callee owns the executing copy that a record names, and the trace
     * holds that code (ir->codes) */
    _PyFbCall *callees;
    uint32_t ncallees;
    /* Each instruction's provenance ID (JitLocId in loctab), captured from
     * ir->loc when emitted; 0 (JIT_LOC_NONE) when no location table is attached. */
    JitLocTable *loctab;
    uint32_t *locs;
    uint32_t locs_cap, loc;
    /* Optional optimizer statistics (allocated for Trace IR; NULL in Method blocks). */
    _PyTraceOptStats *opt;
    /* The frameless form that tests compile: int fn(const uint64_t *in,
     * uint64_t *out), with trace.Arg, trace.Result and trace.Return */
    int kernel;
    /* The loop is peeled: the iteration runs once before trace.Loop
     * (jit.md 6.8), and the trace counts that pass of the header at its
     * entry */
    int peeled;
    /* A build step ran out of memory or past _PyJIT_MAX_INS */
    int error;
    /* Synthetic test-only IR (Modules/_testinternalcapi/trace_backend.c) that
     * may intentionally emit invalid refs to test _PyJitIR_Verify() */
    int unchecked;
} _PyJitIR;

/* A trace in zone, which holds its arrays (and the trace itself) until the
 * zone is reset; NULL when out of memory */
PyAPI_FUNC(_PyJitIR *) _PyJitIR_New(_PyJitZone *zone, int kernel);

/* Append instruction proto with its nargs operands args (proto->args is
 * ignored).  A rep of NONE takes the op table's result rep, or for an op of
 * any rep its first operand's (an integer for a constant).  Returns the new
 * value, or _PyJIT_NO_REF with ir->error set. */
PyAPI_FUNC(_PyJitRef) _PyJitIR_Emit(_PyJitIR *ir, const _PyJitIns *proto,
                                        const _PyJitRef *args);

/* Emit proto with args into out while inheriting instruction k's provenance
 * from in->locs[] (falling back to in->locs[in->nins - 1] if k >= in->nins). */
PyAPI_FUNC(_PyJitRef) _PyJitIR_EmitLike(_PyJitIR *out, const _PyJitIR *in,
                                        uint32_t k, const _PyJitIns *proto,
                                        const _PyJitRef *args);

/* Update the JitCloseMode or typed deallocator hint of own.Close instruction k
 * while preserving its other orthogonal close metadata. */
PyAPI_FUNC(void) _PyJitIR_SetCloseMode(_PyJitIR *ir, uint32_t k, JitCloseMode mode);
PyAPI_FUNC(void) _PyJitIR_SetCloseTypeHint(_PyJitIR *ir, uint32_t k, uint8_t type_hint);

/* The rep that instruction ins's op declares for its result (jit.md 4.6): the
 * followed case's payload rep in the op table, a field op's field rep, or for
 * an op of any rep (the builtins, own.Dup, trace.Phi) its first operand's.
 * _PyJitIR_Emit gives it to an instruction proposed with rep NONE, and the
 * verifier checks every instruction's rep against it. */
PyAPI_FUNC(uint8_t) _PyJitIR_DeclaredRep(const _PyJitIR *ir, const _PyJitIns *ins,
                                           const _PyJitRef *args);

/* Split pre-drain and post-drain release lists for snapshot construction.
 * Pre-drain releases close non-draining before queued finalizers drain on exit;
 * post-drain releases close after. */
typedef struct {
    const _PyJitRef *pre;
    uint32_t npre;
    const _PyJitRef *post;
    uint32_t npost;
} JitReleaseList;

typedef enum {
    JIT_RELEASE_PRE_DRAIN  = 0,
    JIT_RELEASE_POST_DRAIN = 1,
} JitReleaseWhere;

typedef struct {
    const _PyJitRef *add;
    uint32_t nadd;
    JitReleaseWhere where;
} JitReleaseEdit;

/* Append a snapshot of the nframes frames (root first; 0 in a kernel) with
 * separate pre-drain and post-drain release lists. Deduplicates releases in
 * order (first appearance wins, keeping any pre-drain ref in the pre prefix)
 * and sets npre_releases automatically. Returns the snapshot index, or
 * _PyJIT_NO_SNAP with ir->error set. */
PyAPI_FUNC(uint16_t) _PyJitIR_SnapshotEx(_PyJitIR *ir, _PyJitSnapKind kind,
                                         uint32_t word, uint32_t raise_entry,
                                         const _PyJitSnapFrame *frames, uint32_t nframes,
                                         const _PyJitHome *homes, uint32_t nhomes,
                                         JitReleaseList rel);

/* Read-only view of snapshot snap's split pre-drain and post-drain releases. */
PyAPI_FUNC(JitReleaseList) _PyJitIR_SnapReleases(const _PyJitIR *ir, uint16_t snap);

/* Append a snapshot of the nframes frames (root first; 0 in a kernel);
 * returns its index, or _PyJIT_NO_SNAP with ir->error set */
PyAPI_FUNC(uint16_t) _PyJitIR_Snapshot(_PyJitIR *ir, _PyJitSnapKind kind,
                                         uint32_t word, uint32_t raise_entry,
                                         const _PyJitSnapFrame *frames, uint32_t nframes,
                                         const _PyJitHome *homes, uint32_t nhomes,
                                         const _PyJitRef *releases, uint32_t nreleases);

/* The index of code in ir->codes, appended if new; -1 with ir->error set
 * on failure */
PyAPI_FUNC(int) _PyJitIR_Code(_PyJitIR *ir, void *code);

/* Append logical frame lf; returns its index, or -1 with ir->error set */
PyAPI_FUNC(int) _PyJitIR_LFrame(_PyJitIR *ir, const _PyTraceLFrame *lf);

/* Copy ir's codes and logical frames into out, which has none, at the same
 * indices; -1 with out->error set on failure */
PyAPI_FUNC(int) _PyJitIR_CopyFrames(_PyJitIR *out, const _PyJitIR *ir);

/* Whether slot lies in the window of the call word head: the homes that a
 * row of class _PyJIT_REENTRY_FRAME reads through the frame, the
 * callable's and the call's slot operands */
PyAPI_FUNC(int) _PyJitIR_InCallWindow(const _PyIRWord *head, int slot);

/* trace.Flush's window: the dirty homes of its snapshot that it stores */
typedef enum {
    _PyTRACE_FLUSH_ALL,       // every frame's, and the innermost instr_ptr
    _PyTRACE_FLUSH_WINDOW,    // the innermost frame's in its call word's window
    _PyTRACE_FLUSH_FRAME,     // the innermost frame's, which retires next
} _PyTraceFlushKind;

/* Whether a trace.Flush of kind (_PyTraceFlushKind) whose snapshot is s
 * stores home.  The snapshot lists every home, as any snapshot of the
 * trace's state does; the kind decides only the stores */
PyAPI_FUNC(int) _PyJitIR_FlushStores(const _PyJitIR *ir, int kind, const _PyJitSnap *s,
                                       const _PyJitHome *home);

/* The action that makes a dirty home's slot word of value v, from its rep
 * and ownership (_PyJIT_RESTORE_STORE .. DOUBLE) */
PyAPI_FUNC(uint8_t) _PyJitIR_RestoreOf(const _PyJitIR *ir, _PyJitRef v);

/* An unboxed rep (jit.md 4.6): the action that restores its value's word, the
 * row that makes that word of the value (box), the row that reads the value
 * from the word (unbox, which a rule of rules.rop undoes box by), and the kind of word
 * that unbox requires */
typedef struct {
    uint8_t rep;            // _PyJitRep
    uint8_t restore;        // _PyJitRestore
    uint16_t box, unbox;    // _PyJitOpId
    uint8_t kind;           // _PyJitKind
} _PyJitRepInfo;

/* rep's row of the table, or NULL for a rep a home holds as a word or not at
 * all */
PyAPI_FUNC(const _PyJitRepInfo *) _PyJitIR_RepInfo(uint8_t rep);

/* The row of the unboxed rep whose word is of kind (_PyJitKind), or NULL */
PyAPI_FUNC(const _PyJitRepInfo *) _PyJitIR_RepOfKind(int kind);

/* The unboxed value that word w holds when its op is a producer that an
 * a rule of rules.rop gives the unbox directly (val.FromIntScaled,
 * val.FloatWord's hit, val.DoubleWord, val.TagIndex), else _PyJIT_NO_REF */
PyAPI_FUNC(_PyJitRef) _PyJitIR_Unboxed(const _PyJitIR *ir, _PyJitRef w);

/* Make snapshot snap (just appended) a continuation: kind CONT with cont
 * and its nvalues values; -1 with ir->error set on failure */
PyAPI_FUNC(int) _PyJitIR_Continue(_PyJitIR *ir, uint16_t snap, const _PyTraceCont *cont,
                                    const _PyTraceContValue *values, uint32_t nvalues);

/* Record a guard that cond is want, removed before the next instruction;
 * -1 with ir->error set on failure */
PyAPI_FUNC(int) _PyJitIR_Elide(_PyJitIR *ir, _PyJitRef cond, int want);

/* Record that instruction at, a row, depends on Bool by having truth want
 * (its witness); -1 with ir->error set on failure */
PyAPI_FUNC(int) _PyJitIR_Depend(_PyJitIR *ir, uint32_t at, _PyJitRef by, int want);

/* The case that an instruction follows: of an op with cases, its `ncase`;
 * else 0.  For code that reads every op alike (an op's view names it). */
static inline int64_t
_PyJitIR_Case(const _PyJitIns *ins)
{
    return _PyJit_Ops[ins->op].ncases > 1 ? ins->imm : 0;
}

/* ---- Table-driven op and rep queries ---- */

static inline int
_PyJitRep_IsInt(uint8_t r)
{
    return r == _PyJIT_REP_I64 || r == _PyJIT_REP_SIZE || r == _PyJIT_REP_BOOL;
}

static inline int
_PyJitRep_Accepts(uint8_t want, uint8_t have)
{
    return want == _PyJIT_REP_ANY || want == have ||
           (_PyJitRep_IsInt(want) && _PyJitRep_IsInt(have));
}

static inline int
_PyJitOp_IsLoad(uint16_t op)
{
    return _PyJit_Ops[op].mem_role == _PyJIT_MEM_LOAD;
}

static inline int
_PyJitOp_IsStore(uint16_t op)
{
    return _PyJit_Ops[op].mem_role >= _PyJIT_MEM_STORE;
}

static inline int
_PyJitOp_IsMem(uint16_t op)
{
    return _PyJit_Ops[op].mem_role != _PyJIT_MEM_NONE;
}

static inline int _PyJitOp_IsFieldOp(uint16_t op) { return _PyJit_Ops[op].mem_kind == _PyJIT_MEMKIND_FIELD; }
static inline int _PyJitOp_IsFrameSlotLoad(uint16_t op) { return op == _PyJIT_OP_frame_LoadSlot; }
static inline int _PyJitOp_IsFrameSlotWrite(uint16_t op) { return op == _PyJIT_OP_frame_WriteSlot; }
static inline int _PyJitOp_IsFrameSlotOp(uint16_t op) { return op == _PyJIT_OP_frame_LoadSlot || op == _PyJIT_OP_frame_WriteSlot; }
static inline int _PyJitOp_IsInit(uint16_t op) { return _PyJit_Ops[op].mem_role == _PyJIT_MEM_INIT; }

PyAPI_FUNC(uint16_t) _PyJitOp_FieldLoadOp(uint16_t field);
PyAPI_FUNC(uint16_t) _PyJitOp_FieldStoreOp(uint16_t field);
PyAPI_FUNC(uint16_t) _PyJitOp_FieldInitOp(uint16_t field);

static inline int
_PyJitOp_IsRawMem(uint16_t op)
{
    return _PyJit_Ops[op].mem_kind == _PyJIT_MEMKIND_RAW;
}

static inline int
_PyJitOp_IsTplSlot(uint16_t op)
{
    return _PyJit_Ops[op].mem_kind == _PyJIT_MEMKIND_TPL;
}

static inline int
_PyJitOp_IsHeapLoad(uint16_t op)
{
    return _PyJitOp_IsLoad(op) && !_PyJitOp_IsTplSlot(op);
}

static inline int
_PyJitOp_IsHeapStore(uint16_t op)
{
    return _PyJitOp_IsStore(op) && !_PyJitOp_IsTplSlot(op);
}

static inline uint8_t
_PyJitOp_MemWidth(uint16_t op)
{
    return _PyJit_Ops[op].mem_width;
}

static inline int
_PyJitOp_IsRc(uint16_t op)
{
    return (_PyJit_Ops[op].aspects & _PyJIT_ASPECT_RC) != 0;
}

/* Named op-reentry traits (MLIR MemoryEffectsOpInterface style).
 * _PyJitOp_MayRunPython includes _PyJIT_REENTRY_DRAINS because draining the
 * finalizer queue runs arbitrary Python __del__ code. Use
 * _PyJitOp_EntersPythonDirectly only when distinguishing direct Python entry
 * (e.g. _PyTRACE_FLUSH_ALL before a call) from deferred finalizer drains. */
static inline int _PyJitOp_MayRunPython(const _PyJitOpInfo *info) { return info->reentry >= _PyJIT_REENTRY_DRAINS; }
static inline int _PyJitOp_EntersPythonDirectly(const _PyJitOpInfo *info) { return info->reentry == _PyJIT_REENTRY_PYTHON; }
static inline int _PyJitOp_MayTouchFrame(const _PyJitOpInfo *info) { return info->reentry >= _PyJIT_REENTRY_FRAME; }
static inline int _PyJitOp_ReadsFrameWindow(const _PyJitOpInfo *info) { return info->reentry == _PyJIT_REENTRY_FRAME; }
static inline int _PyJitOp_IsPureNoReentry(const _PyJitOpInfo *info) { return info->reentry == _PyJIT_REENTRY_NONE; }

/* Whether op can release an object, run Python/GC, or switch/retire a frame
 * (invalidating borrowed references whose keeper is not pinned across it). */
static inline int
_PyJitOp_MayRelease(uint16_t op)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    return op == _PyJIT_OP_own_Close || info->dead_frame != 0 ||
           _PyJitOp_MayRunPython(info) ||
           (info->effects & (_PyJIT_EFFECT_releases | _PyJIT_EFFECT_runs_python |
                             _PyJIT_EFFECT_allocates | _PyJIT_EFFECT_polls |
                             _PyJIT_EFFECT_switches_frame)) != 0;
}

static inline uint8_t
_PyJitOp_CallHomesProtocol(uint16_t op) { return _PyJit_Ops[op].call_homes; }

/* True when op transfers caller argument ownership into a callee frame. */
static inline int
_PyJitOp_TransfersCallHomes(uint16_t op) { return ((1u << _PyJit_Ops[op].call_homes) & ((1u << JIT_HOMES_TRANSFER) | (1u << JIT_HOMES_PUSH_INIT) | (1u << JIT_HOMES_TRANSFER_INIT))) != 0; }

/* True when op borrows caller homes on success and retires temps on error. */
static inline int
_PyJitOp_RetiresCallHomesOnError(uint16_t op) { return _PyJit_Ops[op].call_homes == JIT_HOMES_BORROW_RETIRE_ERROR; }

/* True when op replaces the callable home with the allocated instance. */
static inline int
_PyJitOp_ReplacesCallableHome(uint16_t op) { return _PyJit_Ops[op].call_homes == JIT_HOMES_PUSH_INIT || _PyJit_Ops[op].call_homes == JIT_HOMES_TRANSFER_INIT; }

static inline int
_PyJitOp_IsBlockPrelude(uint16_t op)
{
    return op == _PyJIT_OP_core_Const || op == _PyJIT_OP_core_Frame ||
           op == _PyJIT_OP_core_Thread;
}

static inline int
_PyJitOp_IsGuard(uint16_t op)
{
    return (_PyJit_Ops[op].aspects & _PyJIT_ASPECT_GUARD) != 0;
}

static inline int
_PyJitOp_NeedsSnap(uint16_t op)
{
    return (_PyJit_Ops[op].aspects & _PyJIT_ASPECT_NEEDS_SNAP) != 0;
}

static inline uint8_t
_PyJitOp_ImmKind(uint16_t op)
{
    return _PyJit_Ops[op].imm_kind;
}

static inline uint8_t
_PyJitOp_Namespace(uint16_t op)
{
    return _PyJit_Ops[op].ns;
}

/* True when op carries any semantic immediate (`imm_kind != _PyJIT_OP_IMM_NONE`). */
static inline int
_PyJitOp_HasAnyImm(uint16_t op)
{
    return (_PyJit_Ops[op].aspects & _PyJIT_ASPECT_HAS_IMM) != 0;
}

/* True when op's immediate is always printed in IR dumps (even when 0).
 * Excludes optional-default-zero flag/window immediates (CLOSE_FLAGS,
 * PHI_FLAGS, FLUSH_WINDOW). */
static inline int
_PyJitOp_HasImm(uint16_t op)
{
    uint8_t k = _PyJit_Ops[op].imm_kind;
    return k != _PyJIT_OP_IMM_NONE && k != _PyJIT_OP_IMM_CLOSE_FLAGS &&
           k != _PyJIT_OP_IMM_PHI_FLAGS && k != _PyJIT_OP_IMM_FLUSH_WINDOW;
}

static inline int
_PyJitOp_HasConcreteRep(uint16_t op)
{
    return (_PyJit_Ops[op].aspects & _PyJIT_ASPECT_CONCRETE_REP) != 0;
}

static inline int
_PyJitOp_IsConst(uint16_t op)
{
    return op == _PyJIT_OP_core_Const;
}

static inline int
_PyJitOp_IsDceRoot(uint16_t op)
{
    return (_PyJit_Ops[op].aspects & _PyJIT_ASPECT_DCE_ROOT) != 0;
}

static inline int
_PyJitOp_IsPinned(uint16_t op)
{
    return (_PyJit_Ops[op].aspects & _PyJIT_ASPECT_PINNED) != 0;
}

static inline int
_PyJitOp_IsMethodOnly(uint16_t op)
{
    return (_PyJit_Ops[op].aspects & _PyJIT_ASPECT_METHOD_ONLY) != 0;
}

static inline int
_PyJitOp_IsMethodForbidden(uint16_t op)
{
    return (_PyJit_Ops[op].aspects & _PyJIT_ASPECT_METHOD_FORBIDDEN) != 0;
}

static inline int
_PyJitOp_IsKernelForbidden(uint16_t op)
{
    return (_PyJit_Ops[op].aspects & _PyJIT_ASPECT_KERNEL_FORBIDDEN) != 0;
}

static inline int
_PyJitOp_IsLinkWriter(uint16_t op)
{
    return (_PyJit_Ops[op].aspects & _PyJIT_ASPECT_LINK_WRITER) != 0;
}

static inline int
_PyJitOp_IsCommutative(uint16_t op)
{
    return (_PyJit_Ops[op].aspects & _PyJIT_ASPECT_COMMUTATIVE) != 0;
}

static inline const _PyJitOpLegality *
_PyJitOp_Legality(uint16_t op)
{
    return &_PyJit_OpLegality[op];
}

static inline int
_PyJitOp_IsLegal(uint16_t op, uint8_t mode, uint8_t stage)
{
    return op < _PyJIT_OP_COUNT &&
           (_PyJit_OpLegality[op].allowed_modes & mode) != 0 &&
           (_PyJit_OpLegality[op].allowed_stages & stage) != 0;
}

static inline int
_PyJitOp_InBitset(const uint64_t *bits, uint16_t op)
{
    return op < _PyJIT_OP_COUNT &&
           (bits[op / 64u] & (UINT64_C(1) << (op % 64u))) != 0;
}

static inline int
_PyJitOp_IsLowerable(uint16_t op)
{
    return _PyJitOp_InBitset(_PyJit_LegalOps_Lowerable, op);
}

/* Scalar fields marked `init` in layouts.rop are immutable after object
 * publication, so wholesale runs_python calls (which conservatively set all
 * write bits) cannot mutate them on any already-live object. */
static inline int
_PyJitOp_SkipsInitField(const _PyJitOpInfo *info, uint16_t field)
{
    return info->writes_through == 0 && (info->effects & _PyJIT_EFFECT_runs_python) != 0 &&
           _PyJit_Fields[field].is_init && _PyJit_Fields[field].shape == _PyJIT_SHAPE_SCALAR;
}

static inline int
_PyJitOp_WritesField(uint16_t op, uint16_t field)
{
    return (_PyJit_Ops[op].writes[field / 64] & (UINT64_C(1) << (field % 64))) != 0;
}

static inline int
_PyJitOp_IsInlineCases(uint16_t op)
{
    if ((_PyJit_Ops[op].aspects & _PyJIT_ASPECT_INLINE_CASES) == 0) {
        return 0;
    }
#ifndef Py_SHAPES
    if (op == _PyJIT_OP_fb_PolyShape) {
        return 0;
    }
#endif
    return 1;
}

/* The operands of an instruction, in order, whatever its op: for the walker,
 * the rewriter, compaction, dumps and the out-of-line call, which treat
 * every op alike.  Code that reads an op's operands takes its view
 * (_PyJitV_<op>_of, generated_jit_views.h) and reads them by name. */
static inline const _PyJitRef *
_PyJitIR_Operands(const _PyJitIR *ir, const _PyJitIns *ins)
{
    return &ir->operands[ins->args];
}

/* Whether instruction k takes the owner of its operand i: own.Close, a
 * spent operand of a row, the value of a store into a field that owns */
PyAPI_FUNC(int) _PyJitIR_Spends(const _PyJitIR *ir, uint32_t k, int i);

/* ---- Shared const-correct instruction use iterator ---- */

/* Canonical read-only iterator over every SSA reference an instruction
 * directly uses: args[0..nargs-1] followed by ins->keeper whenever
 * ins->keeper != _PyJIT_NO_REF. Shared across Method and Trace passes so no
 * instruction-use walk can accidentally omit ins->keeper. Callers that also
 * need snapshot/continuation references or mutable u.at pointers use
 * _PyTraceUses below. */
typedef enum {
    _PyJIT_USE_ARG    = 0,
    _PyJIT_USE_KEEPER = 1,
} JitUseKind;

typedef struct {
    _PyJitRef value;
    uint8_t   kind;      // JitUseKind
    uint8_t   arg_index; // operand index for _PyJIT_USE_ARG, 0 for _PyJIT_USE_KEEPER
} JitUse;

typedef struct {
    const _PyJitRef *args;
    _PyJitRef        keeper;
    uint8_t          nargs;
    uint8_t          index;
    uint8_t          keeper_done;
} JitUseIter;

static inline void
_PyJitUseIter_Init(JitUseIter *it, const _PyJitIR *ir, uint32_t k)
{
    assert(ir != NULL && k < ir->nins);
    const _PyJitIns *ins = &ir->ins[k];
    *it = (JitUseIter){
        &ir->operands[ins->args], ins->keeper, ins->nargs, 0,
        (uint8_t)(ins->keeper == _PyJIT_NO_REF),
    };
}

static inline int
_PyJitUseIter_Next(JitUseIter *it, JitUse *out)
{
    if (it->index < it->nargs) {
        uint8_t i = it->index++;
        *out = (JitUse){it->args[i], _PyJIT_USE_ARG, i};
        return 1;
    }
    if (!it->keeper_done) {
        it->keeper_done = 1;
        *out = (JitUse){it->keeper, _PyJIT_USE_KEEPER, 0};
        return 1;
    }
    return 0;
}

/* ---- The walker ---- */

/* What the framework's primitives have done, which each pass's work and the
 * scaling test count as differences (InternalDocs/trace_passes.md): steps,
 * the instructions passes stepped over; visits, the uses the walker gave;
 * queries, analysis queries and the index entries they looked at; edits,
 * the rewriter's edits and the emitter's instructions */
typedef struct {
    uint64_t steps, visits, queries, edits;
} _PyTraceWork;

PyAPI_DATA(_PyTraceWork) _PyTrace_Work;

static inline uint64_t
_PyTraceWork_Total(void)
{
    return _PyTrace_Work.steps + _PyTrace_Work.visits + _PyTrace_Work.queries +
           _PyTrace_Work.edits;
}

/* A use of a value: what holds it, and for what */
typedef enum {
    _PyTRACE_USE_ARG,       // operand index (a phi's operand 1: its backedge value)
    _PyTRACE_USE_KEEPER,    // what keeps a borrow alive
    _PyTRACE_USE_FRAME,     // snapshot frame index: the frame's pointer
    _PyTRACE_USE_HOME,      // snapshot home index, dirty: the exit stores it
    _PyTRACE_USE_COMMITTED, // snapshot home index, committed: the frame's slot holds it
    _PyTRACE_USE_RELEASE,   // snapshot release index: an owner the exit closes
    _PyTRACE_USE_PAYLOAD,   // a continuation's case payload
    _PyTRACE_USE_CAPTURE,   // continuation value index
    _PyTRACE_USE_OUT,       // a continuation's out slot (its address)
} _PyTraceUseRole;

typedef struct {
    _PyJitRef value;
    uint8_t role;           // _PyTraceUseRole
    uint8_t takes;          // an operand whose owner the instruction takes (a
                            // spent operand, a phi's operand)
    uint32_t index;
    _PyJitRef *at;        // where the trace stores the reference
} _PyTraceUse;

/* The uses an instruction makes */
enum {
    _PyTRACE_USES_OPERANDS = 1 << 0,    // its operands and keeper
    _PyTRACE_USES_SNAPSHOT = 1 << 1,    // its snapshot's references
    _PyTRACE_USES_ALL = 3,
};

/* The one enumeration of every value an instruction holds, which every
 * consumer walks (naming, refcount pairing, dead code, compaction,
 * allocation, use counts, and IR/ownership verification): its operands, its keeper,
 * then its snapshot's frame pointers, homes, releases, and a continuation's
 * payload and captures, in that order.  An absent payload is skipped.

       _PyTraceUses it;
       _PyTraceUse u;
       _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_ALL);
       while (_PyTraceUses_Next(&it, &u)) { ... }

   _PyTraceUses_Snap() walks one snapshot (a shared one is remapped once).
   u.at points into the trace's arrays: a pass that owns a trace may store
   through it; an append to the trace moves it. */
typedef struct {
    const _PyJitIR *ir;
    uint32_t k;             // the instruction, or UINT32_MAX for a snapshot
    const _PyJitSnap *snap;
    uint8_t stage;
    uint32_t i;
} _PyTraceUses;

enum {
    _PyTRACE_USES_STAGE_ARGS,
    _PyTRACE_USES_STAGE_KEEPER,
    _PyTRACE_USES_STAGE_FRAMES,
    _PyTRACE_USES_STAGE_HOMES,
    _PyTRACE_USES_STAGE_RELEASES,
    _PyTRACE_USES_STAGE_PAYLOAD,
    _PyTRACE_USES_STAGE_OUT,
    _PyTRACE_USES_STAGE_CAPTURES,
    _PyTRACE_USES_STAGE_DONE,
};

static inline void
_PyTraceUses_Ins(_PyTraceUses *it, const _PyJitIR *ir, uint32_t k, unsigned roles)
{
    const _PyJitIns *ins = &ir->ins[k];
    *it = (_PyTraceUses){
        ir, k,
        (roles & _PyTRACE_USES_SNAPSHOT) && ins->snap != _PyJIT_NO_SNAP
            ? &ir->snaps[ins->snap] : NULL,
        (uint8_t)((roles & _PyTRACE_USES_OPERANDS) ? _PyTRACE_USES_STAGE_ARGS
                                                   : _PyTRACE_USES_STAGE_FRAMES),
        0,
    };
}

static inline void
_PyTraceUses_Snap(_PyTraceUses *it, const _PyJitIR *ir, uint16_t snap)
{
    *it = (_PyTraceUses){ir, UINT32_MAX, &ir->snaps[snap], _PyTRACE_USES_STAGE_FRAMES, 0};
}

static inline int
_PyTraceUses_Yield(_PyTraceUse *u, _PyJitRef *at, uint8_t role, uint32_t index, int takes)
{
    *u = (_PyTraceUse){*at, role, (uint8_t)takes, index, at};
    _PyTrace_Work.visits++;
    return 1;
}

static inline int
_PyTraceUses_Next(_PyTraceUses *it, _PyTraceUse *u)
{
    /* The trace's owner may store through u->at */
    _PyJitIR *ir = (_PyJitIR *)it->ir;
    const _PyJitSnap *s = it->snap;
    for (;;) {
        switch (it->stage) {
            case _PyTRACE_USES_STAGE_ARGS: {
                _PyJitIns *ins = &ir->ins[it->k];
                if (it->i < ins->nargs) {
                    uint32_t i = it->i++;
                    return _PyTraceUses_Yield(
                        u, &ir->operands[ins->args + i], _PyTRACE_USE_ARG, i,
                        ins->op == _PyJIT_OP_core_Phi || _PyJitIR_Spends(ir, it->k, (int)i));
                }
                it->stage = _PyTRACE_USES_STAGE_KEEPER;
                continue;
            }
            case _PyTRACE_USES_STAGE_KEEPER: {
                _PyJitIns *ins = &ir->ins[it->k];
                it->stage = _PyTRACE_USES_STAGE_FRAMES;
                it->i = 0;
                if (ins->keeper != _PyJIT_NO_REF) {
                    return _PyTraceUses_Yield(u, &ins->keeper, _PyTRACE_USE_KEEPER, 0, 0);
                }
                continue;
            }
            case _PyTRACE_USES_STAGE_FRAMES:
                if (s == NULL) {
                    it->stage = _PyTRACE_USES_STAGE_DONE;
                    return 0;
                }
                while (it->i < s->nframes) {
                    uint32_t i = it->i++;
                    /* A virtual frame has no pointer */
                    if (ir->frames[s->frames + i].frame != _PyJIT_NO_REF) {
                        return _PyTraceUses_Yield(u, &ir->frames[s->frames + i].frame,
                                                  _PyTRACE_USE_FRAME, i, 0);
                    }
                }
                it->stage = _PyTRACE_USES_STAGE_HOMES;
                it->i = 0;
                continue;
            case _PyTRACE_USES_STAGE_HOMES:
                if (it->i < s->nhomes) {
                    _PyJitHome *h = &ir->homes[s->homes + it->i];
                    return _PyTraceUses_Yield(
                        u, &h->value, h->restore == _PyJIT_RESTORE_KEEP
                                      ? _PyTRACE_USE_COMMITTED : _PyTRACE_USE_HOME,
                        it->i++, 0);
                }
                it->stage = _PyTRACE_USES_STAGE_RELEASES;
                it->i = 0;
                continue;
            case _PyTRACE_USES_STAGE_RELEASES:
                if (it->i < s->nreleases) {
                    uint32_t i = it->i++;
                    return _PyTraceUses_Yield(u, &ir->releases[s->releases + i],
                                              _PyTRACE_USE_RELEASE, i, 0);
                }
                it->stage = s->kind == _PyJIT_SNAP_CONT ? _PyTRACE_USES_STAGE_PAYLOAD
                                                          : _PyTRACE_USES_STAGE_DONE;
                it->i = 0;
                continue;
            case _PyTRACE_USES_STAGE_PAYLOAD: {
                _PyTraceCont *c = &ir->conts[s->cont];
                it->stage = _PyTRACE_USES_STAGE_OUT;
                if (c->payload != _PyJIT_NO_REF) {
                    return _PyTraceUses_Yield(u, &c->payload, _PyTRACE_USE_PAYLOAD, 0, 0);
                }
                continue;
            }
            case _PyTRACE_USES_STAGE_OUT: {
                _PyTraceCont *c = &ir->conts[s->cont];
                it->stage = _PyTRACE_USES_STAGE_CAPTURES;
                if (c->out != _PyJIT_NO_REF) {
                    return _PyTraceUses_Yield(u, &c->out, _PyTRACE_USE_OUT, 0, 0);
                }
                continue;
            }
            case _PyTRACE_USES_STAGE_CAPTURES: {
                _PyTraceCont *c = &ir->conts[s->cont];
                if (it->i < c->nvalues) {
                    uint32_t i = it->i++;
                    return _PyTraceUses_Yield(u, &ir->cont_values[c->values + i].value,
                                              _PyTRACE_USE_CAPTURE, i, 0);
                }
                it->stage = _PyTRACE_USES_STAGE_DONE;
                return 0;
            }
            default:
                return 0;
        }
    }
}

/* ---- Fields, for the optimizer and the verifier ---- */

/* The memory a field op reaches: field of object obj, element index (a
 * value) or at (a constant; -1 the member itself) */
typedef struct {
    uint16_t field;
    _PyJitRef obj;
    _PyJitRef index;      // _PyJIT_NO_REF: the constant at
    int64_t at;
} _PyTraceAccess;

/* Unified heap memory-access descriptor normalizing both typed field ops
 * (obj.{Load,Store,Init}Field) and raw memory ops (mem.{Load,Store}{8,16,32,64}). */
typedef struct {
    uint8_t role;           // _PyJitMemRole (LOAD, STORE, INIT)
    uint8_t kind;           // _PyJitMemKind (FIELD, RAW)
    uint8_t width;          // bytes: 1/2/4/8, or 0 for inline member address
    uint8_t is_signed;      // narrow load sign-extends
    uint8_t owned;          // LOAD: ins->own == OWNED; STORE/INIT: spends value owner
    uint16_t field;         // FIELD: _PyJitFieldId; RAW: _PyJIT_FIELD_COUNT
    _PyJitRef base;       // object or base pointer operand
    _PyJitRef index;      // variable element index, or _PyJIT_NO_REF
    _PyJitRef value;      // stored value operand, or _PyJIT_NO_REF for LOAD
    _PyJitRef keeper;     // ins->keeper, or _PyJIT_NO_REF
    int64_t offset;         // byte offset from base (0 for indexed POINTED)
} _PyJitMemAccess;

PyAPI_FUNC(int) _PyJitIR_MemAccess(const _PyJitIR *ir, _PyJitRef k,
                                   _PyJitMemAccess *out);

/* The access of field op k (obj.LoadField, obj.StoreField, obj.InitField) */
PyAPI_FUNC(_PyTraceAccess) _PyJitIR_Access(const _PyJitIR *ir, uint32_t k);

#ifndef NDEBUG
/* Derive canonical result ownership for shared _PyJitEmitSink.emit_op adapters
 * from the op table's mem_role and ensures metadata (assert builds only). */
PyAPI_FUNC(uint8_t) _PyJitOp_SinkOwn(uint16_t op, uint8_t rep,
                                     const _PyJitIR *ir,
                                     const _PyJitRef *args, int nargs,
                                     _PyJitRef *out_keeper);
#endif

/* The value that field op k (obj.StoreField, obj.InitField) stores */
PyAPI_FUNC(_PyJitRef) _PyJitIR_StoredValue(const _PyJitIR *ir, uint32_t k);

/* Whether two accesses of a field may reach the same memory (jit.md 6.8,
 * memory/alias analysis): the same object at equal or unknown indices, or different
 * objects unless one is a new object (an op whose table entry is fresh)
 * and the other was defined before it */
PyAPI_FUNC(int) _PyJitIR_MayAlias(const _PyJitIR *ir, const _PyTraceAccess *a,
                                    const _PyTraceAccess *b);

/* Instruction-sensitive effect flags refining static _PyJit_Ops /
 * _PyJit_OpEffectAspects descriptors per instruction (e.g. own.Close
 * SAFE_DEALLOC/NODRAIN flags, raw-memory frame offsets, and new_frame bases). */
typedef enum {
    _PyJIT_IEFF_NONE             = 0,
    _PyJIT_IEFF_READS_FRAME      = 1u << 0,
    _PyJIT_IEFF_WRITES_FRAME     = 1u << 1,
    _PyJIT_IEFF_WRITES_NON_FRAME = 1u << 2,
    _PyJIT_IEFF_WRITES_RAW       = 1u << 3,
    _PyJIT_IEFF_RUNS_PYTHON      = 1u << 4,
    _PyJIT_IEFF_RAISES           = 1u << 5,
    _PyJIT_IEFF_ALLOCATES        = 1u << 6,
} _PyJitInsnEffectFlags;

typedef struct {
    uint16_t flags;          /* _PyJitInsnEffectFlags bitmask */
    uint8_t  may_dealloc;    /* may invoke C tp_dealloc (refines own.Close) */
    uint8_t  may_drain;      /* may drain finalizer queue (refines own.Close) */
    uint8_t  may_exit;       /* ins->snap != _PyJIT_NO_SNAP */
    uint8_t  observes_frame; /* may_exit || (_PyJIT_IEFF_READS_FRAME) */
} _PyJitInsnEffects;

/* Provenance class for raw memory accesses (mem.{Load,Store}{8,16,32,64}). */
typedef enum {
    _PyJIT_RAWMEM_UNKNOWN       = 0,
    _PyJIT_RAWMEM_IMMUTABLE     = 1, /* MemoryView.{format,shape,strides}, array.ob_descr */
    _PyJIT_RAWMEM_CONTAINER_HDR = 2, /* arrayobject.{ob_size,ob_item} */
    _PyJIT_RAWMEM_DATA_BUF      = 3, /* MemoryView.buf, ByteArray.start, array.ob_item data */
} _PyJitRawMemClass;

/* Compute instruction-sensitive effects for `ins` (optional `ir` enables
 * pointer-provenance and base-frame non-aliasing refinement). */
PyAPI_FUNC(_PyJitInsnEffects) _PyJitIR_InsEffects(const _PyJitIR *ir,
                                                  const _PyJitIns *ins);
PyAPI_FUNC(int) _PyJitIR_InsMayReadFrame(const _PyJitIR *ir,
                                         const _PyJitIns *ins);
PyAPI_FUNC(int) _PyJitIR_InsMayObserveFrame(const _PyJitIR *ir,
                                            const _PyJitIns *ins);
PyAPI_FUNC(int) _PyJitIR_InsMayWriteFrame(const _PyJitIR *ir,
                                          const _PyJitIns *ins);
PyAPI_FUNC(uint8_t) _PyJitIR_InsHeapWrites(const _PyJitIR *ir,
                                           const _PyJitIns *ins);
PyAPI_FUNC(int) _PyJitIR_IsCurFrameSlotLoad(const _PyJitIR *ir,
                                            const _PyJitIns *ins,
                                            int *out_slot);
PyAPI_FUNC(int) _PyJitIR_IsCurFrameSlotStore(const _PyJitIR *ir,
                                             const _PyJitIns *ins,
                                             int *out_slot);
PyAPI_FUNC(int) _PyJitIR_InsWritesNonFrame(const _PyJitIns *ins);
PyAPI_FUNC(int) _PyJitIR_InsWritesRaw(const _PyJitIR *ir,
                                      const _PyJitIns *ins);
PyAPI_FUNC(int) _PyJitIR_IsFreshRoot(const _PyJitIR *ir, _PyJitRef p);
PyAPI_FUNC(int) _PyJitIR_RawStoreMayTouchFrameSlots(const _PyJitIR *ir,
                                                    const _PyJitIns *ins);

/* True if SSA pointer `r` may alias the current frame's Frame.slots[] array. */
PyAPI_FUNC(int) _PyJitIR_PtrMayAliasFrameSlots(const _PyJitIR *ir, _PyJitRef r);

/* Classify raw memory access `ma` at instruction `ins_k` by pointer provenance. */
PyAPI_FUNC(int) _PyJitIR_ClassifyRawAccess(const _PyJitIR *ir,
                                           const _PyJitMemAccess *ma,
                                           uint32_t ins_k);

/* Container item-array fields that raw memory operations may alias
 * (List.items, Tuple.items, InlineValues.values). */
#define _PyJIT_RAW_ALIAS_ITEM_FIELD_COUNT 3
PyAPI_DATA(const uint16_t) _PyJit_RawAliasItemFields[_PyJIT_RAW_ALIAS_ITEM_FIELD_COUNT];

/* Instruction-sensitive overwrite check: returns 1 if instruction `ref` may
 * overwrite the memory location described by `access` (field or raw), else 0. */
PyAPI_FUNC(int) _PyJitIR_InsMayOverwrite(const _PyJitIR *ir, _PyJitRef ref,
                                         const _PyJitMemAccess *access);

/* Whether instruction k may write the memory of access a: a field op's
 * store, or an op whose table entry writes a's field */
PyAPI_FUNC(int) _PyJitIR_MayWrite(const _PyJitIR *ir, uint32_t k,
                                    const _PyTraceAccess *a);

/* Whether instruction k writes any field */
PyAPI_FUNC(int) _PyJitIR_Writes(const _PyJitIR *ir, uint32_t k);

/* Maximum inlined call depth above the root frame (shared by IR verification
 * and trace recording/execution). */
#define _PyJIT_MAX_FRAME_DEPTH 8

/* Object pointer root (through val.AsObject / obj.AddressAt) and fresh-object
 * non-aliasing query, shared by IR alias helpers and trace write indexing. */
PyAPI_FUNC(_PyJitRef) _PyJitIR_ObjectRoot(const _PyJitIR *ir, _PyJitRef p);
PyAPI_FUNC(int) _PyJitIR_RootsMayAlias(const _PyJitIR *ir, _PyJitRef ra,
                                       _PyJitRef rb);

/* Whether word `word` of `code` has an entering call template. */
PyAPI_FUNC(int) _PyJitIR_IsCallWord(PyCodeObject *code, uint32_t word);

/* Dense per-(frame-value, slot) key index shared by structural IR verification
 * (Python/jit/ir/verify.c) and trace-pass verification
 * (Python/jit/trace/passes/verify.c). */
typedef struct {
    uint32_t *base;         // by instruction: its first key, or UINT32_MAX
    uint32_t *size;         // by instruction: its slots
    uint32_t kernel_slots;  // frameless kernel home keys [0, kernel_slots)
    uint32_t total;
} _PyJitFrameKeys;

PyAPI_FUNC(int) _PyJitFrameKeys_Build(_PyJitFrameKeys *fk, const _PyJitIR *ir);
PyAPI_FUNC(int64_t) _PyJitFrameKeys_Key(const _PyJitFrameKeys *fk,
                                        const _PyJitIR *ir, _PyJitRef v,
                                        int64_t slot);
PyAPI_FUNC(int64_t) _PyJitFrameKeys_HomeKey(const _PyJitFrameKeys *fk,
                                            const _PyJitIR *ir,
                                            const _PyJitSnap *s,
                                            const _PyJitHome *home);
PyAPI_FUNC(int64_t) _PyJitFrameKeys_FieldKey(const _PyJitFrameKeys *fk,
                                             const _PyJitIR *ir, uint32_t k);

/* Structural verification flags for _PyJitIR_VerifyBlockStruct() */
enum {
    _PyJIT_VERIFY_LINEAR          = 1u << 0, // whole linear trace (allows trace.Phi backedge)
    _PyJIT_VERIFY_METHOD          = 1u << 1, // method-JIT basic block (no trace-only control ops)
    _PyJIT_VERIFY_KERNEL          = 1u << 2, // frameless kernel form (allows test_only ops)
    _PyJIT_VERIFY_STAGE_EXPANDED  = 1u << 3, // post-expansion stage legality
    _PyJIT_VERIFY_STAGE_OPTIMIZED = 1u << 4, // post-optimization stage legality
    _PyJIT_VERIFY_STAGE_CODEGEN   = 1u << 5, // pre-codegen stage legality
};

/* Verify block-level SSA structure, op/field bounds, arity, operand and
 * declared result reps, keeper bounds, case bounds, required guard snapshots,
 * and mode-specific op restrictions.  Shared by _PyJitIR_Verify() and
 * _PyMethodJit_Verify().  Returns 0, or -1 with a message in msg. */
PyAPI_FUNC(int) _PyJitIR_VerifyBlockStruct(const _PyJitIR *ir, unsigned flags,
                                             char *msg, size_t size);

/* Check the trace's structure against the op table: operand counts and
 * reps, phis right after the loop, snapshots and their values defined
 * before use, borrowed homes with live keepers, no close of a borrow, no
 * call of a row that runs Python or polls, no kernel op in a frame trace
 * and no op that needs a frame in a kernel.
 * Returns 0, or -1 with a message in msg. */
PyAPI_FUNC(int) _PyJitIR_Verify(const _PyJitIR *ir, char *msg, size_t size);

/* The verifier's checks of what the optimizer relies on (jit.md 6.8, pass
 * 7): every owner the trace holds at a snapshot is a home or a release,
 * once, and at the backedge it is carried by a phi; the facts behind each
 * elided guard hold where it was; no interior borrow is used after a write
 * that may reach its field; and the facts the trace relies on are proven
 * from it alone (_PyJitFacts_Verify: each row's required facts, each
 * phi's at the backedge, each claim to own no count, each double a
 * snapshot stores).  Assert builds run them on every trace before
 * and after the passes, and the test hooks always.  Returns 0, or -1 with
 * a message in msg. */
PyAPI_FUNC(int) _PyJitIR_VerifyPasses(const _PyJitIR *ir, char *msg, size_t size);

#ifndef NDEBUG
static inline int
_PyJitIR_VerifyPassesDebug(const _PyJitIR *ir, char *msg, size_t size)
{
    return _PyJitIR_VerifyPasses(ir, msg, size);
}
#else
static inline int
_PyJitIR_VerifyPassesDebug(const _PyJitIR *Py_UNUSED(ir),
                             char *Py_UNUSED(msg), size_t Py_UNUSED(size))
{
    return 0;
}
#endif

/* The sizes the passes change, for dumps and tests */
typedef struct {
    uint32_t instructions, guards, loads, refcounts, snapshots;
} _PyTraceCounts;

PyAPI_FUNC(void) _PyJitIR_Count(const _PyJitIR *ir, _PyTraceCounts *counts);

/* Instruction k as -X trace_dump writes it ("%k = op args [snapshot]"; a
 * phi's kind from facts, the trace's facts or NULL), and every instruction,
 * one per line */
struct _PyJitFacts;
PyAPI_FUNC(int) _PyJitIR_WriteIns(FILE *out, const _PyJitIR *ir,
                                    const struct _PyJitFacts *facts, uint32_t k);
PyAPI_FUNC(int) _PyJitIR_WriteInsEx(FILE *out, const _PyJitIR *ir,
                                      const struct _PyJitFacts *facts, uint32_t k,
                                      int verbose);
PyAPI_FUNC(int) _PyJitIR_Write(FILE *out, const _PyJitIR *ir);
PyAPI_FUNC(int) _PyJitIR_WriteEx(FILE *out, const _PyJitIR *ir, int verbose);

/* The op named name ("val.IntScaled", "leaf.box_i64"), or -1 */
PyAPI_FUNC(int) _PyTrace_OpNamed(const char *name);
/* The field named name ("Frame.slots"), or -1 */
PyAPI_FUNC(int) _PyTrace_FieldNamed(const char *name);

/* Shared metadata for ROP_NUMERIC_NB_* binary operators across
 * Python/jit/trace/reduce.c, Python/jit/method/special_*.c, and
 * Python/jit/method/inline_*.c. */
typedef struct {
    uint16_t int_op;            // inline int51 IR op, or 0 if none
    uint16_t float_op;          // inline double IR op, or 0 if none
    uint16_t float_handler;     // speculative Binary.Float_NB_* / Add.Float arm, or 0
    uint8_t int_guard;          // 0=none, 1=divisor != 0, 2=shift >= 0
    uint8_t int_checked;        // 1 if int_op guards on overflow/domain
    uint8_t float_checked;      // 1 if float_op guards (div by zero)
    uint8_t binary_int_admits;  // 1 if admitted by Binary.Int's rest arm (excludes NB_ADD)
} _PyJitNumericBinop;

extern const _PyJitNumericBinop *_PyJit_NumericBinopInfo(int nb_op);

/* The views and builders of the ops (generated from the op table) */
#include "generated_jit_views.h"

/* Domain-routed field builders: dispatch to the canonical opcode for `field`. */
PyAPI_FUNC(_PyJitNode) _PyJitB_FieldLoad(_PyJitRef obj, _PyJitRef index,
                                         uint16_t field, int64_t at);
PyAPI_FUNC(_PyJitNode) _PyJitB_FieldStore(_PyJitRef obj, _PyJitRef index,
                                          _PyJitRef value, uint16_t field,
                                          int64_t at);
PyAPI_FUNC(_PyJitNode) _PyJitB_FieldInit(_PyJitRef obj, _PyJitRef index,
                                         _PyJitRef value, uint16_t field,
                                         int64_t at);

/* Set the backedge value of phi k, which is known when the loop is done */
static inline void
_PyJitIR_SetPhiBack(_PyJitIR *ir, uint32_t k, _PyJitRef back)
{
    assert(ir->ins[k].op == _PyJIT_OP_core_Phi);
    ir->operands[ir->ins[k].args + 1] = back;
}

/* True when an instance whose ob_type is tp can never have its ob_type
 * changed by __class__ assignment. Mirrors object_set_class_world_stopped()
 * in Objects/typeobject.c: __class__ assignment is rejected whenever oldto
 * has Py_TPFLAGS_IMMUTABLETYPE, except for the PyModule_Type subtype
 * allowlist (e.g. m.__class__ = ModuleSubclass). */
extern bool _PyJitType_HasImmutableClass(const PyTypeObject *tp);

/* True for exact builtin leaf types whose tp_dealloc can never run Python,
 * release the GIL, or mutate arbitrary frame/heap state (safe for
 * JIT_CLOSE_SAFE_DEALLOC). IsMortalLeafType excludes immortal singletons
 * (bool, NoneType) where dealloc never runs. */
extern bool _PyJitType_IsSafeLeafType(const PyTypeObject *tp);
extern bool _PyJitType_IsMortalLeafType(const PyTypeObject *tp);

/* Whether trace.Flush instruction k, whose snapshot is s, stores home. */
static inline int
_PyJitIR_InsFlushStores(const _PyJitIR *ir, uint32_t k,
                        const _PyJitSnap *s, const _PyJitHome *home)
{
    return _PyJitIR_FlushStores(ir, (int)_PyJitV_trace_Flush_of(ir, k).window, s, home);
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_API_IR_H */
