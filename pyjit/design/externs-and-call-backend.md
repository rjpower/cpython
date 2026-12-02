# Externs and the call backend

This note is the stage-3 design. It covers native functions that every tier
calls (*externs*), what such a call may do to a trace (*re-entry classes*),
the trace backend that calls them, and the binding of builtins to them. The
backend part answers one question: where the trace backend's calling
convention and register manager are, how they are abstracted, and what in
them is x86-64 specific.

Code paths are relative to the integration worktree at `c3d1702aaf4`.
Evidence paths are relative to the build directory's
`pyjit-link-wave1/register-semantics59/tj95`
(`../tj94/...` is the previous round's directory). `jit.md` is
`pyjit/design/jit.md`. Statements about LuaJIT, V8, Win64 and AAPCS64 are
from memory and marked *(memory)*. Gains are marked *estimate* unless
measured. Counts of rows and conventions come from
`Python/generated_trace_ops.c.h` (`bx/tools/copies.py`).

## Summary

- **The backend was one x86-64 file.** `Python/trace_x64.c` (2,997
  lines) held a target-neutral allocator and exit description, a SysV call
  sequence, the encoder and instruction selection. The allocator gave each
  value one location for its whole life and spilled every double that
  crossed a call. Calls went through generated C copies that returned
  `{case, payload}` in `rax:rdx`. The ABI was written in about a dozen
  places, two of them outside that file.
- **Only the trace backend writes an ABI by hand**, two of them: the C
  convention for its calls, and the tail-call form for its entry and exits.
- **The split.** `trace_backend.c` (the driver, the frame, the call
  sequence, exits, placement), `trace_alloc.c` (liveness and the
  constrained linear scan), `trace_abi.c` (the ABI classifier) and
  `trace_x64.c` (the register file, the ABI tables, operand constraints, the
  encoder, instruction selection), with one interface header,
  `pycore_trace_target.h`. One target is compiled per build, so the
  interface is plain functions and tables, not a vtable.
- **The calling-convention layer.** The generator writes each extern's C
  signature into the op table from the function that prints its C
  prototype. A classifier maps the signature, under an ABI table, to
  locations: registers, outgoing stack slots, structs by value and memory
  results. SysV x86-64 is the only C table; the tail-call form is a second.
  The exit handler and the runtime helpers use the same sequence.
- **The register manager.** Each machine-lowered op declares its operand
  constraints and clobbers, and an assert build checks that a lowering
  writes only what it declares. Constants are rematerialized. A value that
  crosses a call takes a callee-saved register of its class; otherwise it is
  stored once at its definition and held in a register only within each
  call-free stretch that uses it. Exits read such a value from its slot, so
  each value keeps one exit location. The allocator stays linear.
- **Externs.** One declaration form, with no marker for opaque calls. A
  trace calls the extern's C symbol directly, for all 279 called rows, and
  tests the declared outcome on the result at its declared width. No copy
  remains. Materialization (flushes, window stores, queue tests) is one step
  of the log compiler, keyed by a generated re-entry class.
- **Bindings.** Builtins only: `Python/bltinmodule.rop` binds `len`,
  `isinstance` (true case only), `abs` and two-argument `min` and `max`. A
  builtin's C wrapper forwards to the bound body. `math` and extension
  modules have a described place and are not built.
- **Migration.** Eight steps in stage 3, the register manager included;
  the first seven are built and step 8, the bindings, is the plan.
  Every step is checked by a sample that runs in about half an hour (§7);
  the full suites run once, at the stage's join. Minor code differences are
  acceptable.

## 1. The backend before the split

Line numbers in this section are those of `trace_x64.c` before the split.

### 1.1 What is neutral and what is not

| Part | Lines in `trace_x64.c` | Nature |
|---|---|---|
| Register names, pools, argument lists | 54-79 | x86-64; SysV (`SYSV_ARGS`, `CALLER_SAVED_GPRS`, `CALLEE_SAVED`); the tail form (`TAIL_ARGS`) |
| Buffer, labels, fixups, CFI rows | 81-266 | neutral, except that a fixup is a rel32 field |
| Encoder | 268-528 | x86-64 |
| Locations, `use_gpr`, `def_reg`, `move_loc` | 530-635 | neutral in shape; r10, r11, xmm14, xmm15 as scratch |
| Parallel moves | 637-686 | neutral; a cycle parks in r11 or xmm15 |
| Liveness (`intervals`) | 729-791 | neutral |
| Linear scan (`allocate`) | 793-934 | neutral algorithm with SysV facts in it |
| Exit sites, stress checks | 936-989 | neutral sites; x86-64 checks |
| Instruction selection (`lower_*`) | 991-2461 | x86-64 |
| `save_caller_saved`, `lower_call` | 1245-1268, 1344-1404 | SysV |
| Prologue, epilogue, exit stubs and handler | 2463-2564 | x86-64 and the tail form |
| Unwind rows (`write_frame`) | 2566-2593 | neutral glue over `jit_unwind.c` |
| Exit metadata, the trace's block, placement, the driver | 2595-2995 | neutral, except the frame's alignment (2944-2948) and rel32 resolution (2809-2821) |

About 1,000 of the 2,997 lines are target-neutral; they live in an x86-64
file because there has been one target.

### 1.2 The allocator

- **A forward linear scan** (Poletto and Sarkar) over SSA order (793-934).
  An interval runs from the definition to the last use or snapshot
  reference; a value defined before the loop and used in it lives to the
  backedge (729-791).
- **One location per interval**: a register or a spill slot for the value's
  whole life (9-14). Nothing is split.
- **Pools**: twelve GPRs and fourteen XMM registers (62-64); r10, r11, xmm14
  and xmm15 are the emitter's scratch; rsp and rbp are reserved.
- **Calls.** A GPR value whose interval crosses a call takes a callee-saved
  register or a slot (867, 881). A double that crosses a call gets no
  register (871) and is spilled for its whole life (887), because SysV has
  no callee-saved XMM register; every use reloads it into scratch
  (`use_xmm`, 557-567). The tracing analysis counts 178 spill accesses per
  nbody pair (`../tj94/pa/report.md` §1.1).
- **Pressure.** When no register is free, the active interval that ends
  last gives up its register and is spilled for its whole life (888-911).
- **Constants** are values with intervals. `lower_const` materializes one
  at its definition into its register or slot (1459-1482), and a constant
  defined before the loop holds that place through the loop (784-790). So
  nbody's type-pointer compare reads `0x1a0(%rsp)` every iteration
  (`../tj94/pa/report.md` §1.1). Only a use of a constant that fits in 32
  bits becomes an immediate (`const_imm32`, 1018-1030).
- **No constraints.** No op can ask for a fixed register. `idiv` and
  variable shifts shuffle with `xchg` and `push` inside their lowering
  (1072-1083, 1802-1815, 1916-1929). The `push` at 1807 and 1916 moves rsp
  without a CFI row, so an unwinder is 8 bytes off for a few instructions.
- **No hints.** A call's arguments always go through a parallel move (1371)
  and its result is copied out of rdx (1396-1403). A result never shares an
  operand's register (797), which costs a `mov` before most two-address
  instructions (`alu`, 1035-1059).
- **Cost.** Linear: the active set is bounded by the register count, and
  spilled intervals expire through buckets by end position (807-860).

### 1.3 Calls

- **The copy.** Every row that is not machine-lowered is called through
  `_PyTraceRow_N`, a `Py_NO_INLINE` C function of the row's C parameters. It
  calls the row's C symbol, tests the C result by the row's convention and
  returns `_PyTraceRet {index, payload}` (`Include/internal/pycore_trace_ir.h`:
  145-148; `Tools/cases_generator/rop_trace_ops.py`:487-592).
- **The call site** (`lower_call`, 1344-1404): doubles go to xmm0 and up,
  everything else to `rdi, rsi, rdx, rcx, r8, r9` (1354-1362); then a
  parallel move, `call rel32` (1372), `cmp rax, case` (1375), a call to
  `_PyTrace_DropPayload` when an unfollowed case's payload is an owner
  (1382-1390), and the payload from rdx, through `movq` for a double
  (1396-1403). A typed call thus costs two calls, the outcome test twice,
  and a trip of every double through an integer register.
- **Six integer arguments.** A row with more is refused (1356). The op table
  marks 10 such rows as called (`super_lookup*`, `super_method*`,
  `push_python_ex`, `call_native_observed_ex`), so their loops never
  compile. The count of double arguments is not checked (1359); no row has
  more than two.
- **Reach.** A call is a rel32 fixup (462-467), and placement refuses a
  target out of reach (2809-2818). Code memory lies within 2 GiB of
  libpython's text (`Python/jit_memory.c`:16-19), so every runtime target
  reaches. jit.md §6.10 says traces call through the support image's PLT when
  out of reach; the backend has no such path.

### 1.4 Exits

A guard jumps to a stub that stores its exit number at `[rsp + 16]` and
jumps to the trace's handler (2511-2522). The handler stores all 16 GPRs and
16 XMM registers in the exit state on the trace's frame, calls
`_PyTrace_Exit` with five arguments placed by hand in `rdi..r8`, and
tail-calls what it returns (2533-2563). `_PyTrace_Exit` reads each value by
its `_PyTraceLoc`, a saved register or a spill slot
(`Python/trace_exit.c`:47-58). Each exit carries its own copy of the
locations of its homes, frames, releases and continuation values
(`exit_infos`, 2700-2741).

### 1.5 Where the ABI is implicit

1. The argument registers and the six-argument limit (67, 1356).
2. The callee-saved set as a macro (63), the caller-saved set as a list
   (65), and "every XMM register is clobbered" as the `!crosses` test (871,
   887).
3. The copies' return in `rax:rdx` (1375, 1396), and the exit's reading of
   a returned continuation from `gpr[0]` and `gpr[2]`, which are rax and rdx
   by hardware number (`Python/trace_exit.c`:147-148).
4. The exit state: `gpr[16]` and `xmm[16]` by hardware number
   (`Include/internal/pycore_trace.h`:691-698).
5. The backend's own calls: `_PyTrace_Exit` (2546-2551), `_PyTrace_Dealloc`
   with a hand-written save of every caller-saved register (1245-1268,
   1332-1336), `_PyTrace_DropPayload` (1385-1388), and under `Py_REF_DEBUG`
   `_PyTrace_RefDup` and `_PyTrace_RefClose` (1279-1283, 1305-1306).
6. The tail form's argument registers and saved set (69-74, 2465-2469,
   2489-2490, 2552-2558).
7. The frame: tstate at `[rsp]`, the frame at `[rsp + 8]`, the exit number
   at `[rsp + 16]`, spills from 32 (20-26, 155), 16-byte alignment at calls
   (2944-2948).
8. The unwind rows name registers by hardware number (2480), where DWARF
   numbers them differently (`Include/internal/pycore_jit_unwind.h`:47-52).
   The two agree for rbx and r12-r15, the only registers pushed, so the
   frame is right by coincidence.
9. Narrow results. The copies normalize every C result, so the trace never
   sees a `bool` in `al` with undefined upper bits. 130 of the 273 called
   rows return `bool` or `int`.

### 1.6 Which tiers write an ABI by hand

- **The interpreter** is C. Its arms are functions in `Py_IR_TAIL_CC`, whose
  form the compiler chooses (`Python/ceval_tail.h`:55-70).
- **The baseline's stencils** are the arms compiled again by the C compiler
  (`Tools/jit/stencils.py`:1-18). Their target-specific part is the object
  format and the relocation kinds the reader accepts (50-67); no calling
  convention is written by hand.
- **The trace backend** writes two: the C convention at every call, and the
  tail form at its entry (2488-2490) and at the handler's tail call
  (2552-2558), which must match the form the compiler chose for the
  interpreter (`_Py_IR_TAIL_FORM`).

Only the trace backend needs a hand-written ABI. The JIT is gated to Linux
x86-64 (`Include/internal/pycore_jit_memory.h`:30-34), and `jit_unwind.c`
already has an AArch64 branch (82-100).

## 2. The target split

### 2.1 What is neutral and what is per target

| Target-neutral | Per target |
|---|---|
| The IR, the passes, the fact analysis | The register file: classes, allocatable set, scratch, DWARF numbers |
| Liveness and the allocator's algorithm | Operand constraints and clobbers of each machine-lowered op |
| The ABI classifier's algorithm | The ABI tables: SysV x86-64 for C calls, and the tail form |
| The call-lowering sequence | The call instruction |
| Parallel moves | The encoder |
| Exit sites, snapshots, the exit description, `_PyTrace_Exit` | Instruction selection for the `MACHINE` ops |
| The frame's layout from the target's numbers | Prologue, epilogue, exit stub, exit handler |
| Labels, fixups and placement | Fixup kinds and patching |
| CFI rows and their DWARF encoding | The CIE's initial rules; the rows a prologue emits |
| | The sizes of the exit state's register arrays |

### 2.2 Files

The seams follow what changes together: allocation policy, ABIs,
instructions, and the trace's frame and exits.

| File | Holds | From |
|---|---|---|
| `Python/trace_backend.c` | `_PyTrace_Compile`; the frame layout; the lowering loop; the call sequence (§5.4); exit sites and metadata; cold paths; the trace's block; placement | `trace_x64.c` 81-266, 936-989, 1344-1404, 2595-2995 |
| `Python/trace_alloc.c` | liveness, constants, holds, the constrained scan, hints, parallel moves | `trace_x64.c` 530-934 |
| `Python/trace_abi.c` | `_PyTraceAbi_Classify`; the test externs that `test_trace_abi` calls | new |
| `Python/trace_x64.c` | the register file; the SysV and tail ABI tables; the constraints table; the encoder; instruction selection; prologue, stubs, handler; patching | the rest |
| `Include/internal/pycore_trace_target.h` | the interface | new |

`trace_x64.c` keeps about 2,700 lines, the constraint table and encoder among them. `trace_exit.c` stays neutral and
reads the exit state's sizes from the header.

The interface is shaped so that a port adds a target file and an ABI table,
and the ABI fields it needs, such as Win64's shadow space or AAPCS64's
partial preservation of d8-d15 *(memory)*. No other table is written before
a port starts.

### 2.3 The interface

```c
/* Include/internal/pycore_trace_target.h */
typedef enum { _PyTRACE_GPR, _PyTRACE_FPR, _PyTRACE_NCLASSES } _PyTraceClass;

typedef struct {                /* one class, numbered by hardware number */
    uint8_t nregs;
    uint32_t allocatable;       // the scan takes the C ABI's caller-saved ones first, by number
    uint32_t scratch;           // the emitter's own: any lowering may write them
    uint8_t cycle;              // the scratch register a parallel move parks a cycle in
    const uint8_t *dwarf;       // DWARF column of each register
} _PyTraceRegFile;

typedef struct {                /* a calling convention (SysV rules) */
    uint8_t nargs[_PyTRACE_NCLASSES];
    const uint8_t *args[_PyTRACE_NCLASSES];     // argument registers in order
    const uint8_t *results[_PyTRACE_NCLASSES];  // two per class
    uint32_t preserved[_PyTRACE_NCLASSES];      // callee-saved
    uint8_t stack_align;
} _PyTraceAbi;

/* pycore_trace_ir.h: an extern's C signature, generated (§3.1) */
typedef struct {
    uint8_t kind, width, is_signed;   // INT, PTR, F64 or AGG
    uint16_t size;                    // an AGG: bytes
    uint8_t f64_words;                // an AGG: bit k set when eightbyte k holds only doubles
} _PyTraceCScalar;
typedef struct {
    uint8_t nargs;                    // at most _PyTRACE_MAX_C_ARGS (8)
    uint8_t nresult;                  // 0 void, 1 a scalar, 2 or 3 the words of a struct
    _PyTraceCScalar result[3];
    _PyTraceCScalar args[_PyTRACE_MAX_C_ARGS];
} _PyTraceCSig;

typedef struct {                /* where one part of an argument or result travels */
    _PyTraceLoc at;             // a register, or _PyTRACE_LOC_ARG: [sp + 8 * at.spill]
    uint8_t cls, width, is_signed;
    uint8_t arg;                // the signature's argument it is of
    uint8_t word;               // its first eightbyte in that argument
    uint8_t words;              // 1, or an aggregate's slots in the outgoing area
} _PyTraceCPart;

typedef struct {
    uint8_t nparts;             // one part per scalar, and per eightbyte of an aggregate in registers
    _PyTraceCPart args[_PyTRACE_MAX_C_PARTS];
    uint8_t nresult;
    _PyTraceCPart result[3];
    uint8_t result_in_memory;   // through a pointer, the first integer argument
    uint16_t nslots;            // the outgoing slots the arguments take
    uint16_t stack_bytes;       // nslots' bytes, rounded to the alignment
} _PyTraceCallLayout;

/* trace_abi.c: -1 for a signature abi cannot pass (varargs, too many parts) */
extern int _PyTraceAbi_Classify(const _PyTraceAbi *abi, const _PyTraceCSig *sig,
                                _PyTraceCallLayout *out);

/* The call sequence, trace_backend.c (§5.4) */
typedef struct {                /* where one argument's value comes from */
    uint8_t kind;               // VALUE (loc: a value's location), IMM, STACK, STACK_ADDR
    _PyTraceLoc loc;
    int64_t imm;                // IMM: the value; STACK*: the offset from sp
} _PyTraceCallArg;
extern int _PyTraceCodegen_Call(_PyTraceCodegen *c, const void *fn, const _PyTraceCSig *sig,
                                const _PyTraceCallArg *args, const _PyTraceCallArg *result,
                                _PyTraceCallLayout *layout);

enum { _PyTRACE_IN_NONE, _PyTRACE_IN_REG, _PyTRACE_IN_ANY };    /* operand policies (§4.1) */
typedef struct {                /* one row per MACHINE op */
    uint8_t declared, in, reuse, flags;         // flags: PHIS, CALL, LEAVES
    uint32_t clobbers[_PyTRACE_NCLASSES];       // fixed registers it writes
} _PyTraceConstraint;

/* The target: trace_x64.c */
extern const _PyTraceRegFile _PyTraceTarget_Regs[_PyTRACE_NCLASSES];
extern const _PyTraceAbi _PyTraceTarget_CAbi;      // calls to C
extern const _PyTraceAbi _PyTraceTarget_TailAbi;   // Py_IR_TAIL_CC in this build's form
extern const _PyTraceConstraint _PyTraceTarget_Constraints[_PyTRACE_OP_COUNT];
void _PyTraceTarget_Move(_PyTraceCodegen *c, _PyTraceLoc dst, _PyTraceLoc src, int cls);
void _PyTraceTarget_Call(_PyTraceCodegen *c, const void *fn);
void _PyTraceTarget_Test(_PyTraceCodegen *c, const _PyTraceCTest *t, _PyTraceLoc at,
                         int ncase, int holds, int label);   // an outcome test (§5.6)
void _PyTraceTarget_Lower(_PyTraceCodegen *c, _PyTraceRef k);       // a MACHINE op
void _PyTraceTarget_Prologue(_PyTraceCodegen *c);
void _PyTraceTarget_ExitStub(_PyTraceCodegen *c, int exit, int handler);
void _PyTraceTarget_ExitHandler(_PyTraceCodegen *c);
int _PyTraceTarget_Patch(uint8_t *code, const _PyTraceFixup *f, uintptr_t target);
```

The target also provides what the neutral driver needs beyond these:
`LoadImm`, `StackWord`, `CopyWords` and `MovePart` for the call sequence,
`ScopeEnter` and `ScopeLeave` for honesty scopes in assert builds, `Jump`
for the backedge, `CountPass` for a peeled header's count, `StressCheck`
for the stress modes, `ColdClose` for the cold paths and `Constants` for
the pool after the exits.

- `_PyTraceCodegen` is the neutral half of the `compiler` struct (107-153):
  buffer, labels, fixups, CFI rows, exit sites, cold paths, locations and
  the frame layout.
- `_PyTraceLoc` has `_PyTRACE_LOC_CONST` (an exit reads a constant from
  the trace's constant table, §4.3) and `_PyTRACE_LOC_ARG` (call layouts
  only). `_PyTRACE_LOC_FPR` names a floating-point register.
- The exit state's arrays become `gpr[_PyTRACE_TARGET_NGPR]` and
  `fpr[_PyTRACE_TARGET_NFPR]` (16 and 16 on x86-64). A returned continuation
  records where each of the call's six result parts is (`parts`, §5.4) and
  which op was called (`call_op`) in `_PyTraceExitCont`; `trace_exit.c`
  decodes them with `_PyTrace_CallOutcome` and names no register.

## 3. The calling-convention layer

### 3.1 From an extern to a signature

One function, `c_signature(extern)`, returns every extern's C parameter and
result types. From its result the generator prints both the C prototype and
the op table's `_PyTraceCSig`, the signature of the extern's own symbol,
mapping C types with one table:

| C type | Scalar |
|---|---|
| `int64_t`, `uint64_t`, `Py_ssize_t`, `size_t` | INT 8 |
| `int`, `int32_t`, `uint32_t` | INT 4 |
| `uint16_t` | INT 2 |
| `bool`, `uint8_t` | INT 1 |
| a pointer | PTR 8 |
| `double` | F64 8 |
| `PyValue`, `PyValueBorrow` (`Include/pytypedefs.h`:21, 26) | INT 8: a struct of one `uintptr_t` |
| `case_payload`, `{int64_t index; T payload;}` | a pair: INT 8 and T |
| `_PyStatusValue`, `{int status; PyValue value;}` | a pair: INT 4 and INT 8 |
| `_PyRopItems` (`Include/internal/pycore_rop_rows.h`:146-150) | three words: a memory result (§5.5) |
| a recipe struct by value | AGG: `sizeof(T)` and its double-only words (§5.5) |

Static asserts in the generated header check each struct the table names:
`sizeof`, the second member at offset 8, one word for `PyValue` and
`PyValueBorrow`, and each recipe's size and member classes.

### 3.2 Classification per DSL type

| DSL type | SysV x86-64 |
|---|---|
| `I64`, `Size`, `Scaled51`, `Ptr<L>`, `Obj<L>`, `Thread`, `Frame`, `Args`, `B`, `O` | next of rdi, rsi, rdx, rcx, r8, r9 |
| `Bool`, `I32` | the same; callees assume a `bool` extended to 32 bits *(memory)* |
| `F64` | next of xmm0-xmm7 |
| `Span<B>`, `Span<O>` | two arguments: pointer, size |
| a struct by value | up to two words, when the registers of both classes it needs are free: one part per eightbyte, by class; otherwise, and when larger, all its words go to the outgoing area and no later eightbyte backfills (later scalars may still use registers) |
| one scalar result | rax, or xmm0 |
| `case_payload`, integer payload | rax:rdx |
| `case_payload`, `F64` payload | rax:xmm0 |
| a result of more than two words | memory: the address of the result area is the first integer argument |
| `Err`, tokens, tickets | nothing |

Ownership does not change classification: `B` and `O` are both one word. A
trace's `BOOL` is 0 or 1 in a whole register and an `I32` operand is the low
half of an `I64`, so neither needs an extension before a call.

### 3.3 Stack arguments and alignment

- Arguments past the registers, and structs that the classifier puts in
  memory, go in 8-byte slots, in order, at `[rsp + 8 * i]` at the call. An
  aggregate takes `words` consecutive slots.
- The register eightbytes of an aggregate are copied to a staging area that
  follows the stack arguments, so loading them after the parallel move
  loses no register source (§5.4).
- The outgoing area lies at the bottom of the trace's frame. Its size is the
  largest area (stack arguments plus staging) of the trace's calls, rounded
  to 16, from one linear pre-pass over the called ops; the frame's other
  offsets move up by it. A trace with no stack arguments has an area of
  size 0.
- rsp stays 16-byte aligned from the prologue to every call (2944-2948). With
  fixed-register constraints (§4.6) no code pushes inside the body.
- Variadic signatures are refused; no extern is variadic.

### 3.4 Results

- A scalar result's width is part of its layout. The upper 56 bits of a
  `bool` result and the upper 32 of an `int` are undefined, so the outcome
  test reads `al` or `eax` (§5.6), and a kept payload of rep `BOOL` or `I64`
  is extended once.
- A pair comes back in two registers. A larger result is written through the
  address of the result area (§5.4) that the call passes as its first
  integer argument, and the parts are loads from it.
- A call's result values prefer the layout's result registers (§4.6), so
  most calls need no result move.

### 3.5 Clobbers

A call clobbers `allocatable & ~preserved` in each class, the scratch
registers and the flags: on SysV, rax, rcx, rdx, rsi, rdi, r8-r11 and every
XMM register. The allocator reads this from `preserved`, not from code.

### 3.6 The tail form and the exit handler

- **The tail form is a second ABI table.** `_PyTraceTarget_TailAbi` has the
  four argument registers of `Py_IR_TAIL_CC` in the build's form
  (`ceval_tail.h`:55-70): r12-r15 under `preserve_none`, rdi, rsi, rdx and rcx
  under `no_callee_saved_registers` and SysV. Its `preserved` set is empty in
  the first two forms and SysV's in the third.
- **The prologue** saves `TailAbi.preserved ∩ allocatable` and reads its two
  arguments from `TailAbi.args`, in place of `saves_registers` (2465-2469):
  five pushes in the SysV form, none under gcc 15's form. A kernel, which C
  calls, uses `CAbi`.
- **The exit handler** calls `_PyTrace_Exit` through the call sequence with
  its fixed signature (four pointers and the exit number), then places
  tstate, `out_frame`, `out_next` and `out_word` in `TailAbi.args`. The
  runtime helpers (`_PyTrace_Dealloc`, `_PyTrace_DropPayload`,
  `_PyTrace_RefDup`, `_PyTrace_RefClose`) are called the same way. No call
  in the backend names an argument register.
- **A cold close** saves only the caller-saved registers live at its site,
  which the allocator records (1245-1268).

### 3.7 Agreement by construction

The prototype and the signature are printed from one `c_signature` result.
The C compiler checks each definition against the prototype, and the static
asserts check the struct layouts, so the compiler and the classifier read
one description of each call.

## 4. The register manager

### 4.1 Constraints

Each `MACHINE` op has a row in `_PyTraceTarget_Constraints`, beside its
lowering; a missing row fails the trace that uses the op. A row says:
- how the lowering reads its operands, for all of them together: from a
  register (a split value's use is then in a hold, §4.4), or from the
  register or the slot in place (`cmp r, [rsp + d]`);
- whether the result may reuse operand 0's register when that operand ends
  at the op (only for an op with no exit);
- flags: the op writes the phis' registers (`trace.Loop`), makes a C call in
  this build (`own.Dup` and `own.Close` under `Py_REF_DEBUG`), or leaves the
  trace;
- which fixed registers the lowering clobbers, per class.

Policy is per op, not per operand: every lowering reads each operand the
same way, its register or the scratch register after a load. A call's
constraints come from its layout: fixed argument and result registers, and
the ABI's clobbers.

The constraints are declared, not inferred. In an assert build the encoder
records every register it writes, and after each lowering the backend
checks that the set is within the result's register, the scratch registers,
the declared clobbers, the phis' registers for a `PHIS` op and the
caller-saved registers for a `CALL` op; a violation fails its trace.

### 4.2 The scan

The scan stays forward over SSA order. At position k it expires the
intervals that ended, allocates the holds that start at k (§4.4), then
allocates k's result:

1. A value that crosses no call takes a free register of its class,
   caller-saved first, honoring its hint (§4.6). Under pressure the active
   interval that ends last gives up its register and is spilled for its
   whole life.
2. A value that crosses a call takes a free callee-saved register of its
   class. If none is free, it is *split*: it gets a slot, stored once at its
   definition, and registers only in holds.
3. A result whose op allows reuse may take the register of operand 0 when
   its interval ends at k.

### 4.3 Constants

`trace.Const` gets no interval, register or slot. Its location is an index
into the trace's constant table. A use encodes it as an immediate where the
lowering takes one and it fits; otherwise the lowering loads it into the
operand's scratch register at the use, as a spilled operand is loaded
(`mov r11, imm64`). A double comes from a RIP-relative pool after the exits,
one 8-byte entry per constant used, by `movsd xmm15, [rip + K]`: one
instruction, and no GPR, which several lowerings hold at the use. A move from
a constant, at a phi or a call argument, is a load-immediate or a pool load
and never blocks a parallel move. An exit that names a constant reads it from the
trace's constant table (`_PyTRACE_LOC_CONST`). Constants take no registers or
slots and cost nothing at exits.

### 4.4 Values that cross calls

A split value's interval is cut into *segments* at each call it crosses and
at the loop header and backedge. A **hold** covers one segment's uses that
need a register: from the first such use, or from the definition in the
definition's segment, to the last. A pre-pass builds the holds of every
value that crosses a call, in position order, into buckets by start; the
holds of a value that wins a callee-saved register are dropped. The scan
allocates a hold like an interval that crosses no call, and the backend
loads the value from its slot at a hold's start (except the definition's
hold, which stores). A use whose policy allows memory reads the slot in
place and needs no hold. When such a use precedes a use that needs a
register, the value is loaded twice; nbody has one such pair.

So a crossing double costs one store at its definition and one load per
call-free stretch that uses it, as a C compiler's code does under SysV.
Holds never cross a call, so they take caller-saved registers and leave the
callee-saved ones to crossing values.

Which crossing value gets a callee-saved register is first come, at
definition. A crossing value that later loses its register under pressure
is spilled for its whole life.

### 4.5 Exit locations

Each value keeps one exit location: its register if it has one for its
whole life, otherwise its slot. A split value's slot is always current,
because an SSA value does not change after its definition. An exit inside
a hold reads memory where a register also has the value; that costs
nothing on the trace's path. Reading the hold's register would save no
instruction: the store at definition is needed anyway, for the reloads and
for exits after the call.

### 4.6 Fixed registers and hints

- **Fixed clobbers.** `idiv` clobbers rax and rdx; a variable shift clobbers
  rcx. For each register that a constraint clobbers, the backend keeps a
  prefix count of clobbering positions, and a value may take that register
  only if no clobber lies strictly inside its interval: on x86-64, three
  arrays of n counts. Calls keep their own prefix count (805-823). The
  lowerings then need no `xchg` or `push`.
- **Hints.** A call's result values prefer the layout's result registers;
  a value whose interval ends as argument k of a call prefers that
  argument's register; a reusing result prefers operand 0's register. A hint
  is taken only if the register is free at the definition and no clobber
  inside the interval forbids it. It never evicts.

### 4.7 Cost

Liveness, the hold pre-pass and each prefix count are one walk; hints are
O(1) per use; the scan's work per position is bounded by the register
count. The allocator stays linear, and the scaling test
(`InternalDocs/trace_passes.md`:284-294) keeps covering it.

### 4.8 Against LuaJIT and V8

- **LuaJIT** *(memory)* allocates backwards (`lj_asm.c`, `ra_*`). It knows
  each value's next use, stores spills at definitions, reloads where it
  evicted, rematerializes constants (`ra_rematk`) and records a register
  change that an exit must see with `IR_RENAME`. A call (`asm_gencall`)
  places arguments by per-target constants (`lj_target_*.h`) and evicts the
  scratch set. The C functions a trace may call are a table, `lj_ircall.h`: each
  `CCallInfo` holds the function, argument count, result type and flags.
  This design's op table, with `_PyTraceCSig` and effects, is that table
  generated from declarations; its ABI table is LuaJIT's target constants as
  data; holds and slots give LuaJIT's call behavior in a forward scan
  without renames.
- **V8** *(memory)*. TurboFan's instruction selector, one per architecture,
  gives each operand a policy (`MUST_HAVE_REGISTER`, `REGISTER_OR_SLOT`,
  `FIXED_REGISTER`, `SAME_AS_INPUT`). Calls clobber every allocatable register;
  the allocator splits live ranges around them and spills at definition. A
  `CallDescriptor` of `LinkageLocation`s says where arguments and results
  go. This design takes V8's policies onto the trace IR's own ops, without a
  separate instruction sequence (§8), and `_PyTraceCallLayout` is its call
  descriptor.

## 5. Externs

### 5.1 The declaration

```
// x ** y where float_pow returns pow(x, y) itself; any other case is the
// generic arm's
pure extern arith.FloatPower(%x: F64, %y: F64)
  cases(value(%z: F64), cold refused())
  effects()
  c _PyRop_FloatPower as case_payload
  evidence(
    review: "pycore_rop_rows.h: float_pow's cases, as _PyRop_FloatOpAdmits tests them.",
    contract: "Arithmetic on doubles: no memory, no failure, no Python.");
```

used as any op with cases (jit.md §3.5): `arith.FloatPower %x, %y -> value
^Pow, cold refused ^Generic`.

- An extern states its name (`dialect.Name`, or `module.Name` in a module
  file), its C symbol and convention (`c SYMBOL as CONVENTION`, optionally
  `inline`), named and typed parameters, a result or cases, effects,
  `spends`, `requires`, `ensures`, `test` and `sufficient` as rows state them,
  and evidence.
- `leaf`, `pure leaf` and `extern primitive` are this one form; the model
  treats them as one class (`Extern`, `rop_model.py`:966). `call.Leaf`, the
  `@name` space and the trace's `leaf.` prefix go, and about 700 `call.Leaf`
  uses become op calls. `pure` keeps its rule (`check_pure_extern`).
- There is no marker for an opaque call. Whether a row is an extern or a
  macro is in its declaration; whether it becomes machine code, inline C or
  a call is the backend's choice (`MACHINE`, `rop_trace_ops.py`:199-221). A
  dump shows the extern's name and its effects.
- Ownership is in the type: a `B` operand is borrowed for the call, an `O`
  operand is spent on every case, an `O` result is a new owner.
- The effect set stays closed (jit.md §3.6). An effect may name its cases:
  `writes(List.size, List.items) for (ok)` happens only on `ok`, and a trace
  kills the facts of the case it follows. `switches_frame` stays on transfer
  rows; an extern never switches frames.
- Conventions stay data (`rop_catalog.py`:578-748), with one added:
  `case_payload`, a C function returning `struct {int64_t index; T
  payload;}`. The op table gains each case's outcome test from the
  convention's `COutcome` records: the test, the result part it reads, and
  that part's width.

### 5.2 Re-entry classes

A call's class is the highest that its declared effects name, and the
generator writes it into the op table (`_PyTraceOpInfo.reentry`):

| Class | Declared by | Before the call | After, on the followed edge | Dies |
|---|---|---|---|---|
| `NONE` | `pure extern`, `effects()`, `reads`, `writes`, `allocates` (also `absorbed`), `raises`, `releases(nodrain)` | nothing | nothing; the case guard is the outcome test | the facts and forwarded loads of its declared `writes` |
| `FRAME` | an `Args` operand, without `runs_python` | a window flush: `trace.Flush` of the dirty homes of the call word's window, which the extern reads through the frame | nothing | its declared `writes` |
| `DRAINS` | `releases` without `nodrain` (C only: deallocations queue finalizers) | nothing | the finalizer-queue test, a guard whose continuation exit drains | its declared `writes` and `Thread.eval_breaker` |
| `PYTHON` | `runs_python`, `polls`, `switches_frame` | `trace.Flush` of every frame | the queue test, then a `Frame.disturbed` guard per frame, both through the continuation | every heap fact, `Head` values, interior borrows |

- Every `releases` writes `Thread.eval_breaker`: the generator adds it.
- Only `PYTHON` flushes every frame and kills heap facts wholesale. It
  belongs to the whole extern, never to a case, because the flush comes
  before the call. A C function that runs Python only sometimes returns a
  cold case there, and the caller's edge calls a second extern that runs it,
  as `obj.ListCopyItems` and `obj.UnpackIterable` do (`vc/report.md`).
  Releasing the GIL is `runs_python`.
- A window flush lists every home in its snapshot, stores only the homes of
  the innermost frame that lie in the call word's window, and leaves
  `instr_ptr` alone. A frame flush, before an inlined frame's retirement,
  stores the innermost frame's homes only. A `FRAME` call accepts a window
  flush or a full one. A `DRAINS` or `PYTHON` call needs a full flush, with
  no home written after it.
- Allocation is not re-entry: it schedules a collection and never runs one
  (`_Py_ScheduleGC`, `Python/gc.c`:1991). A draining release needs no flush:
  a deallocator runs C and queues finalizers, and the trace tests the queue
  after the call, as after an `own.Close` that reached zero (1323-1342).
- An inlined frame's retirement, `own.RetireFrameEmpty`, is
  `releases(nodrain)`, so it is `NONE`: the trace flushes the dying frame's
  homes, the retirement queues its finalizers, and after `frame.Deliver`
  the guard `frame.FinalizersPending` tests the queue and exits at the
  caller's next word. The interpreter's `Return.Empty` drains after the
  deliver too, so the finalizers of a returning frame run after its result
  is delivered.
- No extern polls on its hot edge, and a call that runs no Python does not
  poll after it: the call arms' end poll follows only calls that run Python
  in every arm. Events wait for the next backedge (`trace.PollGuard`) or an
  inlined callee's start. A test pins it.
- The drain after Python is a queue test with a cold exit that drains, in
  place of a call to `frame.DrainFinalizers` after every row that runs
  Python.

### 5.3 Materialization as one step

The generator writes each op's class into the op table
(`_PyTraceOpInfo.reentry`) from its declared effects. The log compiler has
one function, `emit_call`, that reads the class and emits the IR before the
call, and one, `after_call`, that emits it after the call on the followed
edge: `trace.Flush` (a window's or every frame's), the queue test, the
`disturbed` guards. `retire_level` reads the class too: it refuses a
retirement that is not `NONE`. Materialization is IR, so the passes and
the verifier see it. The backend's call sequence never flushes and never
decides a class; it sees a call with a layout and an outcome test.

### 5.4 The call

The call sequence is `_PyTraceCodegen_Call` in `trace_backend.c`, the same
for every target and for every call the backend makes: the rows, the exit
handler's `_PyTrace_Exit`, `_PyTrace_Dealloc`, `_PyTrace_DropPayload` and
under `Py_REF_DEBUG` `_PyTrace_RefDup` and `_PyTrace_RefClose`. It takes the
callee's `_PyTraceCSig` and one `_PyTraceCallArg` per argument: a value's
location (a struct: its address), an immediate, a word of the frame or the
address of one. A row's call is `lower_call`:

1. **Arguments**: the operands in signature order, a recipe as an aggregate
   from its `trace.Slot`, then the out parameter, last: the op's IR out slot
   when the trace reads that memory later, otherwise the result area's
   address. A memory result takes the result area's address as the hidden
   first integer argument.
2. **Stress check**, for an op with more than one case.
3. **The sequence**, bracketed in an assert build by entering the extern's
   honesty scope and leaving it (§5.8), which save the scope it replaces
   in the result area and use `r11` only:
   1. classify (`_PyTraceAbi_Classify(&_PyTraceTarget_CAbi, ...)`);
   2. store the stack arguments to their outgoing slots, copying an
      aggregate's words from its address, and copy the register eightbytes
      of aggregates to the staging area after them;
   3. one parallel move of the register arguments that come from values;
   4. load the register arguments that read no register: immediates, frame
      words and addresses, staged eightbytes;
   5. `_PyTraceTarget_Call(c, symbol)`.
4. **The outcome**: the followed case's tests (§5.6), each jumping to the
   exit when it fails. If another case's payload is an owner, the last test
   is inverted to jump over an inline miss path that calls
   `_PyTrace_DropPayload` and goes to the exit. A continuation exit after
   the call records the six result parts' locations and the op.
5. **The payload** goes to the result's location, extended once if it is
   narrow (`movzx` of a `bool`, `movsxd` of an `int`), loaded from the
   result area for an `M` part.

No argument needs converting on SysV: a `BOOL` is 0 or 1, an `I64` carries
an `int`'s low half, a `PyValue` is its word. Every row calls its own symbol
under its own signature; no copy sits between.

**The result area** is a region of the frame that the backend owns, between
the spill slots and the struct slots, sized to the largest any called row
needs. Words 0 to 2 receive an out parameter or a memory result. Word 0
also keeps a slot row's out-slot address across the call. Words 3 and 4
save the honesty scope in assert builds, by inline stores through `r11`
that address the thread-local scope relative to `fs` (`_PyHonesty_ThreadOffset`, which
assumes static TLS). Exits read its words as spill locations.

`op->symbol` is the extern's C address. For a `static inline` body
(`_PyValue_AddCheckedScaled`, `Include/internal/pycore_value.h`:426), taking
its address in the op table's translation unit makes the C compiler emit
one out-of-line instance there, and a row that a trace calls has only that
instance.

### 5.5 The remaining conventions

All 279 called rows call their C symbol directly. Four conventions need more
than scalar registers:

- **A second payload word** (12 rows) and **an out parameter** (25 rows): the
  out slot's address is the last argument, and the second word is read from
  the slot. An out parameter that the trace never reads later points into
  the result area instead.
- **More than six integer arguments** (10 rows): the extra arguments go in
  the outgoing area (§3.3). The rows are callable, and a test pins their
  number. No loop compiles with one yet (#802), because the blockers lie
  upstream of the call sequence: `own.RetireSources` has no lowering and
  refuses the `super()` paths, the recorder aborts `f(*a)` at
  `py.CallEx.Py`, and `len(*t)` refuses on `py.CallEx.NonPy`'s unsettled
  `^Prepared` edge.
- **A struct by value** (9 rows: `obj.ShapeTransitionMissing`,
  `obj.AppendValuesSlot`, `obj.StoreHintedLocked`, `obj.AppendShapeSlot`,
  `obj.ValueGetsetRead`, `frame.AttrFrameReady`, `frame.PushProperty`,
  `frame.PushGetattribute`, `obj.ClassmethodFunction`). The operand is a recipe in
  a `trace.Slot`. The signature marks it an aggregate, and the classifier
  places its words by the SysV rules. Every recipe is over 16 bytes, so it
  goes to the outgoing area (a static assert says so), and the call
  sequence copies its words from the slot. The generated prototype takes
  the struct by value, so the C compiler checks each body.
- **A span that holds its container** (6 rows: `obj.UnpackIterable`,
  `obj.TupleSpan`, `obj.ListSpan`, `obj.TupleItemsHeld`, `obj.ListCopyItems`,
  `obj.UnpackStar`). The C function returns `_PyRopItems {items, hold, count}`,
  three words, so the result is in memory (§3.4), in words 0 to 2 of the
  result area. The `.rop` declaration lists the held case beside the span
  case: `held(%hold: O)`, an owner. The convention's outcome tests read the
  `hold` word: null follows the span case, with the span as its payload;
  non-null follows `held`, with the hold as its payload. The hold is an owner in
  the IR, so the passes and the verifier see it. A span that is a case's
  payload is tested inside that case.

### 5.6 The outcome test

What a call leaves is six numbered parts: R0 and R1 (the result registers),
M0 to M2 (the result area's words) and SLOT (the IR out slot's address).
Each case's outcome is data in the op table (`_PyTraceCOutcome`): up to two
tests that hold together exactly when the C function took the case, each on
a part at its C width and sign, and a payload part. The generator writes
them from the convention's records, so the conventions stay data.

| Test | After the call (SysV) |
|---|---|
| none (a row with one case) | none |
| `true`, `false` on a `bool` | `test al, al` and `jz` or `jnz` to the exit |
| `zero`, `nonzero`, `negative`, `positive`, `nonnegative` on an `int` | `test eax, eax` and the condition |
| `nonnull`, `null` on a word or pointer | `test rax, rax`; on a memory part, `cmp qword [slot], 0` |
| `index`: the part is the case's position (`case_index` on R0 at width 4, `case_payload` on R0 at width 8) | `cmp rax, ncase` |

A `_PyStatusValue`'s status is R0 at width 4. A span case adds a null test
of M1 and has M0 as its payload; its held case tests M1 non-null and has M1
as its payload. Cases are mutually exclusive by construction, so a trace
tests only the case it follows: one compare and one branch. A `nonzero`
payload (`int_as_bool`) has no called row, and the generator refuses to
call one.

One decoder, `_PyTrace_CallOutcome`, reads the six parts and returns the
case and payload. The unfollowed owner's drop, a continuation exit after a
call, and the evaluation adapters use it. An adapter,
`_PyTraceEval_N(args, parts)`, converts the operand words to the extern's C
parameter types, calls the extern under its prototype and writes the parts,
so the folder, the evaluation mode and the recorder's deciders call a row as
the backend does. A `case_payload` call returns `{int64_t index; T
payload;}`, as `arith.FloatPower` does: the case in rax, the double in
xmm0.

### 5.7 What a typed call costs

For `%z = arith.FloatPower %x, %y -> value ^P, cold refused ^G`:

```
movapd  xmm0, xmmX          ; unless the hints put the arguments there
movapd  xmm1, xmmY
call    _PyRop_FloatPower
cmp     rax, 0              ; case 0 is value
jne     exit_n              ; refused: before the word
                            ; %z is xmm0, by the hint
```

plus one store at definition of each double that lives across the call and
one load in each later stretch that uses it. A call through a copy adds a
frame, a second outcome test, the payload through rdx and a `movq`, and a
load at every use of every crossing double. nbody's trace makes ten such
calls per outer iteration (`vc/dump-nbody-after.txt`). *Estimate*: with
the register manager, 5-10% of nbody's instructions
(`../tj94/pa/report.md` §5, item 7).

### 5.8 Prototypes and honesty

- The generated declaration of a layout parameter (`Obj<L>`) is `const L *`
  when the extern's `writes` name no field of `L` (a bare `writes()` means
  every field; `L.*` and a field of an ancestor layout count), so the C
  compiler refuses a body that writes through it. A `_Static_assert` checks
  each extern's prototype against its C definition, and every body is
  called under its true prototype, with no `void *` cast. `Frame` and
  `Thread` handles are not const yet; about 25 externs take them.
- In assert builds, a call of an extern runs under a scope, a thread-local
  set of the events its declared effects forbid, with its name
  (`_PyRop_Extern`, `pycore_honesty.h`). The scope nests. It is set in the
  interpreter's arms, the evaluation adapters and the trace's call sequence
  (§5.4); the baseline's stencils are unchecked, because the stencil reader
  refuses the relocation. `switches_frame` and transfer rows have no scope.
  The events and their checks:

  | Event | Checked at | Allowed when the extern declares |
  |---|---|---|
  | runs Python | every evaluator entry; the finalizer drain's entry | `runs_python`, `polls`, a `releases` that drains |
  | allocates | `new_reference` | `allocates`, `runs_python`, or any effect that may raise |
  | raises | `_PyErr_SetRaisedException` | `raises`, an `Err` case, `allocates`, `runs_python` |

  The finalizer queue's pushes run under their own scope that forbids
  Python, so a push that drains is caught under any extern, as V8's
  `DisallowJavascriptExecution` does *(memory)*. `PYTHONHONESTY=report:FILE`
  logs each distinct violation instead of aborting. A release that drains
  without a declaration is not detected, because only finalizable objects
  reach a push. `test_trace_contracts` runs every extern over its corpus
  inside its scope, and a dishonest test extern is caught in a subprocess.
- `allocates(absorbed)` marks an extern whose C body allocates and clears its
  own `MemoryError`, so no case reports it and the scope admits the
  allocation (`own.RetireFrame`, `call.Classify`).

## 6. Bindings for builtins

### 6.1 A binding

```
module builtins;

// len of an exact list or tuple; anything else is the generic call's
macro builtins.Len(%x: B)
  cases(value(%n: Size), cold refused())
  effects(reads(List.size, Tuple.size))
{ ... }

bind "len"(x: Any) -> builtins.Len;
```

- The name is the `ml_name` of an entry of `builtin_methods`. A call with
  keywords never binds.
- Each parameter has an admission kind (§6.2). The target is an extern or a
  macro over the admitted types; its value cases are results, and every
  other case without an `Err` payload is `refused`.
- **Refused means generic.** A refused case is restartable: the word runs
  the generic call, which computes the language's answer, raises the
  language's exception and runs any Python. A binding states only fast
  cases. Its target must not run Python, poll or switch frames.
- `Python/bltinmodule.rop` is a module file: it begins `module builtins;`,
  declares only `builtins.*` names, uses root names freely and joins the one
  checked program. The root never names it.

### 6.2 Admission and results

| Kind | Admits | Gives |
|---|---|---|
| `Any` | every word | `B` |
| `Float` | an inline float, or an inline int converted exactly | `F64` |
| `Int` | an inline int | `Scaled51` |
| `Exact<T>` | an object of exact type `T` | `Obj<L>` |

A result is boxed by its type (`F64` by `obj.FloatResult`, `Scaled51` and
`Size` as an inline int, `Bool` as `True` or `False`, `O` as it is). In a
trace the `inverse` rules remove a box that the next unbox undoes (jit.md
§6.8).

### 6.3 The registry, the arm and the tiers

- A binding is keyed by its `PyMethodDef`. The builtins' table registers at
  startup, after the builtins module exists.
- `call.Classify` (`calls.rop`:467) looks the callee up when it adapts a
  call site, for an exact `builtin_function_or_method` and no keywords. On a
  hit it writes the binding into `CallEntry.binding` (a new field,
  `lib/layouts.rop`:295) and selects `py.Call.Bound<n>`.
- `py.Call.Bound1..3` guard that the self slot is absent and that the callee
  is bound (`obj.CalleeBound`: a type compare and an `m_ml` compare, which
  stage 2's LICM hoists), then run `call.Bound %b(%x...) -> value ^Done,
  refused miss, cold err ^Failed`, then publish and retire as a call does.
- From each `bind` the generator makes a **binding macro** (`Any`
  parameters; cases `value(%z: O)`, `refused()`, and `err` if the target
  raises) that admits each argument, calls the target and boxes the result.
  From it come **the adapter**, `int adapter(PyThreadState *, PyValueBorrow
  fn, PyValueBorrow a0, ..., PyValue *out)`, which the interpreter and the
  baseline call once per bound call, and **the template**, which the log
  compiler expands in place of `call.Bound` with a constant binding: the
  admission tests fold on logged facts, the target is in-line primitives or
  a direct typed call, and the box folds against the next unbox. The
  generator checks the template against the log contract (jit.md §6.3).

### 6.4 The first builtins

| Builtin | Admission | Target | Trace code for the fast case |
|---|---|---|---|
| `len(x)` | `Any` | `builtins.Len`: `List.size` of an exact list, `Tuple.size` of an exact tuple; else refused | a type guard, often folded, and a load |
| `isinstance(x, c)` | `Any`, `Exact<type>` | `builtins.Isinstance`: `true` when the type of `x` is `c` or a subtype (`@is_subtype`); otherwise refused | a type compare, or a call |
| `abs(x)` | `Any` | `builtins.Abs`: an inline int by `arith.NegChecked` (overflow refused); an inline float by `arith.AbsDouble` (new, machine-lowered) | a sign test and a negation, or a mask |
| `min(a, b)`, `max(a, b)` | `Any`, `Any` | `builtins.Min2`, `Max2`: on two inline ints or two inline floats, `b` if `b < a` (`b > a`) else `a`, as `min_max` compares (`bltinmodule.c`:2359); mixed kinds refused | a compare and a select |

- `isinstance`'s false case is refused: deciding it needs the instance's
  `__class__`, which may run Python. `Exact<type>` rules out metaclasses, so
  no `__instancecheck__` applies.
- `min` and `max` bind only for two positional arguments.
- The bindings replace `py.Call.Len`, `py.Call.Isinstance` and their leaves
  (`calls.rop`:537-690, 1987-2028).

**The measured cost of `len`** (`xd/micro/`, a release build,
`PYTHON_JIT=on PYTHON_TRACE=on`, instructions per iteration from 1M and 3M
iterations): `y = len(l)` takes 211 against 82 for `y = l`, so the call costs
about 130 with the global read. Its trace (`xd/micro/dump-len.txt`) runs
`call.CalleeIsLen`, a flush, `call.Len`, the drain and the `disturbed` guard.
Bound, the call is a guard and a load: about 5 instructions plus the global
read (*estimate*), which stage 2 hoists.

### 6.5 One body

A builtin's C wrapper forwards to the bound body. `builtin_len_impl`
(`bltinmodule.c`:2214) calls the binding macro's generated C first and
takes the generic path (`PyObject_Size`) only on `refused`; `abs`,
`isinstance`, `min` and `max` do the same. The generic call, the adapter and
the trace run one body.

### 6.6 Room for modules

Not built in stage 3:

- A C module that binds functions gets a `.rop` file beside its C
  (`Modules/mathmodule.rop`) with externs over its Clinic `_impl` functions
  and macros over root ops. The generator writes one header per module
  (prototypes, adapters, the binding table), which the module registers in a
  `Py_mod_bindings` slot at exec.
- The root keeps the op rows and templates of module externs, with address
  slots that registration fills, because it cannot link a shared module's
  symbols.
- **Far calls wait until `math` or another shared module is bound.** Until
  then every call target lies in libpython and in rel32 reach, and
  `_PyTraceTarget_Call` emits `call rel32`. A shared module's functions may
  lie out of reach of code memory. Then `_PyTraceTarget_Call` decides near or
  far at emission, since the reservation's bounds are known
  (`jit_memory.c`:16-19). A far call is an indirect call through r11 on
  x86-64 (`mov r11, imm64; call r11`, 13 bytes) or goes through a per-trace
  table of far targets; the choice is made then.
- Extensions built outside the tree stay on `METH_VALUE` or vectorcall until
  the public extension API settles.

### 6.7 Binding checks

For each binding a generated test runs the corpus of `test_trace_contracts`
(ints at and past the inline edges; floats with NaN, `-0.0` and infinities;
bools, str, containers and their subclasses; objects with `__len__`,
`__index__` and `__float__`), calling the builtin generically and through the
adapter (`_testinternalcapi.call_binding`). A value from the adapter equals
the generic result (the same object for `O`, the same bits for floats); a
refusal changes nothing; a raise matches the generic exception type; every
case is reached, or the test fails for want of corpus. Trace tests run loops
over the bound builtins with mixed kinds under `PYTHON_TRACE=always` and
`exits`.

## 7. Migration

Sizes follow jit.md §8: S 2-4, M 4-8, L 8-16 agent-hours.

| # | Step | Size | Needs | Expected effect |
|---|---|---|---|---|
| 1 | **Backend split**: the four files and the header; the register file and the tail ABI as tables; the exit state sized by the target; result-part locations in the exit data; DWARF columns from the register file | M | — | behavior-preserving restructuring; minor code differences |
| 2 | **Call layouts**: `c_signature` and `_PyTraceCSig`; the classifier, with structs by value and memory results; the SysV table; every call (copies, helpers, `_PyTrace_Exit`) through the sequence; stack arguments; the double-argument check | S-M | 1 | behavior-preserving restructuring; minor code differences; the 10 rows over six integer arguments become callable; no loop compiles with one until #802's blockers go (§5.5) |
| 3 | **Re-entry classes** in the log compiler: `reentry`, `emit_call`, window stores, queue tests, no poll after a call that runs no Python | S-M | — | fewer flushes in traces with calls |
| 4 | **One extern form**: parser, model, checker, printer; the 274 leaves renamed into dialects by script; about 700 `call.Leaf` uses updated; full prototypes | M | — | none; a source restructuring |
| 5 | **Direct typed calls**: outcome tests in the op table; `case_payload`; all 279 rows called directly, structs by value in the outgoing area and held spans through the three-word result; narrow results; the copies deleted | M | 2, 4 | one call and one outcome test per call site |
| 6 | **Register manager**: constraints and their assert check; rematerialized constants and `_PyTRACE_LOC_CONST`; holds; fixed registers for `idiv` and shifts; hints; reuse | M-L | 2 | fewer spills, reloads and moves in most traces |
| 7 | **Honesty scopes** and their contract tests | S | 4 | none; assert builds only |
| 8 | **Bindings for builtins**: `module` and `bind`; binding macros, adapters, templates; `call.Bound`; the startup registry; `CallEntry.binding`; `call.Classify`'s bound case; `py.Call.Bound1..3`; `bltinmodule.rop`; the forwarding wrappers; `py.Call.Len`, `py.Call.Isinstance` and their leaves deleted | L | 4, 7 (5 for trace quality) | shorter traces for the bound calls |

**Order and parallelism.** Steps 1, 3 and 4 run in parallel: they own the
backend files, `trace_compile.c`, and the generator with the `.rop`
sources. Steps 2 and 7 follow in parallel. Steps 5 and 6 run in parallel,
with 6 owning `trace_alloc.c` and the constraints table and 5 owning the
call sequence and the generator; 5 merges first. Step 8 comes last. Stage 3
lands all eight. `math` and module files, residual Python calls in `on`
mode, and other targets come after it.

**Checks.** Every step is checked by the same sample, chosen from the
failures past joins found, and by its own tests below. The sample runs in
about half an hour:
- the smoke set (`rir90/smoke.sh`: the register, `rop`, `ir`, JIT, frame,
  tracing-hook, generator, exception, class, call and builtin modules, about
  185 files) on release with `PYTHON_JIT` `off` and `always`, and on assert
  `off`, plus `test_set`, `test_list`, `test_float`, `test_math`,
  `test_unittest` and `test_traceback`, which have caught wrong-result
  folds before;
- every `test_trace_*` module with `PYTHON_TRACE` `on`, `always`, `exits`
  and `deopt`, and under `PYTHON_JIT=always PYTHON_TRACE=always`;
- `lower_all` on assert under the verifier, with 0 errors;
- instructions per loop (`int/instr-loop.sh`) for eight kernels: nbody,
  spectral_norm, float, richards, raytrace, go, deltablue and chaos. Only a
  significant delta is flagged;
- the census, for steps that change what compiles (2, 3, 5, 8).

The full suites run once, at the stage's join, before promotion. Minor
code differences from the base are acceptable.

| # | Tests |
|---|---|
| 1 | `test_trace_backend`; the trace tests under every `PYTHON_TRACE` mode |
| 2 | a new `test_trace_abi`: SysV layouts over a set of signatures, as data (scalars, pairs, structs in registers and in the outgoing area, a three-word memory result); kernels calling test externs with seven and eight integer arguments, doubles past the integer registers and a struct by value |
| 3 | `test_trace_compile`: no store beyond a frame reader's window, the queue test after a draining release, no poll after a call that runs no Python; the census |
| 4 | `test_rop_generator`, `test_ir`, `test_rop_*`, `test_register_*`; `lower_all` with 0 errors |
| 5 | `test_trace_backend`: each direct-call extern against its C over the reference pools, including the nine struct-by-value rows and the six held-span rows in both cases; a test extern returning `bool` with rax's upper bits set (inline assembly in `_testinternalcapi`); a continuation exit after a `case_payload` call reads the layout's registers |
| 6 | `test_trace_backend`: doubles across calls keep their values; exits after a call read slots; constants at exits; `idiv` and shifts with live values in rax, rcx, rdx; the register check across the trace tests; the scaling test |
| 7 | `test_trace_contracts` under the scopes; a dishonest test extern is caught |
| 8 | the differential tests and trace tests of §6.7; `test_builtin` with `PYTHON_JIT` `off`, `on` and `always` |

## 8. Alternatives considered

- **A machine-level LIR between the trace IR and the encoder**, as V8's
  instruction sequence *(memory)*. It separates selection from allocation
  and lets selection fold addressing modes across ops. But the trace IR is
  already low-level, each op lowers to a short fixed sequence, and
  constraints on the IR's own ops give the allocator what a LIR would. A
  second IR needs its own verifier and dumps; it pays only if a target needs
  selection across ops.
- **An assembler library**: asmjit and xbyak are C++; sljit is C, portable,
  and handles its own registers and ABI *(memory)*. Each replaces the
  encoder, about 260 lines per target and the smallest part, and none
  replaces the allocator or the exit model. sljit is the candidate if
  several targets come at once.
- **DynASM-style templates**, as LuaJIT's *(memory)*: readable selection,
  at the price of a preprocessor and a build tool for code that is already
  short.
- **Classifying in the generator** and writing layouts into the op table:
  the generator becomes target-aware. Classifying costs a few steps per call
  site.
- **Copies for every row**: each typed call keeps a second call, a second
  outcome test and a trip of doubles through rdx.
- **Callee-preserving conventions** (clang's `preserve_most`): GCC, the
  golden build's compiler, lacks them.
- **Renames at exits**, as LuaJIT's `IR_RENAME`: they save nothing on the
  trace's path (§4.5).
- **Backward allocation**, as LuaJIT's: better spill placement in long
  call-free code. Holds give its behavior at calls; it stays the next step
  if pressure inside call-free code proves costly (jit.md §6.10).
- **Byte-identical checking of restructuring steps**, by a digest of each
  trace's code: it gates on identity, which is neither correctness nor
  performance, and it blocks harmless improvements.
- **Argument Clinic as the declaration language, an arm per binding, module
  files as separate programs, effects inferred from C**: a second language
  without cases or effects; 368 of 512 handler ids already in use; table
  versions checked in traces; inference, which the project's declared
  contracts rule out.

## Decisions

1. **Correctness is the gate, not identity.** Perturbation is acceptable
   when it causes no correctness delta and no significant performance delta.
   No digest hook exists. Every step is checked by the sample of §7 in
   about half an hour; the full suites run at the stage's join.
2. **The register manager (step 6) lands in stage 3.**
3. **No copies remain.** The backend lowers every called row. Structs by
   value travel in the outgoing area per the classifier; a span's hold is a
   case of the IR and a word of the result layout (§5.5).
4. **SysV x86-64 is the only ABI table.** Win64 and AAPCS64 are not written
   or tested until a port starts, and the interface carries no field that
   only they need (§2.2).
5. **The 10 rows over six integer arguments are callable in stage 3**,
   through stack arguments (step 2). Their loops wait on #802 (§5.5).
6. **Far calls wait for a shared module** (§6.6).
7. **Earlier decisions stand**: one extern form; no marker for opaque calls;
   bindings for builtins only (`len`, `isinstance` with its true case only,
   `abs`, two-argument `min` and `max`); polling waits for the next backedge
   or function start; a builtin's C wrapper forwards to the bound body.
