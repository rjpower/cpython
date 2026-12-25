/*
 * Target-neutral code generation contract connecting target/{abi,alloc,backend}.c,
 * the Method and Trace drivers, and backends/<arch>/ (register file, calling
 * conventions, _PyJitCodegen state, close-lowering plans, and code patching).
 *
 * Exactly one target architecture is compiled per build, so all target hooks
 * resolve directly to plain functions and tables without indirect dispatch.
 * Tier-specific hooks live in jit_method_target.h and jit_trace_target.h.
 */

#ifndef Py_JIT_TARGET_API_TARGET_H
#define Py_JIT_TARGET_API_TARGET_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_honesty.h"         // Py_HONESTY_SCOPES
#include "pycore_jit_config.h"      // _PyTrace_IsStress
#include "jit_asm.h"                // _PyJitAsm, _PyJitFixup, _PyJitCfiRow
#include "jit_facts.h"
#include "jit_simplify.h"              // _PyJitFacts
#include "jit_osr.h"                // _PyJitPatchSaved

/* The trace backend's target interface (pyjit/design/
   externs-and-call-backend.md 2).

   The backend is target-neutral code and one target, compiled per build:
   - Python/jit/target/backend.c: the driver (_PyTrace_Compile), the buffer,
     labels, fixups and unwind rows, the frame's layout, the lowering loop,
     the call sequence, exit sites and their metadata, placement;
   - Python/jit/target/alloc.c: liveness, the linear scan, parallel moves;
   - Python/jit/backends/<arch>/: the target backend (asm.h, masm.{h,c},
     unwind.c, trace.c, trace_lower.c, method.c): the register file, the ABI
     tables, the encoder, instruction selection, the prologue, exit stubs, the
     exit handler, unwind descriptor and patching.
   One target is compiled per build, so the interface is plain functions and
   tables. */

#ifdef _PY_JIT_SUPPORTED

struct _PyCompiledTrace;

/* Where a value lives during lowering and at an exit */
typedef struct {
    uint8_t where;          // _PyJIT_LOC_*
    uint8_t reg;            // GPR or FPR number
    uint16_t spill;         // spill slot, outgoing slot or constant
} _PyJitLoc;

enum { _PyJIT_LOC_NONE, _PyJIT_LOC_GPR, _PyJIT_LOC_FPR, _PyJIT_LOC_SPILL,
       _PyJIT_LOC_ARG, _PyJIT_LOC_CONST };

/* ---- Register classes, the register file and ABIs ---- */

typedef enum { _PyJIT_GPR, _PyJIT_FPR, _PyJIT_NCLASSES } _PyJitClass;
static_assert(_PyJIT_NCLASSES == _PyJIT_ASM_NCLASSES,
              "_PyJitAsm register class count must match _PyJIT_NCLASSES");

#if defined(__x86_64__)
#  define _PyJIT_TARGET_NGPR 16
#  define _PyJIT_TARGET_NFPR 16
/* What a call leaves on the stack at the callee's entry: the return
 * address */
#  define _PyJIT_TARGET_ENTRY_BYTES 8
#elif defined(__aarch64__)
#  define _PyJIT_TARGET_NGPR 32
#  define _PyJIT_TARGET_NFPR 32
/* AArch64 BL puts the return address in x30 (LR), not on the stack. */
#  define _PyJIT_TARGET_ENTRY_BYTES 0
#else
#  error "the trace backend has no target for this architecture"
#endif

/* One class of registers, numbered by hardware number.  The scan takes the
 * allocatable registers that a C call clobbers first, then the ones it
 * preserves (_PyJitTarget_CAbi.preserved), each by number; the target's
 * scratch registers are not allocatable. */
typedef struct {
    uint8_t nregs;
    uint32_t allocatable;
    uint32_t scratch;           // the emitter's own: any lowering may write them
    uint8_t cycle;              // the scratch register a parallel move parks
                                // a cycle in
    const uint8_t *dwarf;       // the DWARF column of each register
} _PyJitRegFile;

/* ---- Operand constraints (externs-and-call-backend.md 4.1) ---- */

/* How a MACHINE op's lowering reads its operands */
enum {
    _PyTRACE_IN_NONE,       // it reads none, or reads them as a snapshot does
    _PyTRACE_IN_REG,        // a register: a split value's use is in a hold
    _PyTRACE_IN_ANY,        // its register, or its slot read in place
};

enum {
    _PyJIT_CON_PHIS = 1,  // writes the loop's phis (their registers)
    _PyJIT_CON_CALL = 2,  // makes a C call in this build: writes what the C
                            // convention does not preserve
    _PyJIT_CON_LEAVES = 4,    // leaves the trace (its epilogue restores the
                                // registers the entry preserves)
    _PyJIT_CON_FUSES = 8, // a flag result may fuse into the guard that
                            // follows (test_done)
};

/* What the lowering of a MACHINE op needs of the allocator, declared for
 * every target (Python/register_ops/lib/machine.rop; _PyJit_Machine).  A build with assertions
 * checks every lowering against its row: the registers it writes are its
 * result's, the target's scratch registers and the target row's clobbers. */
typedef struct {
    uint8_t in;             // _PyTRACE_IN_*
    uint8_t reuse;          // the result may take operand 0's register when
                            // operand 0's interval ends at the op (an op with
                            // no exit, which writes its result after it has
                            // read its operands)
    uint8_t flags;          // _PyJIT_CON_*
} _PyJitMachineRow;

extern const _PyJitMachineRow _PyJit_Machine[_PyJIT_OP_COUNT];

/* A calling convention */
typedef struct {
    uint8_t nargs[_PyJIT_NCLASSES];
    const uint8_t *args[_PyJIT_NCLASSES];     // argument registers in order
    const uint8_t *results[_PyJIT_NCLASSES];  // two per class
    uint32_t preserved[_PyJIT_NCLASSES];      // callee-saved
    uint8_t stack_align;        // the stack pointer's alignment at a call
    uint8_t sret_reg;           // GPR holding indirect-return buffer pointer
    uint8_t indirect_call_reg;  // caller-saved GPR disjoint from arg regs for CallIndirect
    uint8_t sret_consumes_arg;  // 1 if sret consumes args[GPR][0] (SysV), 0 if dedicated (AAPCS64 x8)
    uint8_t agg_hfa_only;       // 1 if only all-F64 aggregates use FPRs (AAPCS64)
    uint8_t agg_large_by_ref;   // 1 if >16B non-HFA aggregates pass by stack-copy pointer (AAPCS64)
    uint8_t pack_small_stack_args; // 1 on Darwin AAPCS64 where <8B stack args pack tightly
} _PyJitAbi;

/* ---- Call layouts (Python/jit/target/abi.c) ---- */

/* Where one part of a call's arguments or result travels: a scalar, an
 * eightbyte of a struct in registers, or a struct's words in the outgoing
 * area */
typedef struct {
    _PyJitLoc at;         // a register, or _PyJIT_LOC_ARG: the outgoing
                            // slot at [sp + 8 * at.spill]; a result in
                            // memory: none, word `word` of the result
    uint8_t cls;            // a register's class
    uint8_t width;
    uint8_t is_signed;
    uint8_t arg;            // the signature's argument it is of
    uint8_t word;           // its first eightbyte in that argument (a result
                            // part: its index)
    uint8_t words;          // its eightbytes: 1, or a struct's in the
                            // outgoing area (or staged copy if by_ref)
    uint8_t by_ref;         // 1: aggregate copied to staging slots, pointer passed in `at`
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
PyAPI_FUNC(int) _PyJitAbi_Classify(const _PyJitAbi *abi, const _PyTraceCSig *sig,
                                     _PyTraceCallLayout *out);

/* The registers of a trace at an exit, which its handler saves, and what
 * _PyTrace_Exit() hands back to the handler */
typedef struct _PyTraceExitState {
    uint64_t gpr[_PyJIT_TARGET_NGPR];     // by hardware number
    uint64_t fpr[_PyJIT_TARGET_NFPR];     // the low halves
    uint64_t *spills;       // the trace's spill slots
    _PyInterpreterFrame *out_frame;
    _PyInstr *out_next;
    uint64_t out_word;
} _PyTraceExitState;

/* ---- The neutral half of code generation (Python/jit/target/backend.c) ---- */

/* Deferred cold code: own.Close's zero path, or a rejoining cold C helper
 * call (int (*fn)(void *arg0) -> 0 ok, !=0 fail) preserving all live regs. */
enum {
    _PyJIT_COLD_CLOSE = 0,
    _PyJIT_COLD_CALL1 = 1,
};

typedef struct {
    int label;              // the cold code
    int back;               // where it goes back to
    uint8_t reg;            // arg0 register (object for close, pointer for cold call)
    uint8_t kind;           // _PyJIT_COLD_CLOSE or _PyJIT_COLD_CALL1
    int exit;               // close: exit taken when finalizers pending (-1 in JIT-M)
    JitCloseMode close_mode;// close: draining / nodrain / safe_dealloc (no bitpacking)
    uint8_t typed_hint;     // _PyJIT_CLOSE_TYPE_* hint (tuple/unicode), 0 = none
    uint8_t has_switch_word;// 1 => check _PY_EVAL_LOOP_SWITCH_BIT at switch_word after dealloc
    uint8_t switch_viter_mask; // active viter bitmask to materialize on cold observer switch
    int32_t ip_word;        // close: lazy instr_ptr word index, or -1
    uint32_t switch_word;   // close: next IR word for observing switch after word-end dealloc
    const void *fn;         // _PyJIT_COLD_CALL1: C helper int (*)(void *)
} _PyJitColdClose;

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
    _PyJitLoc parts[_PyTRACE_NPARTS];
} _PyTraceExitSite;

/* One move of a parallel move, of a value of class cls */
typedef struct {
    _PyJitLoc dst, src;
    uint8_t cls;
} _PyJitMove;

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
 * (_PyJitCodegen_FrameDisp). */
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
    _PyJitRef value;
    uint32_t start, end;
    int8_t reg;             // -1: none (its uses read the slot)
    uint8_t def;
} _PyJitHold;

/* A 64-bit constant promoted into an unused loop-invariant GPR for the
 * steady-state loop body (initialized once at trace.Loop and loop reentry). */
#define _PyJIT_MAX_LOOP_CONSTS 4

typedef struct {
    uint64_t value;
    uint8_t reg;
} _PyJitLoopConst;

typedef struct _PyJitCodegen {
    /* Pure assembler state (code buffer, labels, fixups, CFI, errors, cache) */
    _PyJitAsm a;
    const _PyJitIR *ir;
    int kernel;
    int stress;
    _PyJitColdClose *colds;
    int ncolds, colds_cap;
    /* Allocation (Python/jit/target/alloc.c).  loc is each value's location for
     * its whole interval, which exits read; cur is where the lowering
     * reads it now: a hold's register inside a hold, else loc. */
    _PyJitLoc *loc;
    _PyJitLoc *cur;
    _PyJitHold *holds;
    uint32_t nholds;
    uint32_t next_hold;     // the lowering's next hold by start
    uint32_t *live;         // the lowering's holds with a register
    int nlive;
    /* The constants (_PyJIT_LOC_CONST) and the labels of those a lowering
     * reads from memory (-1: none) */
    uint64_t *consts;
    int *const_label;
    uint32_t nconsts;
    /* Lazily-allocated constant-pool label for owned-mask tests (-1: unused). */
    int owned_mask_label;
    /* Method-JIT unit-pinned GPR holding the owned-mask constant (0: none, else reg + 1). */
    uint8_t pinned_owned_mask_reg;
    /* 64-bit constants promoted into unused loop GPRs for [loop + 1 .. n]. */
    _PyJitLoopConst loop_consts[_PyJIT_MAX_LOOP_CONSTS];
    uint8_t nloop_consts;
    uint32_t loop_const_mask;
    uint32_t *end;
    uint16_t *uses;
    uint32_t nspills;
    uint32_t loop;
    JitLabel loop_label;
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
    _PyJitRef fused_value;
    int fused_cc;
    /* Linear-trace vs CFG lowering controls: has_facts enables queries into
     * c->facts; linear_fuse enables compare+trace.Guard fusion across k and
     * k + 1; fuse_want lets a CFG driver opt one compare instruction into
     * leaving its result in CPU flags for _PyJitTarget_BranchCond(). */
    uint8_t has_facts;
    uint8_t linear_fuse;
    _PyJitRef fuse_want;
    /* Cross-block stack spill-slot base offset from frame stack pointer */
    uint32_t spill_base_off;
    /* Optional GPR reservation and pinned tstate/frame registers (0: unused;
     * pinned_* holds 1 + hardware GPR) */
    uint32_t reserved_gprs;
    uint8_t pinned_thread;
    uint8_t pinned_frame;
    /* Bounded intra-block 1-entry spill-slot forwarding cache: when
     * scratch_spill_valid is set and c->a.len == scratch_spill_end_len
     * within the same IR/section, scratch_spill_reg still holds the 8-byte
     * word at [sp + scratch_spill_disp] with zero intervening instructions. */
    const _PyJitIR *scratch_spill_ir;
    uint32_t scratch_spill_end_len;
    int32_t scratch_spill_disp;
    uint8_t scratch_spill_reg;
    uint8_t scratch_spill_in_cold;
    uint8_t scratch_spill_valid;
    struct _PyCompiledTrace *trace;
    /* The rest of the trace's block, for the exits' arrays, and the exits
     * it has room for */
    char *pool, *pool_end;
    int max_exits;
    /* What is known of each value, and the instruction being lowered */
    _PyJitFacts facts;
    uint32_t at;
} _PyJitCodegen;

#define _PyTRACE_FAIL(c, ...) \
    do { _PyJitAsm_Error(&(c)->a, __VA_ARGS__); return; } while (0)

/* Whether op lowers to a C call in Py_REF_DEBUG builds (own.Dup / own.Close). */
static inline int
_PyTrace_OpRefDebugCalls(uint16_t op)
{
#ifdef Py_REF_DEBUG
    return op == _PyJIT_OP_own_Dup || op == _PyJIT_OP_own_Close;
#else
    (void)op;
    return 0;
#endif
}

/* A new exit site, at the instruction being lowered, that restores
 * snapshot snap; its number, or 0 after an error */
extern int _PyJitCodegen_NewExit(_PyJitCodegen *c, uint16_t snap);
/* Whether snap is a continuation that reads what its call returned */
extern int _PyJitCodegen_ReturnedCont(const _PyJitIR *ir, uint16_t snap);
/* The moves into the loop's phis at its entry or its backedge */
extern void _PyJitCodegen_MovesToPhis(_PyJitCodegen *c, int backedge);
/* The convention the trace's entry is called in: C for a kernel */
extern const _PyJitAbi *_PyJitCodegen_EntryAbi(const _PyJitCodegen *c);
/* Lower one instruction (CALL or MACHINE, with debug write checks) */
extern void _PyJitCodegen_Lower(_PyJitCodegen *c, _PyJitRef k);
/* Byte-range definite-initialization analysis for trace.Slot: sets bit w of
 * *needs_zero_out when any byte of 8-byte word w in [0, size) is not
 * definitely overwritten before the slot is read, escaped, or observed.
 * Returns 1 if size <= 512 and *needs_zero_out is valid, else 0. */
extern int _PyJitCodegen_SlotZeroMask(const _PyJitIR *ir, _PyJitRef slot_ref,
                                      int64_t size, uint64_t *needs_zero_out);

static inline void
_PyJitCodegen_ClearScratchCache(_PyJitCodegen *c)
{
    c->scratch_spill_valid = 0;
}

/* Look up an active intra-block spill-slot reload cache entry for [sp + disp].
 * Returns 0 on miss, 1 on direct hit (*cached_reg_out usable directly), or 2
 * when *cached_reg_out holds the word and should be moved to requested_scratch. */
static inline int
_PyJitCodegen_LookupScratchSpill(const _PyJitCodegen *c, int32_t disp,
                                 int requested_scratch,
                                 uint32_t scratch_mask,
                                 int *cached_reg_out)
{
    if (!c->scratch_spill_valid ||
        c->scratch_spill_ir != c->ir ||
        c->scratch_spill_in_cold != c->a.in_cold ||
        c->scratch_spill_end_len != c->a.len ||
        c->scratch_spill_disp != disp)
    {
        return 0;
    }
    int cached = (int)c->scratch_spill_reg;
    *cached_reg_out = cached;
    if (cached == requested_scratch ||
        ((scratch_mask & (1u << (unsigned)requested_scratch)) != 0 &&
         (scratch_mask & (1u << (unsigned)cached)) == 0))
    {
        return 1;
    }
    return 2;
}

static inline void
_PyJitCodegen_RecordScratchSpill(_PyJitCodegen *c, int32_t disp, int reg)
{
    c->scratch_spill_ir = c->ir;
    c->scratch_spill_in_cold = c->a.in_cold;
    c->scratch_spill_end_len = c->a.len;
    c->scratch_spill_disp = disp;
    c->scratch_spill_reg = (uint8_t)reg;
    c->scratch_spill_valid = 1;
}

static inline void
_PyJitCodegen_InvalidateScratchSpillReg(_PyJitCodegen *c, int reg)
{
    if (c->scratch_spill_valid && (int)c->scratch_spill_reg == reg) {
        c->scratch_spill_valid = 0;
    }
}

/* ---- Shared target-neutral lowering planners & matchers ---- */

typedef struct {
    uint32_t start_slot;  /* starting 8-byte slot/qword index */
    uint32_t count;       /* number of contiguous 8-byte slots to zero */
} _PyJitZeroRun;

/* Split a 64-bit bitmask of dirty/zero slots in [0, nslots) into contiguous
 * runs, returning the number of runs written (at most max_runs). */
extern int _PyJitCodegen_PlanBitmaskRuns(uint64_t mask, int nslots,
                                         _PyJitZeroRun *runs, int max_runs);

typedef enum {
    _PyJIT_CMP_EQ,
    _PyJIT_CMP_NE,
    _PyJIT_CMP_LT,
    _PyJIT_CMP_LE,
    _PyJIT_CMP_GT,
    _PyJIT_CMP_GE,
    _PyJIT_CMP_LTU,
    _PyJIT_CMP_LEU,
    _PyJIT_CMP_GTU,
    _PyJIT_CMP_GEU,
} _PyJitCmpOp;

typedef enum {
    _PyJIT_SAME_EXACT,     /* known_nonptr(a) || known_nonptr(b): single cmp */
    _PyJIT_SAME_PTR_MASK,  /* known_ptr(a) || known_ptr(b): (a ^ b) & ~1 == 0 */
    _PyJIT_SAME_GENERIC,   /* general branchless pointer-space identity test */
} _PyJitSameStrategy;

typedef enum {
    _PyJIT_COUNT_NONE,
    _PyJIT_COUNT_BARE,
    _PyJIT_COUNT_TAG,
    _PyJIT_COUNT_PRESENT,
    _PyJIT_COUNT_ANY,
} _PyJitCountTest;

typedef enum {
    _PyJIT_FLOPS_ALWAYS_TRUE,    /* both known inline float/int with >=1 float */
    _PyJIT_FLOPS_CHECK_B_NUM,    /* a known float; test b is inline float/int */
    _PyJIT_FLOPS_CHECK_A_NUM,    /* b known float; test a is inline float/int */
    _PyJIT_FLOPS_CHECK_B_FLOAT,  /* a known int; test b is inline float */
    _PyJIT_FLOPS_CHECK_A_FLOAT,  /* b known int; test a is inline float */
    _PyJIT_FLOPS_GENERIC,        /* fall back to generic val.FloatOperands */
} _PyJitFloatOperandsPlan;

/* Check if v is a trace.Const whose signed 64-bit value fits in int32_t. */
static inline int
_PyJitCodegen_ConstImm32(const _PyJitCodegen *c, _PyJitRef v, int32_t *out)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (sp.ins[v].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    int64_t imm = _PyJitV_core_Const_sp(sp, v).value;
    if (imm != (int32_t)imm) {
        return 0;
    }
    if (out != NULL) {
        *out = (int32_t)imm;
    }
    return 1;
}

static inline uint32_t
_PyJitCodegen_NextNonConst(const _PyJitIR *ir, uint32_t p)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t j = p + 1;
    while (j < sp.n && sp.ins[j].op == _PyJIT_OP_core_Const) {
        j++;
    }
    return j;
}

static inline int
_PyJitCodegen_HasHoldBetween(const _PyJitCodegen *c, uint32_t p, uint32_t k)
{
    if (c->nholds == 0) {
        return 0;
    }
    for (uint32_t i = 0; i < c->nholds; i++) {
        const _PyJitHold *h = &c->holds[i];
        if (h->start > k) {
            break;
        }
        if (h->reg >= 0 && h->start > p) {
            return 1;
        }
    }
    return 0;
}

static inline int
_PyJitCodegen_CanFuseSameBool(const _PyJitCodegen *c, _PyJitRef k)
{
    const _PyJitIR *ir = c->ir;
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (c->uses == NULL || c->uses[k] != 1 || c->end[k] >= sp.n) {
        return 0;
    }
    uint32_t nxt = _PyJitCodegen_NextNonConst(ir, k);
    if (nxt != c->end[k] || nxt >= sp.n ||
        _PyJitCodegen_HasHoldBetween(c, k, nxt))
    {
        return 0;
    }
    return _PyJitSimplify_MatchBoolConstCmp(ir, &sp.ins[nxt], k, NULL);
}

static inline int
_PyJitCodegen_CanFuseColdGuard(const _PyJitCodegen *c, _PyJitRef k)
{
    if (_PyTrace_IsStress(c->stress) || !c->linear_fuse ||
        c->uses == NULL || c->uses[k] != 1)
    {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    return (uint32_t)k + 1 < sp.n &&
           sp.ins[k + 1].op == _PyJIT_OP_core_Guard &&
           _PyJitV_core_Guard_sp(sp, k + 1).cond == k;
}

extern _PyJitCmpOp _PyJitCodegen_ReverseCmp(_PyJitCmpOp op);
extern void _PyJitCodegen_CanonicalizeCmp(const _PyJitCodegen *c,
                                          _PyJitRef *a, _PyJitRef *b,
                                          _PyJitCmpOp *op,
                                          int64_t min_imm, int64_t max_imm);
extern int _PyJitCodegen_MatchAndZeroTest(const _PyJitCodegen *c,
                                          _PyJitRef p, int require_imm32,
                                          _PyJitRef *out_src,
                                          uint64_t *out_mask);
extern _PyJitSameStrategy _PyJitCodegen_ClassifyValSame(const _PyJitCodegen *c,
                                                        _PyJitRef k,
                                                        _PyJitRef a,
                                                        _PyJitRef b,
                                                        uint64_t ptr_limit);
extern _PyJitCountTest _PyJitCodegen_CountTestOf(const _PyJitCodegen *c,
                                                 _PyJitRef v);
extern int _PyJitCodegen_MatchScaledPow2(const _PyJitCodegen *c, _PyJitRef v,
                                         int int_shift, int *shift_out);
extern int _PyJitCodegen_MatchScaledShiftCount(const _PyJitCodegen *c,
                                               _PyJitRef v, int int_shift,
                                               int64_t *cnt_out);
extern _PyJitFloatOperandsPlan _PyJitCodegen_PlanFloatOperands(
    const _PyJitCodegen *c, _PyJitRef a, _PyJitRef b,
    uint64_t double_offset, uint64_t int_base);
extern uint32_t _PyJitCodegen_CallerSavedBytes(void);
extern int _PyJitCodegen_PushColdEntry(_PyJitCodegen *c,
                                       const _PyJitColdClose *entry);
extern void _PyJitCodegen_PushColdCall1(_PyJitCodegen *c, int cold, int done,
                                        int arg_reg, const void *fn,
                                        int fail_label);
extern int _PyJitCodegen_CaseExit(_PyJitCodegen *c, _PyJitRef k, int64_t ncase);

/* Query linear-trace facts when populated; a CFG driver with has_facts == 0
 * gets conservative answers without dereferencing c->facts. */
static inline int
_PyJitCodegen_FactHas(const _PyJitCodegen *c, _PyJitRef v, uint32_t bit)
{
    return c->has_facts && _PyJitFacts_Has(&c->facts, v, bit, c->at);
}

static inline int
_PyJitCodegen_Uncounted(const _PyJitCodegen *c, _PyJitRef v)
{
    return c->has_facts ? _PyJitFacts_Uncounted(&c->facts, v, c->at)
                        : (_PyJitIR_Span(c->ir).ins[v].rep != _PyJIT_REP_WORD);
}

/* Shared close-lowering decision for own.Close across trace backends.
 * Decides whether the value is uncounted (skip), creates the post-close
 * finalizer-drain exit if the instruction carries a snapshot, and selects
 * any type-specialized deallocator hint from IR flags or proven type facts. */
typedef struct {
    int exit_index;
    uint8_t skip;
    JitCloseMode mode;
    uint8_t type_hint;
} JitClosePlan;

static inline void
_PyJitColdClose_MarkSafeDealloc(_PyJitColdClose *cc)
{
    cc->close_mode = JIT_CLOSE_SAFE_DEALLOC;
}

static inline JitClosePlan
_PyJitCodegen_PlanClose(_PyJitCodegen *c, _PyJitRef k,
                        const _PyJitIns *ins, _PyJitRef v)
{
    JitClosePlan plan = {
        .exit_index = -1,
        .skip = 0,
        .mode = JIT_CLOSE_DRAINING,
        .type_hint = 0,
    };
    if (_PyJitCodegen_Uncounted(c, v)) {
        plan.skip = 1;
        return plan;
    }
    if (ins->snap != _PyJIT_NO_SNAP) {
        plan.exit_index = _PyJitCodegen_NewExit(c, ins->snap);
        if (c->a.failed) {
            plan.skip = 1;
            return plan;
        }
    }
    plan.mode = _PyJitClose_Mode(ins);
#if defined(Py_REF_DEBUG) || defined(Py_TRACE_REFS)
    (void)k;
#else
    uint8_t typed = _PyJitClose_TypeHint(ins->imm);
    if (typed == 0 && c->has_facts) {
        const void *tp = _PyJitFacts_Type(&c->facts, v, k);
        if (tp == (const void *)&PyTuple_Type) {
            typed = _PyJIT_CLOSE_TYPE_TUPLE;
        }
        else if (tp == (const void *)&PyUnicode_Type) {
            typed = _PyJIT_CLOSE_TYPE_UNICODE;
        }
    }
    plan.type_hint = typed;
#endif
    return plan;
}

/* Whether a flag-producing instruction k may leave its result in CPU flags
 * for the immediately following guard (linear_fuse) or CFG branch
 * (fuse_want == k) instead of materializing a Bool. */
static inline int
_PyJitCodegen_CanFuseCmp(const _PyJitCodegen *c, uint32_t k)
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
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    return c->uses != NULL && c->uses[k] == 1 && k + 1 < sp.n &&
           sp.ins[k + 1].op == _PyJIT_OP_core_Guard &&
           _PyJitV_core_Guard_sp(sp, k + 1).cond == k;
}

/* Match arith.SameBool(bool_ref, 0/1) or arith.{Eq,Ne}(bool_ref, 0/1). */
static inline int
_PyJitCodegen_MatchBoolConstCmp(const _PyJitIR *ir, const _PyJitIns *ins,
                                _PyJitRef bool_ref, int *out_neg)
{
    return _PyJitSimplify_MatchBoolConstCmp(ir, ins, bool_ref, out_neg);
}

static inline int
_PyJitCodegen_PinnedThread(const _PyJitCodegen *c)
{
    return (int)c->pinned_thread - 1;
}

static inline int
_PyJitCodegen_PinnedFrame(const _PyJitCodegen *c)
{
    return (int)c->pinned_frame - 1;
}

/* The offset from the stack pointer of the frame's word at offset at
 * (_PyTRACE_FRAME_*) */
static inline int32_t
_PyJitCodegen_FrameDisp(const _PyJitCodegen *c, int32_t at)
{
    return (int32_t)c->out_bytes + at;
}

static inline int32_t
_PyJitCodegen_SpillDisp(const _PyJitCodegen *c, uint32_t slot)
{
    return _PyJitCodegen_FrameDisp(c, _PyTRACE_FRAME_SPILLS + 8 * (int32_t)slot);
}

/* Word `word` of the result area, as a location: a spill location past the
 * spill slots, which an exit reads as it reads a spill */
static inline _PyJitLoc
_PyJitCodegen_AreaLoc(const _PyJitCodegen *c, int word)
{
    uint32_t base = (c->area_off - (uint32_t)_PyJitCodegen_SpillDisp(c, 0)) / 8;
    return (_PyJitLoc){_PyJIT_LOC_SPILL, 0, (uint16_t)(base + (uint32_t)word)};
}

static inline int
_PyJitCodegen_HasResult(const _PyJitIns *ins)
{
    return ins->rep != _PyJIT_REP_NONE;
}

static inline int
_PyJitCodegen_Class(const _PyJitIR *ir, _PyJitRef v)
{
    return _PyJitIR_Span(ir).ins[v].rep == _PyJIT_REP_F64 ? _PyJIT_FPR : _PyJIT_GPR;
}

static inline _PyJitLoc
_PyJitLoc_Reg(int cls, int reg)
{
    return (_PyJitLoc){cls == _PyJIT_FPR ? _PyJIT_LOC_FPR : _PyJIT_LOC_GPR,
                         (uint8_t)reg, 0};
}

static inline int
_PyJitLoc_Equal(_PyJitLoc a, _PyJitLoc b)
{
    if (a.where != b.where) {
        return 0;
    }
    if (a.where == _PyJIT_LOC_SPILL || a.where == _PyJIT_LOC_ARG ||
        a.where == _PyJIT_LOC_CONST) {
        return a.spill == b.spill;
    }
    return a.reg == b.reg;
}

/* ---- The call sequence ---- */

/* Where one argument of a call comes from */
typedef enum {
    _PyTRACE_SRC_VALUE,     // loc: a value's location (a struct: its address)
    _PyTRACE_SRC_IMM,       // imm
    _PyTRACE_SRC_STACK,     // the word at [sp + imm]
    _PyTRACE_SRC_STACK_ADDR, // sp + imm
} _PyTraceSrc;

typedef struct {
    uint8_t kind;           // _PyTraceSrc
    _PyJitLoc loc;
    int64_t imm;
} _PyTraceCallArg;

/* Call fn, of signature sig, with args, one per argument of sig: classify
 * the call in the C convention, store its stack arguments, move its
 * register arguments, and call.  A result in memory is written where
 * result points, which the call passes (NULL: no such result).  The caller
 * reads the result from the layout's result parts.  -1 after an error */
extern int _PyJitCodegen_Call(_PyJitCodegen *c, const void *fn, const _PyTraceCSig *sig,
                                const _PyTraceCallArg *args, const _PyTraceCallArg *result,
                                _PyTraceCallLayout *layout);
/* The bytes of the outgoing area a call of signature sig and its layout
 * needs */
extern uint32_t _PyJitCodegen_CallArea(const _PyTraceCSig *sig,
                                         const _PyTraceCallLayout *layout);
/* Outgoing stack bytes needed for a direct call.CValue0..4 op, or -1 if
 * op is not a call.CValue* op. */
extern int _PyJitCodegen_CallCValueArea(int op);
/* Emit a direct/indirect METH_VALUE C-call for call.CValue0..4, staging
 * args[0..n-1] in the outgoing area and calling operands[0] directly
 * (rel32 when constant and in reach, else indirect). */
extern int _PyJitCodegen_CallCValue(_PyJitCodegen *c, int op,
                                    const _PyJitRef *operands,
                                    _PyTraceCallLayout *layout);

/* ---- Allocation (Python/jit/target/alloc.c) ---- */

/* The intervals of the trace's values (c->end), their uses (c->uses) and
 * its loop (c->loop) */
extern void _PyJitAlloc_Intervals(_PyJitCodegen *c);
/* Each value's location (c->loc) and the spill slots (c->nspills) */
extern void _PyJitAlloc_Allocate(_PyJitCodegen *c);
/* Same as _PyJitAlloc_Allocate, with optional per-instruction preferred
 * register hints (int8_t[ir->nins], -1 for none) from cross-block carries. */
extern void _PyJitAlloc_AllocateWithHints(_PyJitCodegen *c,
                                            const int8_t *ext_hint);
/* Every destination gets its source's value as it was before any of them
 * (moves is clobbered) */
extern void _PyJitAlloc_ParallelMove(_PyJitCodegen *c, _PyJitMove *moves, int n);
/* Before the lowering at k: end the holds that ended, load those that start
 * (c->cur) */
extern void _PyJitAlloc_Enter(_PyJitCodegen *c, uint32_t k);
/* After a call wrote value k at c->cur[k]: a split value's definition hold
 * is stored to its slot */
extern void _PyJitCodegen_Define(_PyJitCodegen *c, _PyJitRef k);

/* ---- The target (Python/jit/backends/<arch>/) ---- */

extern const _PyJitRegFile _PyJitTarget_Regs[_PyJIT_NCLASSES];

/* What the target declares of a MACHINE op (Python/register_ops/lib/{x64,aarch64}.rop): the fixed registers
 * its lowering writes beyond its result and the scratch registers, and the
 * function that encodes it, its family's */
typedef void (*_PyJitLowerFn)(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins);
typedef struct {
    uint32_t clobbers[_PyJIT_NCLASSES];
    _PyJitLowerFn lower;
} _PyJitTargetRow;

extern const _PyJitTargetRow _PyJitTarget_Rows[_PyJIT_OP_COUNT];
PyAPI_DATA(const _PyJitAbi) _PyJitTarget_CAbi;    // calls to C
extern const _PyJitAbi _PyJitTarget_TailAbi;   // Py_IR_TAIL_CC in this build's form

/* Outgoing call area bytes needed for C signature sig under the target C ABI,
 * or UINT32_MAX if the signature cannot be classified. */
static inline uint32_t
_PyJitCodegen_SigOutBytes(const _PyTraceCSig *sig)
{
    _PyTraceCallLayout layout;
    if (_PyJitAbi_Classify(&_PyJitTarget_CAbi, sig, &layout) < 0) {
        return UINT32_MAX;
    }
    return _PyJitCodegen_CallArea(sig, &layout);
}

/* Move a value of class cls between locations, either of which may be an
 * outgoing slot.  A GPR source of an FPR value is a call's result part: its
 * bits move.  A constant source is loaded. */
extern void _PyJitTarget_Move(_PyJitCodegen *c, _PyJitLoc dst, _PyJitLoc src,
                                int cls);
/* dst (a GPR or an outgoing slot) = imm */
extern void _PyJitTarget_LoadImm(_PyJitCodegen *c, _PyJitLoc dst, int64_t imm);

typedef enum {
    _PyJIT_IMM_INT_BASE,
    _PyJIT_IMM_INDEX_BASE,
    _PyJIT_IMM_DOUBLE_OFFSET,
    _PyJIT_IMM_OWNED_MASK,
    _PyJIT_IMM_NONE,
    _PyJIT_IMM_TRUE,
} _PyJitTagImmKind;

/* If this target materializes tag/singleton constant `kind` as a 64-bit
 * immediate that benefits from loop-invariant GPR promotion, store its raw
 * 64-bit value in *out and return 1; otherwise return 0. */
extern int _PyJitTarget_TagImm(_PyJitTagImmKind kind, uint64_t *out);

/* Return the GPR holding promoted 64-bit constant val inside the hot
 * steady-state loop body, or -1 if not promoted or outside the loop body. */
static inline int
_PyJitCodegen_LoopConstReg(const _PyJitCodegen *c, uint64_t val)
{
    if (c->nloop_consts == 0 || c->a.in_cold ||
        c->loop == UINT32_MAX || c->at <= c->loop)
    {
        return -1;
    }
    for (uint8_t i = 0; i < c->nloop_consts; i++) {
        if (c->loop_consts[i].value == val) {
            return (int)c->loop_consts[i].reg;
        }
    }
    return -1;
}

/* Materialize all promoted loop-constant GPRs right before entering
 * c->loop_label (from trace.Loop or loop reentry). */
static inline void
_PyJitCodegen_EmitLoopConsts(_PyJitCodegen *c)
{
    for (uint8_t i = 0; i < c->nloop_consts; i++) {
        _PyJitTarget_LoadImm(c, _PyJitLoc_Reg(_PyJIT_GPR, c->loop_consts[i].reg),
                             (int64_t)c->loop_consts[i].value);
    }
}
/* dst (a GPR or an outgoing slot) = the stack pointer's word at disp, or its
 * address */
extern void _PyJitTarget_StackWord(_PyJitCodegen *c, _PyJitLoc dst, int32_t disp,
                                     int address);
/* Copy nwords words from the address in ptr, from its word `word` on, to
 * the outgoing slots from slot on */
extern void _PyJitTarget_CopyWords(_PyJitCodegen *c, uint32_t slot, _PyJitLoc ptr,
                                     int word, int nwords);
extern void _PyJitTarget_Jump(_PyJitCodegen *c, int label);
/* Conditional branch on Bool value cond: jump to label if cond is nonzero
 * (on_true != 0) or zero (on_true == 0).  Reuses CPU flags when
 * c->fused_value == cond. */
extern void _PyJitTarget_BranchCond(_PyJitCodegen *c, _PyJitRef cond,
                                      int label, int on_true);
extern void _PyJitTarget_Call(_PyJitCodegen *c, const void *fn);
/* Call the function pointer held in the C ABI's integer return register. */
extern void _PyJitTarget_CallIndirect(_PyJitCodegen *c);
/* Direct rel32 call when fn is within reach of the JIT reservation, else
 * load fn into the return register and emit an indirect call. */
extern void _PyJitTarget_CallDirectOrIndirect(_PyJitCodegen *c, const void *fn);
/* The result area's word where an assert build saves the honesty scope that
 * a call's replaces (two words), past the three a call uses. */
#define _PyTRACE_SCOPE_WORD 3

#ifdef Py_HONESTY_SCOPES
/* An extern call's honesty scope (pycore_honesty.h) around it, using only a
 * target scratch register: the scope it replaces is saved at [sp + save],
 * two words */
extern void _PyJitTarget_ScopeEnter(_PyJitCodegen *c, uint8_t forbid, const char *name,
                                      int32_t save);
extern void _PyJitTarget_ScopeLeave(_PyJitCodegen *c, int32_t save);

static inline uint32_t
_PyJitCodegen_HonestyAreaBytes(const _PyJitOpInfo *info)
{
    return (info->scope & _PyTRACE_SCOPED) ? 8u * (_PyTRACE_SCOPE_WORD + 2) : 0;
}

static inline void
_PyJitCodegen_EmitHonestyEnter(_PyJitCodegen *c, const _PyJitOpInfo *info)
{
    if (info->scope & _PyTRACE_SCOPED) {
        int32_t save = (int32_t)c->area_off + 8 * _PyTRACE_SCOPE_WORD;
        _PyJitTarget_ScopeEnter(c, info->scope & ~_PyTRACE_SCOPED, info->name, save);
    }
}

static inline void
_PyJitCodegen_EmitHonestyLeave(_PyJitCodegen *c, const _PyJitOpInfo *info)
{
    if (info->scope & _PyTRACE_SCOPED) {
        int32_t save = (int32_t)c->area_off + 8 * _PyTRACE_SCOPE_WORD;
        _PyJitTarget_ScopeLeave(c, save);
    }
}
#else
static inline uint32_t
_PyJitCodegen_HonestyAreaBytes(const _PyJitOpInfo *info)
{
    (void)info;
    return 0;
}

static inline void
_PyJitCodegen_EmitHonestyEnter(_PyJitCodegen *c, const _PyJitOpInfo *info)
{
    (void)c;
    (void)info;
}

static inline void
_PyJitCodegen_EmitHonestyLeave(_PyJitCodegen *c, const _PyJitOpInfo *info)
{
    (void)c;
    (void)info;
}
#endif
/* After a call of a row: go to label when test t of the part at `at` (a
 * register, or a word of the result area) holds (holds 1) or fails (holds
 * 0); an INDEX test compares with ncase */
extern void _PyJitTarget_Test(_PyJitCodegen *c, const _PyTraceCTest *t, _PyJitLoc at,
                                int ncase, int holds, int label);
/* dst = the part at src, of class cls, extended from width bytes */
extern void _PyJitTarget_MovePart(_PyJitCodegen *c, _PyJitLoc dst, _PyJitLoc src,
                                    int cls, int width, int is_signed);
/* The stress modes' test before exit number exit */
extern void _PyJitTarget_StressCheck(_PyJitCodegen *c, int exit);
/* Target-neutral integer comparison lowering plan shared by x86-64 and AArch64. */
typedef struct {
    _PyJitRef a;
    _PyJitRef b;
    int cmp;               /* _PyJIT_CMP_EQ / NE / LT / LE / LTU */
    uint8_t bool_fusible;  /* 1 for Eq/Ne which may fuse with a preceding Bool op */
} _PyJitComparePlan;

/* Decode an integer comparison op into a target-neutral plan; returns 1 on
 * match, 0 if ins->op is not a comparison op. */
extern int _PyJitTarget_PlanCompare(const _PyJitIR *ir, _PyJitRef k,
                                    const _PyJitIns *ins,
                                    _PyJitComparePlan *out);

/* Offsets produced by the architecture-specific close-stub emitter inside a
 * single shared executable block (target/lower_plan.c). */
typedef struct {
    uint32_t off_trace_generic;
    uint32_t off_trace_tuple;
    uint32_t off_trace_unicode;
    uint32_t off_leaf_tuple;
    uint32_t off_leaf_unicode;
    int have_fl;
} _PyJitCloseStubOffsets;

/* Backend hook: emit the shared trace dealloc trampolines and typed freelist
 * close stubs into assembler `a` and populate `out`. */
extern void _PyJitTarget_EmitCloseStubs(_PyJitAsm *a,
                                        _PyJitCloseStubOffsets *out);

/* Target-neutral lookup for shared typed freelist close stubs and trace
 * dealloc trampolines (lazy-initialized once under mutex in lower_plan.c). */
extern const void *_PyJitTarget_GetTypedCloseStub(uint8_t typed);
extern const void *_PyJitTarget_GetDeallocTrampoline(uint8_t typed);

/* A MACHINE op */
extern void _PyJitTarget_Lower(_PyJitCodegen *c, _PyJitRef k);
/* Optional target-specific inline lowering of a generator-classified CALL op
 * (_PyJitInlineCallKind in generated_jit_ops.h); returns 1 if handled. */
extern int _PyJitTarget_TryLowerCall(_PyJitCodegen *c, _PyJitRef k,
                                       const _PyJitIns *ins,
                                       _PyJitInlineCallKind kind);
/* One pass of a root's loop header */
extern void _PyJitTarget_CountPass(_PyJitCodegen *c);
extern void _PyJitTarget_Prologue(_PyJitCodegen *c);
extern void _PyJitTarget_BeginCold(_PyJitCodegen *c);
extern void _PyJitTarget_ColdClose(_PyJitCodegen *c, const _PyJitColdClose *cc);
/* An exit's stub: record its number and go to the handler */
extern void _PyJitTarget_ExitStub(_PyJitCodegen *c, int exit, JitLabel handler);
extern void _PyJitTarget_ExitHandler(_PyJitCodegen *c);
/* The constants the code reads from memory, after the exits */
extern void _PyJitTarget_Constants(_PyJitCodegen *c);

/* ---- Target-agnostic traits, runtime close helpers, and code patching ---- */

/* Hardware register numbers pinned to invariant (tstate, frame) across
 * compiled Method-JIT and Trace-JIT units. */
extern int _PyJitTarget_PinnedThreadReg(void);
extern int _PyJitTarget_PinnedFrameReg(void);

/* Bitmask of allocatable GPRs that entry_abi preserves (pushed by prologue). */
extern uint32_t _PyJitTarget_SavedRegs(const _PyJitAbi *entry_abi);

/* Cached target CPU feature check: non-zero if SSE4.1 (roundsd) is available. */
extern int _PyJitTarget_HasSse41(void);

/* External entry and internal gate diversion.  Returns 0 on success, -1 if
 * dest_code is out of reach or memory cannot be patched.  The *Unsealed
 * variants write directly into a code block already unsealed by the caller. */
extern int _PyJitTarget_DivertEntry(void *entry_code,
                                    const void *dest_code) JIT_MUST_USE;
extern int _PyJitTarget_DivertEntryUnsealed(void *entry_code,
                                            const void *dest_code) JIT_MUST_USE;
extern int _PyJitTarget_DivertGate(void *gate_code,
                                   const void *dest_code) JIT_MUST_USE;
extern int _PyJitTarget_DivertGateUnsealed(void *gate_code,
                                           const void *dest_code) JIT_MUST_USE;
extern int _PyJitTarget_IsEntryDiverted(const void *entry_code, const void *dest_code);

/* Backedge OSR site save, link, and unlink. */
extern int _PyJitTarget_SaveOsrSite(void *jump_slot, void *gate_slot,
                                    _PyJitPatchSaved *saved);
extern int _PyJitTarget_LinkOsrSite(void *jump_slot, void *gate_slot,
                                    void *trampoline,
                                    const void *target) JIT_MUST_USE;
extern void _PyJitTarget_UnlinkOsrSite(void *jump_slot, void *gate_slot,
                                       const _PyJitPatchSaved *saved);
extern int _PyJitTarget_TryUnlinkOsrSite(void *jump_slot, void *gate_slot,
                                         const _PyJitPatchSaved *saved);
extern int _PyJitTarget_BypassOsrGate(void *gate_slot,
                                      const void *bypass) JIT_MUST_USE;
extern void _PyJitTarget_RestoreOsrGate(void *gate_slot,
                                        const _PyJitPatchSaved *saved);

/* One-shot test entry arming and restoration. */
extern int _PyJitTarget_ArmTestEntry(void *entry_code, const void *target,
                                     _PyJitPatchSaved *saved) JIT_MUST_USE;
extern void _PyJitTarget_RestorePatch(void *entry_code,
                                      const _PyJitPatchSaved *saved);
extern int _PyJitTarget_TryRestorePatch(void *entry_code,
                                        const _PyJitPatchSaved *saved);

/* Shared runtime close/dealloc/drain helpers called from JIT generated code
 * (defined in Python/jit/trace/exit.c). */
extern void _PyJit_DeallocAndDrain(PyThreadState *tstate, PyObject *op);
extern void _PyJit_DeallocNoDrain(PyThreadState *tstate, PyObject *op);
#ifdef Py_REF_DEBUG
extern void _PyJit_RefCloseAndDrain(PyThreadState *tstate, uint64_t word);
extern void _PyJit_RefCloseNoDrain(PyThreadState *tstate, uint64_t word);
#endif
extern void _PyJit_DrainFinalizers(PyThreadState *tstate);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_TARGET_API_TARGET_H */
