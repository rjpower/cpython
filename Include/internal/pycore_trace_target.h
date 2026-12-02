#ifndef Py_INTERNAL_TRACE_TARGET_H
#define Py_INTERNAL_TRACE_TARGET_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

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
    uint8_t cycle;              // the scratch register a parallel move parks
                                // a cycle in
    const uint8_t *dwarf;       // the DWARF column of each register
} _PyTraceRegFile;

/* A calling convention */
typedef struct {
    uint8_t nargs[_PyTRACE_NCLASSES];
    const uint8_t *args[_PyTRACE_NCLASSES];     // argument registers in order
    const uint8_t *results[_PyTRACE_NCLASSES];  // two per class
    uint32_t preserved[_PyTRACE_NCLASSES];      // callee-saved
    uint8_t stack_align;        // the stack pointer's alignment at a call
} _PyTraceAbi;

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
};

/* Deferred cold code: own.Close's zero path */
typedef struct {
    int label;              // the cold code
    int back;               // where it goes back to
    uint8_t reg;            // the object
    int exit;               // the exit taken when the finalizer queue has entries
} _PyTraceColdClose;

/* An exit: one per guard, fused guard, close and trace.Exit, with the
 * instruction that takes it */
typedef struct {
    int label;
    uint16_t snap;
    uint8_t end;            // a trace.Link
    uint32_t at;
} _PyTraceExitSite;

/* One move of a parallel move, of a value of class cls */
typedef struct {
    _PyTraceLoc dst, src;
    uint8_t cls;
} _PyTraceMove;

/* The frame below the stack pointer after the prologue's reservation:
 *
 *     [sp + 0]        tstate (a kernel: in)
 *     [sp + 8]        frame (a kernel: out)
 *     [sp + 16]       the number of the exit being taken
 *     [sp + 32]       the spill slots
 *     [sp + SLOTS]    the struct slots (trace.Slot), one region each
 *     [sp + STATE]    the exit state (_PyTraceExitState)
 *
 * Above it are the registers the entry's convention preserves, which the
 * prologue saves. */
#define _PyTRACE_FRAME_TSTATE 0
#define _PyTRACE_FRAME_FRAME 8
#define _PyTRACE_FRAME_EXIT 16
#define _PyTRACE_FRAME_SPILLS 32

typedef struct {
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
    /* Allocation (Python/trace_alloc.c) */
    _PyTraceLoc *loc;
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
    uint32_t frame_size, state_off;
    uint32_t slots_off, slots_size, slot_next;
    int frame_too_large;
    /* A compare whose flags the next instruction's guard reads */
    _PyTraceRef fused_value;
    int fused_cc;
    _PyCompiledTrace *trace;
    /* The rest of the trace's block, for the exits' arrays, and the exits
     * it has room for */
    char *pool, *pool_end;
    int max_exits;
    /* What is known of each value, and the instruction being lowered */
    _PyTraceFacts facts;
    uint32_t at;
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

static inline int32_t
_PyTraceCodegen_SpillDisp(uint32_t slot)
{
    return _PyTRACE_FRAME_SPILLS + 8 * (int32_t)slot;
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
    return a.where == _PyTRACE_LOC_SPILL ? a.spill == b.spill : a.reg == b.reg;
}

/* ---- Allocation (Python/trace_alloc.c) --------------------------------- */

/* The intervals of the trace's values (c->end), their uses (c->uses) and
 * its loop (c->loop) */
extern void _PyTraceAlloc_Intervals(_PyTraceCodegen *c);
/* Each value's location (c->loc) and the spill slots (c->nspills) */
extern void _PyTraceAlloc_Allocate(_PyTraceCodegen *c);
/* Every destination gets its source's value as it was before any of them
 * (moves is clobbered) */
extern void _PyTraceAlloc_ParallelMove(_PyTraceCodegen *c, _PyTraceMove *moves, int n);

/* ---- The target (Python/trace_x64.c) ----------------------------------- */

extern const _PyTraceRegFile _PyTraceTarget_Regs[_PyTRACE_NCLASSES];
extern const _PyTraceAbi _PyTraceTarget_CAbi;      // calls to C
extern const _PyTraceAbi _PyTraceTarget_TailAbi;   // Py_IR_TAIL_CC in this build's form

/* Move a value of class cls between locations.  A GPR source of an FPR
 * value is a call's result part: its bits move. */
extern void _PyTraceTarget_Move(_PyTraceCodegen *c, _PyTraceLoc dst, _PyTraceLoc src,
                                int cls);
extern void _PyTraceTarget_Jump(_PyTraceCodegen *c, int label);
extern void _PyTraceTarget_Call(_PyTraceCodegen *c, const void *fn);
/* After a call: go to label exit unless the call's case is ncase, first
 * closing the payload of a case in others (_PyTrace_DropPayload) */
extern void _PyTraceTarget_Outcome(_PyTraceCodegen *c, int64_t ncase, uint32_t others,
                                   int exit);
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
/* Write fixup f of the code at code, which is placed, for target; -1 if
 * the field cannot reach it */
extern int _PyTraceTarget_Patch(uint8_t *code, const _PyTraceFixup *f, uintptr_t target);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_TRACE_TARGET_H */
