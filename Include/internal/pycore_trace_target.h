#ifndef Py_INTERNAL_TRACE_TARGET_H
#define Py_INTERNAL_TRACE_TARGET_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_honesty.h"         // Py_HONESTY_SCOPES
#include "pycore_trace.h"           // _PyTraceLoc, _PyCompiledTrace
#include "pycore_trace_facts.h"     // _PyTraceFacts

/* The trace backend's target interface (pyjit/design/
   externs-and-call-backend.md 2).

   The backend is target-neutral code and one target, compiled per build:
   - Python/trace_backend.c: the driver (_PyTrace_Compile), the buffer,
     labels, fixups and unwind rows, the frame's layout, the lowering loop,
     the call sequence, exit sites and their metadata, placement;
   - Python/trace_alloc.c: liveness, the linear scan, parallel moves;
   - Python/trace_x64.c: the target, x86-64: the register file, the ABI
     tables, the encoder, instruction selection, the prologue, exit stubs,
     the exit handler and patching.
   One target is compiled per build, so the interface is plain functions and
   tables. */

#ifdef _PY_JIT_SUPPORTED

/* ---- Register classes, the register file and ABIs ---------------------- */

typedef enum { _PyTRACE_GPR, _PyTRACE_FPR, _PyTRACE_NCLASSES } _PyTraceClass;

#if defined(__x86_64__)
#  define _PyTRACE_TARGET_NGPR 16
#  define _PyTRACE_TARGET_NFPR 16
/* What a call leaves on the stack at the callee's entry: the return
 * address */
#  define _PyTRACE_TARGET_ENTRY_BYTES 8
#else
#  error "the trace backend has no target for this architecture"
#endif

/* One class of registers, numbered by hardware number.  The scan takes the
 * allocatable registers that a C call clobbers first, then the ones it
 * preserves (_PyTraceTarget_CAbi.preserved), each by number; the target's
 * scratch registers are not allocatable. */
typedef struct {
    uint8_t nregs;
    uint32_t allocatable;
    uint32_t scratch;           // the emitter's own: any lowering may write them
    uint8_t cycle;              // the scratch register a parallel move parks
                                // a cycle in
    const uint8_t *dwarf;       // the DWARF column of each register
} _PyTraceRegFile;

/* ---- Operand constraints (externs-and-call-backend.md 4.1) -------------- */

/* How a MACHINE op's lowering reads its operands */
enum {
    _PyTRACE_IN_NONE,       // it reads none, or reads them as a snapshot does
    _PyTRACE_IN_REG,        // a register: a split value's use is in a hold
    _PyTRACE_IN_ANY,        // its register, or its slot read in place
};

enum {
    _PyTRACE_CON_PHIS = 1,  // writes the loop's phis (their registers)
    _PyTRACE_CON_CALL = 2,  // makes a C call in this build: writes what the C
                            // convention does not preserve
    _PyTRACE_CON_LEAVES = 4,    // leaves the trace (its epilogue restores the
                                // registers the entry preserves)
    _PyTRACE_CON_FUSES = 8, // a flag result may fuse into the guard that
                            // follows (test_done)
};

/* What the lowering of a MACHINE op needs of the allocator, declared for
 * every target (lib/machine.rop; _PyTrace_Machine).  A build with assertions
 * checks every lowering against its row: the registers it writes are its
 * result's, the target's scratch registers and the target row's clobbers. */
typedef struct {
    uint8_t in;             // _PyTRACE_IN_*
    uint8_t reuse;          // the result may take operand 0's register when
                            // operand 0's interval ends at the op (an op with
                            // no exit, which writes its result after it has
                            // read its operands)
    uint8_t flags;          // _PyTRACE_CON_*
} _PyTraceMachineRow;

extern const _PyTraceMachineRow _PyTrace_Machine[_PyTRACE_OP_COUNT];

/* A calling convention */
typedef struct {
    uint8_t nargs[_PyTRACE_NCLASSES];
    const uint8_t *args[_PyTRACE_NCLASSES];     // argument registers in order
    const uint8_t *results[_PyTRACE_NCLASSES];  // two per class
    uint32_t preserved[_PyTRACE_NCLASSES];      // callee-saved
    uint8_t stack_align;        // the stack pointer's alignment at a call
} _PyTraceAbi;

/* ---- Call layouts (Python/trace_abi.c) --------------------------------- */

/* Where one part of a call's arguments or result travels: a scalar, an
 * eightbyte of a struct in registers, or a struct's words in the outgoing
 * area */
typedef struct {
    _PyTraceLoc at;         // a register, or _PyTRACE_LOC_ARG: the outgoing
                            // slot at [sp + 8 * at.spill]; a result in
                            // memory: none, word `word` of the result
    uint8_t cls;            // a register's class
    uint8_t width;
    uint8_t is_signed;
    uint8_t arg;            // the signature's argument it is of
    uint8_t word;           // its first eightbyte in that argument (a result
                            // part: its index)
    uint8_t words;          // its eightbytes: 1, or a struct's in the
                            // outgoing area
} _PyTraceCPart;

/* An argument is at most two parts */
#define _PyTRACE_MAX_C_PARTS (2 * _PyTRACE_MAX_C_ARGS)

typedef struct {
    uint8_t nparts;
    _PyTraceCPart args[_PyTRACE_MAX_C_PARTS];   // in argument order
    uint8_t nresult;
    _PyTraceCPart result[3];
    uint8_t result_in_memory;   // through a pointer, the first integer argument
    uint16_t nslots;            // the outgoing slots the arguments take
    uint16_t stack_bytes;       // nslots' bytes, rounded to the alignment
} _PyTraceCallLayout;

/* The layout of a call of signature sig in convention abi; -1 if abi cannot
 * pass it */
PyAPI_FUNC(int) _PyTraceAbi_Classify(const _PyTraceAbi *abi, const _PyTraceCSig *sig,
                                     _PyTraceCallLayout *out);

/* The registers of a trace at an exit, which its handler saves, and what
 * _PyTrace_Exit() hands back to the handler */
struct _PyTraceExitState {
    uint64_t gpr[_PyTRACE_TARGET_NGPR];     // by hardware number
    uint64_t fpr[_PyTRACE_TARGET_NFPR];     // the low halves
    uint64_t *spills;       // the trace's spill slots
    _PyInterpreterFrame *out_frame;
    _PyInstr *out_next;
    uint64_t out_word;
};

/* ---- The neutral half of code generation (Python/trace_backend.c) ------ */

/* A field of the code that holds the distance to a label or an absolute
 * target, resolved at placement (_PyTraceTarget_Patch) */
typedef struct {
    uint32_t at;
    int32_t label;          // >= 0: a label; else the absolute target
    uintptr_t target;
} _PyTraceFixup;

/* A row of the unwind frame, at a code offset */
typedef struct {
    uint32_t at;
    uint8_t op;             // _PyTRACE_CFI_*
    uint8_t cls;            // a SAVED row: the register's class and number,
    uint8_t reg;            // which write_frame() maps to its DWARF column
    uint32_t value;
} _PyTraceCfiRow;

enum {
    _PyTRACE_CFI_OFFSET_CFA,    // the CFA is the stack pointer + value
    _PyTRACE_CFI_SAVED,         // reg is saved at CFA - 8 * value
    _PyTRACE_CFI_REMEMBER,
    _PyTRACE_CFI_RESTORE,
    _PyTRACE_CFI_DEF_CFA,       // the CFA is reg + value
};

/* Deferred cold code: own.Close's zero path */
typedef struct {
    int label;              // the cold code
    int back;               // where it goes back to
    uint8_t reg;            // the object
    int exit;               // the exit taken when the finalizer queue has entries
    uint8_t nodrain;        // own.Close with _PyTRACE_CLOSE_NODRAIN (method JIT)
} _PyTraceColdClose;

/* An exit: one per guard, fused guard, close and trace.Exit, with the
 * instruction that takes it */
typedef struct {
    int label;
    uint16_t snap;
    uint8_t end;            // a trace.Link
    uint32_t at;
    /* A call's exit to a continuation that reads what it returned: the op
     * called and where each part it left is (_PyTRACE_PART_*) */
    uint16_t call_op;
    _PyTraceLoc parts[_PyTRACE_NPARTS];
} _PyTraceExitSite;

/* One move of a parallel move, of a value of class cls */
typedef struct {
    _PyTraceLoc dst, src;
    uint8_t cls;
} _PyTraceMove;

/* The frame below the stack pointer after the prologue's reservation:
 *
 *     [sp + 0]        the outgoing area: the stack arguments of the trace's
 *                     calls (OUT bytes, a multiple of the alignment)
 *     [sp + OUT + 0]  tstate (a kernel: in)
 *     [sp + OUT + 8]  frame (a kernel: out)
 *     [sp + OUT + 16] the number of the exit being taken
 *     [sp + OUT + 32] the spill slots
 *     [sp + AREA]     the calls' result area: what a call's out parameter
 *                     or its result of three words writes (8-aligned from
 *                     the spill slots, so its words are spill locations)
 *     [sp + SLOTS]    the struct slots (trace.Slot), one region each
 *     [sp + STATE]    the exit state (_PyTraceExitState)
 *
 * Above it are the registers the entry's convention preserves, which the
 * prologue saves.  The _PyTRACE_FRAME_* offsets are from OUT
 * (_PyTraceCodegen_FrameDisp). */
#define _PyTRACE_FRAME_TSTATE 0
#define _PyTRACE_FRAME_FRAME 8
#define _PyTRACE_FRAME_EXIT 16
#define _PyTRACE_FRAME_SPILLS 32

/* A hold (externs-and-call-backend.md 4.4): a register that a split value,
 * one that crosses a call and has a slot, takes over one call-free stretch of
 * its uses, from start to end.  A load hold reads the slot before the
 * lowering at start; a definition's hold is where the value is computed,
 * then stored. */
typedef struct {
    _PyTraceRef value;
    uint32_t start, end;
    int8_t reg;             // -1: none (its uses read the slot)
    uint8_t def;
} _PyTraceHold;

/* Target-owned per-block constant-base address cache.  Cleared automatically
 * by the target emitter on scratch writes, label binds, calls, and IR
 * switches. */
typedef struct {
    uint64_t const_base;
    const _PyTraceIR *const_ir;
    uint8_t has_const_base;
} _PyTraceTargetCache;

typedef struct _PyTraceCodegen {
    _PyTraceZone *zone;
    const _PyTraceIR *ir;
    int kernel;
    int stress;
    char *msg;
    size_t msg_size;
    int failed;
    /* The code */
    uint8_t *code;
    uint32_t len, cap;
    uint32_t *labels;
    int nlabels, labels_cap;
    _PyTraceFixup *fixups;
    int nfixups, fixups_cap;
    _PyTraceCfiRow *cfi;
    int ncfi, cfi_cap;
    _PyTraceColdClose *colds;
    int ncolds, colds_cap;
    /* Allocation (Python/trace_alloc.c).  loc is each value's location for
     * its whole interval, which exits read; cur is where the lowering
     * reads it now: a hold's register inside a hold, else loc. */
    _PyTraceLoc *loc;
    _PyTraceLoc *cur;
    _PyTraceHold *holds;
    uint32_t nholds;
    uint32_t next_hold;     // the lowering's next hold by start
    uint32_t *live;         // the lowering's holds with a register
    int nlive;
    /* The constants (_PyTRACE_LOC_CONST) and the labels of those a lowering
     * reads from memory (-1: none) */
    uint64_t *consts;
    int *const_label;
    uint32_t nconsts;
    uint32_t *end;
    uint16_t *uses;
    uint32_t nspills;
    uint32_t loop;
    int loop_label;
    _PyTraceExitSite *exits;
    int nexits, exits_cap;
    /* The frame: the registers the prologue saves, the reservation, and
     * the offsets of the struct slots' region (and the next slot's offset
     * in it) and of the exit state */
    int npushes;
    uint32_t out_bytes;
    uint32_t frame_size, state_off;
    uint32_t area_off, area_size;
    uint32_t slots_off, slots_size, slot_next;
    int frame_too_large;
    /* A compare whose flags the next instruction's guard or CFG branch reads */
    _PyTraceRef fused_value;
    int fused_cc;
    /* Linear-trace vs CFG lowering controls: has_facts enables queries into
     * c->facts; linear_fuse enables compare+trace.Guard fusion across k and
     * k + 1; fuse_want lets a CFG driver opt one compare instruction into
     * leaving its result in CPU flags for _PyTraceTarget_BranchCond(). */
    uint8_t has_facts;
    uint8_t linear_fuse;
    uint8_t method_jit;
    _PyTraceRef fuse_want;
    /* Method-JIT cross-block template value array offset from rsp (adjusted by
     * -offsetof(PyDictValues, values) for InlineValues.values indexing) */
    uint32_t tpl_off;
    /* Optional GPR reservation and pinned tstate/frame registers (0: unused,
     * leaving the trace JIT untouched; pinned_* holds 1 + hardware GPR) */
    uint32_t reserved_gprs;
    uint8_t pinned_thread;
    uint8_t pinned_frame;
    _PyCompiledTrace *trace;
    /* The rest of the trace's block, for the exits' arrays, and the exits
     * it has room for */
    char *pool, *pool_end;
    int max_exits;
    /* What is known of each value, and the instruction being lowered */
    _PyTraceFacts facts;
    uint32_t at;
    /* Per-block target constant-base cache (cleared on binds/calls/writes). */
    _PyTraceTargetCache target_cache;
    /* The registers the lowering of `at` wrote, by class (a build with
     * assertions) */
    uint32_t written[_PyTRACE_NCLASSES];
} _PyTraceCodegen;

extern void _PyTraceCodegen_Error(_PyTraceCodegen *c, const char *format, ...);
#define _PyTRACE_FAIL(c, ...) \
    do { _PyTraceCodegen_Error((c), __VA_ARGS__); return; } while (0)
/* Grow *items, of *cap items of size bytes, to hold more than len; -1
 * after an error */
extern int _PyTraceCodegen_Grow(_PyTraceCodegen *c, void **items, int *cap, int len,
                                size_t size);
extern void _PyTraceCodegen_GrowCode(_PyTraceCodegen *c);

static inline void
_PyTraceCodegen_Byte(_PyTraceCodegen *c, uint8_t b)
{
    if (c->len == c->cap) {
        _PyTraceCodegen_GrowCode(c);
        if (c->len == c->cap) {
            return;
        }
    }
    c->code[c->len++] = b;
}

extern int _PyTraceCodegen_NewLabel(_PyTraceCodegen *c);

static inline void
_PyTraceCodegen_Bind(_PyTraceCodegen *c, int label)
{
    c->labels[label] = c->len;
    c->target_cache.has_const_base = 0;
}

static inline void
_PyTraceCodegen_InvalidateTargetCache(_PyTraceCodegen *c)
{
    c->target_cache.has_const_base = 0;
}

/* Whether op lowers to a C call in Py_REF_DEBUG builds (own.Dup / own.Close). */
static inline int
_PyTrace_OpRefDebugCalls(uint16_t op)
{
#ifdef Py_REF_DEBUG
    return op == _PyTRACE_OP_own_Dup || op == _PyTRACE_OP_own_Close;
#else
    (void)op;
    return 0;
#endif
}

/* A fixup of the field that starts here: to label, or if it is negative,
 * to target */
extern void _PyTraceCodegen_Fixup(_PyTraceCodegen *c, int label, uintptr_t target);
/* An unwind row here; reg is a hardware number of class cls */
extern void _PyTraceCodegen_Cfi(_PyTraceCodegen *c, uint8_t op, uint8_t cls, uint8_t reg,
                                uint32_t value);
/* A new exit site, at the instruction being lowered, that restores
 * snapshot snap; its number, or 0 after an error */
extern int _PyTraceCodegen_NewExit(_PyTraceCodegen *c, uint16_t snap);
/* Whether snap is a continuation that reads what its call returned */
extern int _PyTraceCodegen_ReturnedCont(const _PyTraceIR *ir, uint16_t snap);
/* The moves into the loop's phis at its entry or its backedge */
extern void _PyTraceCodegen_MovesToPhis(_PyTraceCodegen *c, int backedge);
/* The convention the trace's entry is called in: C for a kernel */
extern const _PyTraceAbi *_PyTraceCodegen_EntryAbi(const _PyTraceCodegen *c);
/* Lower one instruction (CALL or MACHINE, with debug write checks) */
extern void _PyTraceCodegen_Lower(_PyTraceCodegen *c, _PyTraceRef k);

/* Query linear-trace facts when populated; a CFG driver with has_facts == 0
 * gets conservative answers without dereferencing c->facts. */
static inline int
_PyTraceCodegen_FactHas(const _PyTraceCodegen *c, _PyTraceRef v, uint32_t bit)
{
    return c->has_facts && _PyTraceFacts_Has(&c->facts, v, bit, c->at);
}

static inline int
_PyTraceCodegen_Uncounted(const _PyTraceCodegen *c, _PyTraceRef v)
{
    return c->has_facts ? _PyTraceFacts_Uncounted(&c->facts, v, c->at)
                        : (c->ir->ins[v].rep != _PyTRACE_REP_WORD);
}

/* Whether a flag-producing instruction k may leave its result in CPU flags
 * for the immediately following guard (linear_fuse) or CFG branch
 * (fuse_want == k) instead of materializing a Bool. */
static inline int
_PyTraceCodegen_CanFuseCmp(const _PyTraceCodegen *c, uint32_t k)
{
    if (_PyTrace_IsStress(c->stress)) {
        return 0;
    }
    if (c->fuse_want == k) {
        return 1;
    }
    if (!c->linear_fuse) {
        return 0;
    }
    const _PyTraceIR *ir = c->ir;
    return c->uses != NULL && c->uses[k] == 1 && k + 1 < ir->nins &&
           ir->ins[k + 1].op == _PyTRACE_OP_trace_Guard &&
           _PyTraceV_trace_Guard_of(ir, k + 1).cond == k;
}

static inline int
_PyTraceCodegen_PinnedThread(const _PyTraceCodegen *c)
{
    return (int)c->pinned_thread - 1;
}

static inline int
_PyTraceCodegen_PinnedFrame(const _PyTraceCodegen *c)
{
    return (int)c->pinned_frame - 1;
}

/* The offset from the stack pointer of the frame's word at offset at
 * (_PyTRACE_FRAME_*) */
static inline int32_t
_PyTraceCodegen_FrameDisp(const _PyTraceCodegen *c, int32_t at)
{
    return (int32_t)c->out_bytes + at;
}

static inline int32_t
_PyTraceCodegen_SpillDisp(const _PyTraceCodegen *c, uint32_t slot)
{
    return _PyTraceCodegen_FrameDisp(c, _PyTRACE_FRAME_SPILLS + 8 * (int32_t)slot);
}

/* Word `word` of the result area, as a location: a spill location past the
 * spill slots, which an exit reads as it reads a spill */
static inline _PyTraceLoc
_PyTraceCodegen_AreaLoc(const _PyTraceCodegen *c, int word)
{
    uint32_t base = (c->area_off - (uint32_t)_PyTraceCodegen_SpillDisp(c, 0)) / 8;
    return (_PyTraceLoc){_PyTRACE_LOC_SPILL, 0, (uint16_t)(base + (uint32_t)word)};
}

static inline int
_PyTraceCodegen_HasResult(const _PyTraceIns *ins)
{
    return ins->rep != _PyTRACE_REP_NONE;
}

static inline int
_PyTraceCodegen_Class(const _PyTraceIR *ir, _PyTraceRef v)
{
    return ir->ins[v].rep == _PyTRACE_REP_F64 ? _PyTRACE_FPR : _PyTRACE_GPR;
}

static inline _PyTraceLoc
_PyTraceLoc_Reg(int cls, int reg)
{
    return (_PyTraceLoc){cls == _PyTRACE_FPR ? _PyTRACE_LOC_FPR : _PyTRACE_LOC_GPR,
                         (uint8_t)reg, 0};
}

static inline int
_PyTraceLoc_Equal(_PyTraceLoc a, _PyTraceLoc b)
{
    if (a.where != b.where) {
        return 0;
    }
    if (a.where == _PyTRACE_LOC_SPILL || a.where == _PyTRACE_LOC_ARG ||
        a.where == _PyTRACE_LOC_CONST) {
        return a.spill == b.spill;
    }
    return a.reg == b.reg;
}

/* ---- The call sequence ------------------------------------------------- */

/* Where one argument of a call comes from */
typedef enum {
    _PyTRACE_SRC_VALUE,     // loc: a value's location (a struct: its address)
    _PyTRACE_SRC_IMM,       // imm
    _PyTRACE_SRC_STACK,     // the word at [sp + imm]
    _PyTRACE_SRC_STACK_ADDR, // sp + imm
} _PyTraceSrc;

typedef struct {
    uint8_t kind;           // _PyTraceSrc
    _PyTraceLoc loc;
    int64_t imm;
} _PyTraceCallArg;

/* Call fn, of signature sig, with args, one per argument of sig: classify
 * the call in the C convention, store its stack arguments, move its
 * register arguments, and call.  A result in memory is written where
 * result points, which the call passes (NULL: no such result).  The caller
 * reads the result from the layout's result parts.  -1 after an error */
extern int _PyTraceCodegen_Call(_PyTraceCodegen *c, const void *fn, const _PyTraceCSig *sig,
                                const _PyTraceCallArg *args, const _PyTraceCallArg *result,
                                _PyTraceCallLayout *layout);
/* The bytes of the outgoing area a call of signature sig and its layout
 * needs */
extern uint32_t _PyTraceCodegen_CallArea(const _PyTraceCSig *sig,
                                         const _PyTraceCallLayout *layout);

/* ---- Allocation (Python/trace_alloc.c) --------------------------------- */

/* The intervals of the trace's values (c->end), their uses (c->uses) and
 * its loop (c->loop) */
extern void _PyTraceAlloc_Intervals(_PyTraceCodegen *c);
/* Each value's location (c->loc) and the spill slots (c->nspills) */
extern void _PyTraceAlloc_Allocate(_PyTraceCodegen *c);
/* Every destination gets its source's value as it was before any of them
 * (moves is clobbered) */
extern void _PyTraceAlloc_ParallelMove(_PyTraceCodegen *c, _PyTraceMove *moves, int n);
/* Before the lowering at k: end the holds that ended, load those that start
 * (c->cur) */
extern void _PyTraceAlloc_Enter(_PyTraceCodegen *c, uint32_t k);
/* After a call wrote value k at c->cur[k]: a split value's definition hold
 * is stored to its slot */
extern void _PyTraceCodegen_Define(_PyTraceCodegen *c, _PyTraceRef k);

/* ---- The target (Python/trace_x64.c) ----------------------------------- */

extern const _PyTraceRegFile _PyTraceTarget_Regs[_PyTRACE_NCLASSES];

/* What the target declares of a MACHINE op (lib/x64.rop): the fixed registers
 * its lowering writes beyond its result and the scratch registers, and the
 * function that encodes it, its family's */
typedef void (*_PyTraceLowerFn)(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins);
typedef struct {
    uint32_t clobbers[_PyTRACE_NCLASSES];
    _PyTraceLowerFn lower;
} _PyTraceTargetRow;

extern const _PyTraceTargetRow _PyTraceTarget_Rows[_PyTRACE_OP_COUNT];
PyAPI_DATA(const _PyTraceAbi) _PyTraceTarget_CAbi;    // calls to C
extern const _PyTraceAbi _PyTraceTarget_TailAbi;   // Py_IR_TAIL_CC in this build's form

/* Move a value of class cls between locations, either of which may be an
 * outgoing slot.  A GPR source of an FPR value is a call's result part: its
 * bits move.  A constant source is loaded. */
extern void _PyTraceTarget_Move(_PyTraceCodegen *c, _PyTraceLoc dst, _PyTraceLoc src,
                                int cls);
/* dst (a GPR or an outgoing slot) = imm */
extern void _PyTraceTarget_LoadImm(_PyTraceCodegen *c, _PyTraceLoc dst, int64_t imm);
/* dst (a GPR or an outgoing slot) = the stack pointer's word at disp, or its
 * address */
extern void _PyTraceTarget_StackWord(_PyTraceCodegen *c, _PyTraceLoc dst, int32_t disp,
                                     int address);
/* Copy nwords words from the address in ptr, from its word `word` on, to
 * the outgoing slots from slot on */
extern void _PyTraceTarget_CopyWords(_PyTraceCodegen *c, uint32_t slot, _PyTraceLoc ptr,
                                     int word, int nwords);
extern void _PyTraceTarget_Jump(_PyTraceCodegen *c, int label);
/* Conditional branch on Bool value cond: jump to label if cond is nonzero
 * (on_true != 0) or zero (on_true == 0).  Reuses CPU flags when
 * c->fused_value == cond. */
extern void _PyTraceTarget_BranchCond(_PyTraceCodegen *c, _PyTraceRef cond,
                                      int label, int on_true);
extern void _PyTraceTarget_Call(_PyTraceCodegen *c, const void *fn);
/* The result area's word where an assert build saves the honesty scope that
 * a call's replaces (two words), past the three a call uses. */
#define _PyTRACE_SCOPE_WORD 3

#ifdef Py_HONESTY_SCOPES
/* An extern call's honesty scope (pycore_honesty.h) around it, using only a
 * target scratch register: the scope it replaces is saved at [sp + save],
 * two words */
extern void _PyTraceTarget_ScopeEnter(_PyTraceCodegen *c, uint8_t forbid, const char *name,
                                      int32_t save);
extern void _PyTraceTarget_ScopeLeave(_PyTraceCodegen *c, int32_t save);

static inline uint32_t
_PyTraceCodegen_HonestyAreaBytes(const _PyTraceOpInfo *info)
{
    return (info->scope & _PyTRACE_SCOPED) ? 8u * (_PyTRACE_SCOPE_WORD + 2) : 0;
}

static inline void
_PyTraceCodegen_EmitHonestyEnter(_PyTraceCodegen *c, const _PyTraceOpInfo *info)
{
    if (info->scope & _PyTRACE_SCOPED) {
        int32_t save = (int32_t)c->area_off + 8 * _PyTRACE_SCOPE_WORD;
        _PyTraceTarget_ScopeEnter(c, info->scope & ~_PyTRACE_SCOPED, info->name, save);
    }
}

static inline void
_PyTraceCodegen_EmitHonestyLeave(_PyTraceCodegen *c, const _PyTraceOpInfo *info)
{
    if (info->scope & _PyTRACE_SCOPED) {
        int32_t save = (int32_t)c->area_off + 8 * _PyTRACE_SCOPE_WORD;
        _PyTraceTarget_ScopeLeave(c, save);
    }
}
#else
static inline uint32_t
_PyTraceCodegen_HonestyAreaBytes(const _PyTraceOpInfo *info)
{
    (void)info;
    return 0;
}

static inline void
_PyTraceCodegen_EmitHonestyEnter(_PyTraceCodegen *c, const _PyTraceOpInfo *info)
{
    (void)c;
    (void)info;
}

static inline void
_PyTraceCodegen_EmitHonestyLeave(_PyTraceCodegen *c, const _PyTraceOpInfo *info)
{
    (void)c;
    (void)info;
}
#endif
/* After a call of a row: go to label when test t of the part at `at` (a
 * register, or a word of the result area) holds (holds 1) or fails (holds
 * 0); an INDEX test compares with ncase */
extern void _PyTraceTarget_Test(_PyTraceCodegen *c, const _PyTraceCTest *t, _PyTraceLoc at,
                                int ncase, int holds, int label);
/* dst = the part at src, of class cls, extended from width bytes */
extern void _PyTraceTarget_MovePart(_PyTraceCodegen *c, _PyTraceLoc dst, _PyTraceLoc src,
                                    int cls, int width, int is_signed);
/* The stress modes' test before exit number exit */
extern void _PyTraceTarget_StressCheck(_PyTraceCodegen *c, int exit);
/* A MACHINE op */
extern void _PyTraceTarget_Lower(_PyTraceCodegen *c, _PyTraceRef k);
/* One pass of a root's loop header */
extern void _PyTraceTarget_CountPass(_PyTraceCodegen *c);
extern void _PyTraceTarget_Prologue(_PyTraceCodegen *c);
extern void _PyTraceTarget_ColdClose(_PyTraceCodegen *c, const _PyTraceColdClose *cc);
/* An exit's stub: record its number and go to the handler */
extern void _PyTraceTarget_ExitStub(_PyTraceCodegen *c, int exit, int handler);
extern void _PyTraceTarget_ExitHandler(_PyTraceCodegen *c);
/* The constants the code reads from memory, after the exits */
extern void _PyTraceTarget_Constants(_PyTraceCodegen *c);
/* Write fixup f of the code at code, which is placed, for target; -1 if
 * the field cannot reach it */
extern int _PyTraceTarget_Patch(uint8_t *code, const _PyTraceFixup *f, uintptr_t target);
/* Direct side-trace linking: emit a fast-link trampoline for exit of trace
 * jumping directly to target (updating dirty homes inline and bypassing
 * _PyTrace_Exit) and patch exit's stub to jump to it; no-op if ineligible.
 * Unlink restores the stub's nop patch head so the exit returns to the slow
 * path. */
extern void _PyTraceTarget_LinkExit(_PyTraceManager *mgr, _PyCompiledTrace *trace,
                                    uint32_t exit, const void *target);
extern void _PyTraceTarget_UnlinkExit(_PyCompiledTrace *trace, uint32_t exit);

/* ---- Target-agnostic traits, runtime close helpers, and code patching -- */

/* Hardware register numbers pinned to invariant (tstate, frame) across a
 * compiled method-JIT unit. */
extern int _PyJitTarget_PinnedThreadReg(void);
extern int _PyJitTarget_PinnedFrameReg(void);

/* Fill n bytes of unused/padding executable code space with trap bytes. */
extern void _PyJitTarget_FillTrap(uint8_t *buf, size_t n);

/* External entry and internal gate diversion.  Returns 0 on success, -1 if
 * dest_code is out of reach or memory cannot be patched.  The *Unsealed
 * variants write directly into a code block already unsealed by the caller. */
extern int _PyJitTarget_DivertEntry(void *entry_code, const void *dest_code);
extern int _PyJitTarget_DivertEntryUnsealed(void *entry_code, const void *dest_code);
extern int _PyJitTarget_DivertGate(void *gate_code, const void *dest_code);
extern int _PyJitTarget_DivertGateUnsealed(void *gate_code, const void *dest_code);
extern int _PyJitTarget_IsEntryDiverted(const void *entry_code, const void *dest_code);

/* Backedge OSR site save, link, and unlink. */
extern int _PyJitTarget_SaveOsrSite(void *jump_slot, void *gate_slot,
                                    _PyJitPatchSaved *saved);
extern int _PyJitTarget_LinkOsrSite(void *jump_slot, void *gate_slot,
                                    void *trampoline, const void *target);
extern void _PyJitTarget_UnlinkOsrSite(void *jump_slot, void *gate_slot,
                                       const _PyJitPatchSaved *saved);
extern int _PyJitTarget_TryUnlinkOsrSite(void *jump_slot, void *gate_slot,
                                         const _PyJitPatchSaved *saved);

/* One-shot test entry arming and restoration. */
extern int _PyJitTarget_ArmTestEntry(void *entry_code, const void *target,
                                     _PyJitPatchSaved *saved);
extern void _PyJitTarget_RestorePatch(void *entry_code,
                                      const _PyJitPatchSaved *saved);
extern int _PyJitTarget_TryRestorePatch(void *entry_code,
                                        const _PyJitPatchSaved *saved);

/* Runtime close/dealloc/drain helpers called from JIT generated code
 * (defined in Python/method_jit.c). */
extern void _PyMethodJit_DeallocAndDrain(PyThreadState *tstate, PyObject *op);
extern void _PyMethodJit_DeallocNoDrain(PyThreadState *tstate, PyObject *op);
#ifdef Py_REF_DEBUG
extern void _PyMethodJit_RefCloseAndDrain(PyThreadState *tstate, uint64_t word);
extern void _PyMethodJit_RefCloseNoDrain(PyThreadState *tstate, uint64_t word);
#endif
extern void _PyMethodJit_DrainFinalizers(PyThreadState *tstate);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_TRACE_TARGET_H */
