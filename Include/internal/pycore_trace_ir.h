#ifndef Py_INTERNAL_TRACE_IR_H
#define Py_INTERNAL_TRACE_IR_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stdint.h>
#include "pycore_trace_ops.h"       // _PyTraceOpId, _PyTraceFieldId

/* The trace IR (Python/trace_ir.c; pyjit/design/jit.md 4.3, 6.4, 6.5).

   A trace is a sequence of instructions in SSA order: instruction k defines
   the value %k.  Its ops are the body ops and the trace ops of the op table,
   which Tools/cases_generator/rop_trace_ops.py writes from the .rop model
   (Include/internal/pycore_trace_ops.h, Python/generated_trace_ops.c.h).
   Each value has a machine form (its rep), what is known of a word's class
   (its kind, jit.md 4.6) and an ownership state (jit.md 4.7).

   An op with cases (arith.AddChecked, val.FloatWord, a row called out of
   line that has cases) follows one case, imm: its result is that case's
   payload, and every other case leaves through the instruction's snapshot,
   the guard fused into the op (jit.md 6.4).  trace.Loop marks the loop
   header, and the trace.Phi instructions after it name the value each
   carried value has on entry and at the backedge, which follows the last
   instruction.

   A snapshot is the interpreter state an exit restores (jit.md 6.5): the
   word to resume at, the homes the trace has written since its entry, with
   their values, and the owners the trace holds that the interpreter state
   does not, closed after the homes are written.

   The dirty homes: between the trace's write of a home and the exit that
   stores it, the frame's slot still holds the old owner, which the trace
   has already closed (frame.Publish's retire).  Nothing reads a home in
   that window: the collector runs only at polls, Python runs only after a
   trace.Flush, and a deallocator reads no home.  trace.Flush is not lowered
   yet, so the verifier refuses a call of a row that runs Python or polls.

   A value is a 16-bit index: a trace of more than 65,535 instructions
   fails to build (_PyTraceIR_Emit() returns _PyTRACE_NO_REF and sets
   ir->error). */

/* The machine form of a value */
typedef enum {
    _PyTRACE_REP_NONE,
    _PyTRACE_REP_WORD,      // a PyValue word
    _PyTRACE_REP_PTR,       // a pointer: an object, a frame, a field's address
    _PyTRACE_REP_I64,       // an integer
    _PyTRACE_REP_BOOL,      // 0 or 1
    _PyTRACE_REP_SCALED,    // an inline int's value shifted left by Py_INT_SHIFT
    _PyTRACE_REP_SIZE,      // a size or index
    _PyTRACE_REP_F64,       // a double, in an XMM register
    _PyTRACE_REP_ANY,       // (op table only) whatever the operands are
} _PyTraceRep;

/* What is known of a word's class (jit.md 4.6) */
typedef enum {
    _PyTRACE_KIND_ANY,
    _PyTRACE_KIND_INT,      // an inline int
    _PyTRACE_KIND_FLOAT,    // an inline float
    _PyTRACE_KIND_INDEX,    // a tagged index
    _PyTRACE_KIND_OBJECT,   // an object pointer
    _PyTRACE_KIND_IMMORTAL, // an immortal object, or NULL
} _PyTraceKind;

/* The ownership of a word (jit.md 4.7) */
typedef enum {
    _PyTRACE_OWN_NONE,      // not a word
    _PyTRACE_OWN_OWNED,     // the trace holds one count
    _PyTRACE_OWN_BORROWED,  // uncounted; the keeper keeps it alive
    _PyTRACE_OWN_UNCOUNTED, // an inline number, NULL or an immortal
} _PyTraceOwn;

typedef enum {
    _PyTRACE_LOWER_NONE,    // not lowered: a trace that holds it fails to compile
    _PyTRACE_LOWER_MACHINE, // machine code (Python/trace_x64.c)
    _PyTRACE_LOWER_CALL,    // the row's out-of-line copy (_PyTraceOpInfo.call)
} _PyTraceLowering;

/* The effects of rop_catalog.Effect, in its order */
enum {
    _PyTRACE_EFFECT_reads = 1 << 0,
    _PyTRACE_EFFECT_writes = 1 << 1,
    _PyTRACE_EFFECT_allocates = 1 << 2,
    _PyTRACE_EFFECT_raises = 1 << 3,
    _PyTRACE_EFFECT_releases = 1 << 4,
    _PyTRACE_EFFECT_runs_python = 1 << 5,
    _PyTRACE_EFFECT_polls = 1 << 6,
    _PyTRACE_EFFECT_switches_frame = 1 << 7,
};

typedef struct {
    const char *name;       // "val.IntScaled", "leaf.box_i64", "trace.Guard"
    uint8_t lowering;       // _PyTraceLowering
    uint8_t test_only;      // an op of the kernel form, which only tests use
    uint8_t nargs;
    uint8_t ncases;         // 1: one result (rep cases[0]); more: an op with cases
    uint8_t args[_PyTRACE_MAX_ARGS];    // _PyTraceRep of each operand
    uint8_t cases[_PyTRACE_MAX_CASES];  // _PyTraceRep of each case's payload
    uint8_t owned;          // bit i: case i's payload is an owner
    uint16_t effects;
    /* The row's copy, a SysV function of the row's C parameters returning
     * _PyTraceRet: what _PyTRACE_LOWER_CALL calls, and what the log
     * compiler folds and evaluates through */
    const void *call;
    /* The facts of the row's declared test(...), which its true result
     * proves and a log entry's facts decide: each of an operand, EXACT
     * with its type (the log compiler's fold, the optimizer) */
    uint8_t ntests;
    struct {
        uint8_t fact;       // _PyTRACE_FACT_*
        uint8_t arg;        // the operand it is of
        const void *type;   // EXACT: the type object
    } tests[_PyTRACE_MAX_TESTS];
} _PyTraceOpInfo;

/* The result of a row's out-of-line copy: the case it took, by position,
 * and the case's payload word (a double as its bits) */
typedef struct {
    int64_t index;
    uint64_t payload;
} _PyTraceRet;

/* How a field is reached */
typedef enum {
    _PyTRACE_SHAPE_SCALAR,  // a scalar, word or pointer member
    _PyTRACE_SHAPE_INLINE,  // Inline<...>: its address, or element i in place
    _PyTRACE_SHAPE_POINTED, // Ptr<Array<K>>: element i of the array it points to
} _PyTraceFieldShape;

typedef struct {
    const char *name;       // "Frame.slots"
    int32_t offset;         // of the C member in its struct
    uint8_t size;           // bytes of the member, or of an element
    uint8_t shape;          // _PyTraceFieldShape
    uint8_t rep;            // _PyTraceRep of what a load yields
    uint8_t is_signed;      // a narrow load sign-extends
    uint8_t owned;          // a word that owns: a store yields the old owner
} _PyTraceFieldInfo;

PyAPI_DATA(const _PyTraceOpInfo) _PyTrace_Ops[_PyTRACE_OP_COUNT];
PyAPI_DATA(const _PyTraceFieldInfo) _PyTrace_Fields[_PyTRACE_FIELD_COUNT];

typedef uint16_t _PyTraceRef;
#define _PyTRACE_NO_REF ((_PyTraceRef)0xFFFF)
#define _PyTRACE_NO_SNAP ((uint16_t)0xFFFF)
#define _PyTRACE_MAX_INS 0xFFFF

typedef struct {
    uint16_t op;            // _PyTraceOpId
    uint8_t rep;            // _PyTraceRep of the result
    uint8_t kind;           // _PyTraceKind of a word result
    uint8_t own;            // _PyTraceOwn of a word result
    uint8_t nargs;
    uint16_t snap;          // the snapshot of a guard or fused guard, or _PyTRACE_NO_SNAP
    uint32_t args;          // the first operand in _PyTraceIR.operands
    _PyTraceRef keeper;     // _PyTRACE_OWN_BORROWED: what keeps the value alive
    uint16_t field;         // field ops: _PyTraceFieldId
    /* trace.Const: the value (a double as its bits); a field op of an
     * array field without an index operand: the constant index, or -1 for
     * the member itself (an inline field's address, an array's pointer); an
     * op with cases: the case it follows; trace.Arg, trace.Result: the
     * index; obj.AddressAt: the byte offset */
    int64_t imm;
} _PyTraceIns;

/* The interpreter state an exit restores */
typedef enum {
    _PyTRACE_SNAP_BEFORE,   // before word: the word runs again
    _PyTRACE_SNAP_AT,       // at a point: execution goes on at word
    _PyTRACE_SNAP_RAISE,    // at a raise point of word, with the exception set
} _PyTraceSnapKind;

typedef struct {
    uint16_t slot;          // the home's index in the frame's slots
    uint8_t depth;          // the inlined frame (0: the root's, the only one exits write)
    _PyTraceRef value;      // its value: rep, kind and own say how to store it
} _PyTraceHome;

typedef struct {
    uint8_t kind;           // _PyTraceSnapKind
    uint32_t word;          // the word to resume at, or the raising word
    uint32_t raise_entry;   // _PYTRACE_SNAP_RAISE: the error entry (_PyIR_ERROR_ENTRY)
    uint32_t homes;         // the first home in _PyTraceIR.homes
    uint32_t nhomes;
    uint32_t releases;      // the first release in _PyTraceIR.releases
    uint32_t nreleases;
} _PyTraceSnap;

typedef struct _PyTraceIR {
    _PyTraceIns *ins;
    uint32_t nins, ins_cap;
    _PyTraceRef *operands;
    uint32_t noperands, operands_cap;
    _PyTraceSnap *snaps;
    uint32_t nsnaps, snaps_cap;
    _PyTraceHome *homes;
    uint32_t nhomes, homes_cap;
    _PyTraceRef *releases;
    uint32_t nreleases, releases_cap;
    /* Each instruction's location, ir->loc when it was emitted: what the
     * builder makes of it is its own (the log compiler's entry and macro
     * instance, for its dumps); 0 by default */
    uint32_t *locs;
    uint32_t locs_cap, loc;
    /* The frameless form that tests compile: int fn(const uint64_t *in,
     * uint64_t *out), with trace.Arg, trace.Result and trace.Return */
    int kernel;
    /* A build step ran out of memory or past _PyTRACE_MAX_INS */
    int error;
} _PyTraceIR;

PyAPI_FUNC(_PyTraceIR *) _PyTraceIR_New(int kernel);
PyAPI_FUNC(void) _PyTraceIR_Free(_PyTraceIR *ir);

/* Append instruction proto with its nargs operands args (proto->args is
 * ignored).  A rep of NONE takes the op table's result rep, or for an op of
 * any rep its first operand's (an integer for a constant).  Returns the new
 * value, or _PyTRACE_NO_REF with ir->error set. */
PyAPI_FUNC(_PyTraceRef) _PyTraceIR_Emit(_PyTraceIR *ir, const _PyTraceIns *proto,
                                        const _PyTraceRef *args);

/* Append a snapshot; returns its index, or _PyTRACE_NO_SNAP with ir->error
 * set */
PyAPI_FUNC(uint16_t) _PyTraceIR_Snapshot(_PyTraceIR *ir, _PyTraceSnapKind kind,
                                         uint32_t word, uint32_t raise_entry,
                                         const _PyTraceHome *homes, uint32_t nhomes,
                                         const _PyTraceRef *releases, uint32_t nreleases);

static inline const _PyTraceRef *
_PyTraceIR_Args(const _PyTraceIR *ir, const _PyTraceIns *ins)
{
    return &ir->operands[ins->args];
}

/* Check the trace's structure against the op table: operand counts and
 * reps, phis right after the loop, snapshots and their values defined
 * before use, borrowed homes with live keepers, no close of a borrow, no
 * call of a row that runs Python or polls, no kernel op in a frame trace
 * and no op that needs a frame in a kernel.
 * Returns 0, or -1 with a message in msg. */
PyAPI_FUNC(int) _PyTraceIR_Verify(const _PyTraceIR *ir, char *msg, size_t size);

/* The op named name ("val.IntScaled", "leaf.box_i64"), or -1 */
PyAPI_FUNC(int) _PyTrace_OpNamed(const char *name);
/* The field named name ("Frame.slots"), or -1 */
PyAPI_FUNC(int) _PyTrace_FieldNamed(const char *name);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_TRACE_IR_H */
