# Externs and the call backend

This page covers four things: the native functions that every tier calls
(*externs*), what such a call does to a trace (*re-entry classes*), the
trace backend that makes the call, and the binding of builtins to externs.
The backend part states where the calling convention and the register
manager live, and what in them is x86-64 specific.

[jit.md](jit.md) owns the tracing JIT as a whole; this page owns the call
path. [register-ir.md](register-ir.md) owns the DSL: effects, cases,
speculation, facts and ownership. Paths are relative to the repository root.
Statements about LuaJIT and V8 are from memory of their designs.

## Summary

- **Two hand-written ABIs.** The trace backend writes the C convention for
  its calls and the tail-call form for its entry and exits. No other code in
  the backend names an argument register.
- **Calling-convention layer.** The generator writes each extern's C
  signature into the op table. A classifier maps a signature, under an ABI
  table, to registers, outgoing stack slots, structs by value and memory
  results. SysV x86-64 is the only C table.
- **Register manager.** Each machine-lowered op declares operand constraints
  and clobbers, and an assert build checks that a lowering writes only what
  it declares. A value that crosses a call takes a callee-saved register, or
  is stored once at its definition and held in a register only between
  calls. The allocator stays linear.
- **Externs.** One declaration form. A trace calls an extern's C symbol
  directly, under its own signature, for every called row (280 rows, 7 of
  them test rows), and tests the declared outcome on the result at its
  declared width. Materialization (flushes, window stores, queue tests) is
  one step of the log compiler, keyed by a generated re-entry class.
- **Bindings.** `Python/bltinmodule.rop` binds `len`, `isinstance` (true case
  only), `abs` and two-argument `min` and `max`. `Modules/mathmodule.rop`
  binds `sqrt`, `fabs`, `floor`, `ceil` and the transcendentals, and
  `Objects/listobject.rop` binds the method `list.append`. Interpreter, baseline and
  traces run one bound body.

## 1. The trace backend

### 1.1 Exits

A guard jumps to a stub that stores its exit number in the trace's frame and
jumps to the trace's handler. The handler stores all registers in the exit
state on the frame, calls `_PyTrace_Exit` through the call sequence (§3.6)
and tail-calls what it returns. `_PyTrace_Exit` reads each value by its
`_PyTraceLoc`, a saved register or a spill slot (`Python/trace_exit.c`).
Each exit carries its own copy of the locations of its homes, frames,
releases and continuation values. [jit.md](jit.md) 'Snapshots and exits'
states what an exit restores.

### 1.2 Reach

A call is a rel32 fixup, and placement refuses a target out of reach. Code
memory lies within 2 GiB of libpython's text (`Python/jit_memory.c`), so
every runtime target reaches. The backend has no PLT path and no far call
(§6.7).

### 1.3 Which tiers write an ABI by hand

Only the trace backend does. The interpreter is C: its arms are functions in
`Py_IR_TAIL_CC`, whose form the compiler chooses (`Python/ceval_tail.h`). The
baseline's stencils are the arms compiled again by the C compiler
(`Tools/jit/stencils.py`); their target-specific part is the object format
and the relocation kinds the reader accepts. The trace backend writes the C
convention at every call, and the tail form at its entry and at the handler's
tail call, which must match the form the compiler chose for the interpreter.

The JIT is gated to Linux x86-64 in the GIL build
(`Include/internal/pycore_jit_memory.h`). `jit_unwind.c` has an AArch64
branch.

## 2. The target split

### 2.2 Files

| File | Holds |
|---|---|
| `Python/trace_backend.c` | `_PyTrace_Compile`; the frame layout; the lowering loop; the call sequence (§5.4); exit sites and metadata; cold paths; the trace's block; placement |
| `Python/trace_alloc.c` | liveness, constants, holds, the constrained scan, hints, parallel moves |
| `Python/trace_abi.c` | `_PyTraceAbi_Classify` |
| `Python/trace_x64.c` | the register file; the SysV and tail ABI tables; the family lowering functions; the encoder; instruction selection; prologue, stubs, handler; patching |
| `Python/trace_exit.c` | `_PyTrace_Exit`; neutral; it reads the exit state's sizes from the header |
| `Include/internal/pycore_trace_target.h` | the interface |

A port adds a target file and an ABI table, and the ABI fields it needs
(Win64's shadow space, AAPCS64's partial preservation of d8-d15, both from
memory).

### 2.3 The interface

`pycore_trace_target.h` declares `_PyTraceRegFile` (per class: register
count, `allocatable` and `scratch` masks, the register a parallel move parks
a cycle in, DWARF columns), `_PyTraceAbi` (argument registers, result
registers, the callee-saved mask, stack alignment), `_PyTraceCPart` and
`_PyTraceCallLayout` (where each part of a call travels, whether the result
is in memory, the stack bytes) and `_PyTraceConstraint` (§4.1).
`_PyTraceCSig`, in `pycore_trace_ir.h`, is an extern's C signature: at most
`_PyTRACE_MAX_C_ARGS` (8) arguments and a result of 0 to 3 words, each an
integer, pointer, double or aggregate.

The neutral driver calls `_PyTraceAbi_Classify` and `_PyTraceCodegen_Call`.
The target provides `_PyTraceTarget_Regs`, `_PyTraceTarget_CAbi`,
`_PyTraceTarget_TailAbi`, `_PyTraceTarget_Rows` and the functions
`Move`, `Call`, `Test` (an outcome test), `Lower` (a machine op),
`Prologue`, `ExitStub`, `ExitHandler` and `Patch`. The exit state's arrays
are 16 GPRs and 16 FPRs on x86-64.

## 3. The calling-convention layer

### 3.1 From an extern to a signature

One function, `c_signature(extern)`, returns every extern's C parameter and
result types. From its result the generator prints both the C prototype and
the op table's `_PyTraceCSig`, mapping C types with one table:

| C type | Scalar |
|---|---|
| `int64_t`, `uint64_t`, `Py_ssize_t`, `size_t` | INT 8 |
| `int`, `int32_t`, `uint32_t` | INT 4 |
| `uint16_t` | INT 2 |
| `bool`, `uint8_t` | INT 1 |
| a pointer | PTR 8 |
| `double` | F64 8 |
| `PyValue`, `PyValueBorrow` | INT 8: a struct of one `uintptr_t` |
| `case_payload`, `{int64_t index; T payload;}` | a pair: INT 8 and T |
| `_PyStatusValue`, `{int status; PyValue value;}` | a pair: INT 4 and INT 8 |
| `_PyRopItems` (`Include/internal/pycore_rop_rows.h`) | three words: a memory result (§5.5) |
| a recipe struct by value | AGG: `sizeof(T)` and its double-only words (§5.5) |

Static asserts in the generated header check each struct the table names:
`sizeof`, the second member at offset 8, and each recipe's size and member
classes. The prototype and the signature come from one `c_signature`
result, so the C compiler and the classifier read one description of each
call.

### 3.2 Classification per DSL type

| DSL type | SysV x86-64 |
|---|---|
| `I64`, `Size`, `Scaled51`, `Ptr<L>`, `Obj<L>`, `Thread`, `Frame`, `Args`, `B`, `O` | next of rdi, rsi, rdx, rcx, r8, r9 |
| `Bool`, `I32` | the same |
| `F64` | next of xmm0-xmm7 |
| `Span<B>`, `Span<O>` | two arguments: pointer, size |
| a struct by value | up to two words, when the registers of both classes it needs are free: one part per eightbyte, by class. Otherwise, and when larger, all its words go to the outgoing area, and later scalars may still use registers |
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
- The register eightbytes of an aggregate are copied to a staging area after
  the stack arguments, so loading them after the parallel move loses no
  register source.
- The outgoing area lies at the bottom of the trace's frame. Its size is the
  largest area (stack arguments plus staging) of the trace's calls, rounded
  to 16, from one linear pre-pass over the called ops.
- rsp stays 16-byte aligned from the prologue to every call; no code pushes
  inside the body. Variadic signatures are refused; no extern is variadic.

### 3.4 Results

- A scalar result's width is part of its layout. The upper 56 bits of a
  `bool` result and the upper 32 of an `int` are undefined, so the outcome
  test reads `al` or `eax` (§5.6), and a kept payload of rep `BOOL` or `I64`
  is extended once.
- A pair comes back in two registers. A larger result is written through the
  address of the result area (§5.4), passed as the first integer argument,
  and the parts are loads from it.
- A call's result values prefer the layout's result registers (§4.6).

### 3.5 Clobbers

A call clobbers `allocatable & ~preserved` in each class, the scratch
registers and the flags: on SysV, rax, rcx, rdx, rsi, rdi, r8-r11 and every
XMM register. The allocator reads this from `preserved`.

### 3.6 The tail form and the exit handler

- **The tail form is a second ABI table.** `_PyTraceTarget_TailAbi` has the
  four argument registers of `Py_IR_TAIL_CC` in the build's form
  (`Python/ceval_tail.h`): r12-r15 under `preserve_none`; rdi, rsi, rdx and
  rcx under `no_callee_saved_registers` and under SysV. Its `preserved` set
  is empty in the first two forms and SysV's in the third.
- **The prologue** saves `TailAbi.preserved ∩ allocatable` and reads its two
  arguments from `TailAbi.args`: five pushes in the SysV form, none under
  gcc 15's form.
- **The exit handler** calls `_PyTrace_Exit` through the call sequence, then
  places tstate, `out_frame`, `out_next` and `out_word` in `TailAbi.args`.
  The runtime helpers (`_PyTrace_Dealloc`, `_PyTrace_DropPayload`,
  `_PyTrace_RefDup`, `_PyTrace_RefClose`) are called the same way.
- **A cold close** saves only the caller-saved registers live at its site.

## 4. The register manager

### 4.1 Constraints

Each machine op has a `machine` row (`lib/machine.rop`, or its module file) and a `lower x64` row (`lib/x64.rop`); the generator writes `_PyTrace_Machine` and `_PyTraceTarget_Rows` from them and refuses an op with no `lower` row. A row says how the
lowering reads its operands (from a register, so a split value's use is in a
hold, or from the register or slot in place); whether the result may reuse
operand 0's register when that operand ends at the op (only for an op with no
exit); flags (the op writes the phis' registers, makes a C call in this
build, or leaves the trace); and the fixed registers it clobbers, per class.
A call's constraints come from its layout.

The constraints are declared, not inferred. In an assert build the encoder
records every register it writes, and after each lowering the backend checks
that the set is within the result's register, the scratch registers, the
declared clobbers, the phis' registers for a `PHIS` op and the caller-saved
registers for a `CALL` op. A violation fails its trace.

### 4.2 The scan

The scan runs forward over SSA order. At position k it expires the intervals
that ended, allocates the holds that start at k (§4.4), then allocates k's
result:

1. A value that crosses no call takes a free register of its class,
   caller-saved first, honoring its hint (§4.6). Under pressure the active
   interval that ends last gives up its register and is spilled for its
   whole life.
2. A value that crosses a call takes a free callee-saved register of its
   class. If none is free, it is *split*: it gets a slot, stored once at its
   definition, and registers only in holds.
3. A result whose op allows reuse may take the register of operand 0 when its
   interval ends at k.

A spilled interval expires once, at the position where it ends, and its slot
returns to a free list. The spill frame with the saved registers is bounded
to one page (4,096 bytes); a trace that needs more is refused, and its
recording aborts with cause `frame`.

### 4.3 Constants

`trace.Const` gets no interval, register or slot. Its location is an index
into the trace's constant table. A use encodes it as an immediate where the
lowering takes one and it fits; otherwise the lowering loads it into the
operand's scratch register at the use. A double comes from a RIP-relative
pool after the exits, by `movsd xmm15, [rip + K]`: one instruction, and no
GPR. A move from a constant never blocks a parallel move. An exit reads a
constant from the table (`_PyTRACE_LOC_CONST`).

### 4.4 Values that cross calls

A split value's interval is cut into *segments* at each call it crosses and
at the loop header and backedge. A **hold** covers one segment's uses that
need a register: from the first such use, or from the definition in the
definition's segment, to the last. A pre-pass builds the holds of every value
that crosses a call, in buckets by start; the holds of a value that wins a
callee-saved register are dropped. The scan allocates a hold like an interval
that crosses no call, and the backend loads the value from its slot at a
hold's start (the definition's hold stores). A use whose policy allows
memory reads the slot in place and needs no hold.

So a crossing double costs one store at its definition and one load per
call-free stretch that uses it. Holds never cross a call, so they take
caller-saved registers and leave the callee-saved ones to crossing values.
The first crossing value defined gets a callee-saved register; one that
later loses its register under pressure is spilled for its whole life.

### 4.5 Exit locations

Each value keeps one exit location: its register if it has one for its whole
life, otherwise its slot. A split value's slot is always current, because an
SSA value does not change after its definition.

### 4.6 Fixed registers and hints

- **Fixed clobbers.** `idiv` clobbers rax and rdx; a variable shift clobbers
  rcx. For each clobbered register the backend keeps a prefix count of
  clobbering positions, and a value may take that register only if no clobber
  lies strictly inside its interval. Calls keep their own prefix count. The
  lowerings need no `xchg` or `push`.
- **Hints.** A call's result values prefer the layout's result registers; a
  value whose interval ends as argument k of a call prefers that argument's
  register; a reusing result prefers operand 0's register. A hint is taken
  only if the register is free at the definition and no clobber inside the
  interval forbids it. It never evicts.

### 4.7 Cost

Liveness, the hold pre-pass and each prefix count are one walk; hints are
O(1) per use; the scan's work per position is bounded by the register count.
The allocator stays linear, and the scaling test in
`InternalDocs/trace_passes.md` covers it. LuaJIT allocates backwards and
renames registers at exits *(memory)*; this allocator runs forward and gets
the same call behavior from holds and slots, without renames.

## 5. Externs

### 5.1 The declaration

```
pure extern arith.FloatPower(%x: F64, %y: F64)
  cases(value(%z: F64), cold refused())
  effects()
  c _PyRop_FloatPower as case_payload
  evidence(review: "...", contract: "...");
```

A use is an op with cases: `arith.FloatPower %x, %y -> value ^Pow, cold
refused ^Generic`.

- An extern states its name (`dialect.Name`, or `module.Name` in a module
  file), its C symbol and convention (`c SYMBOL as CONVENTION`, optionally
  `inline`), typed parameters, a result or cases, effects, `spends`,
  `requires`, `ensures`, `test` and `sufficient` ([register-ir.md](register-ir.md)),
  and evidence.
- There is no marker for an opaque call. Whether a row is an extern or a
  macro is in its declaration; whether it becomes machine code, inline C or
  a call is the backend's choice (a machine row, `rop_trace_ops.py`). `pure`
  keeps its rule (`check_pure_extern`).
- Ownership is in the type: a `B` operand is borrowed for the call, an `O`
  operand is spent on every case, an `O` result is a new owner.
- An effect may name its cases: `writes(List.size, List.items) for (ok)`
  happens only on `ok`, and a trace kills the facts of the case it follows.
  An extern never switches frames; `switches_frame` stays on transfer rows.
- Conventions are data (`rop_catalog.py`). `case_payload` is a C function
  returning `struct {int64_t index; T payload;}`. The op table gets each
  case's outcome test from the convention's `COutcome` records.

### 5.2 Re-entry classes

A call's class is the highest that its declared effects name. The generator
writes it into the op table (`_PyTraceOpInfo.reentry`).

| Class | Declared by | Before the call | After, on the followed edge | Dies |
|---|---|---|---|---|
| `NONE` | `pure extern`, `effects()`, `reads`, `writes`, `allocates` (also `absorbed`), `raises`, `releases(nodrain)` | nothing | nothing; the case guard is the outcome test | the facts and forwarded loads of its declared `writes` |
| `FRAME` | an `Args` operand, without `runs_python` | a window flush: `trace.Flush` of the dirty homes of the call word's window, which the extern reads through the frame | nothing | its declared `writes` |
| `DRAINS` | `releases` without `nodrain` (C only: deallocations queue finalizers) | nothing | the finalizer-queue test, a guard whose continuation exit drains | its declared `writes` and `Thread.eval_breaker` |
| `PYTHON` | `runs_python`, `polls`, `switches_frame` | `trace.Flush` of every frame | the queue test, then a `Frame.disturbed` guard per frame, both through the continuation | every heap fact, `Head` values, interior borrows |

- Every `releases` writes `Thread.eval_breaker`: the generator adds it.
- The class belongs to the whole extern, never to a case, because the flush
  comes before the call. A C function that runs Python only sometimes
  returns a cold case there, and the caller's edge calls a second extern
  that runs it, as `obj.ListCopyItems` and `obj.UnpackIterable` do.
  Releasing the GIL is `runs_python`.
- A window flush stores only the homes of the innermost frame that lie in the
  call word's window and leaves `instr_ptr` alone. A frame flush, before an
  inlined frame's retirement, stores the innermost frame's homes only. A
  `FRAME` call accepts a window flush or a full one. A `DRAINS` or `PYTHON`
  call needs a full flush, with no home written after it.
- Allocation is not re-entry: it schedules a collection and never runs one.
  A draining release needs no flush: a deallocator runs C and queues
  finalizers, and the trace tests the queue after the call.
- An inlined frame's retirement, `own.RetireFrameEmpty`, is
  `releases(nodrain)`, so it is `NONE`: the trace flushes the dying frame's
  homes, and after `frame.Deliver` the guard `frame.FinalizersPending` tests
  the queue and exits at the caller's next word.
- No extern polls on its hot edge. Events wait for the next backedge
  (`trace.PollGuard`) or an inlined callee's start.
  [call-and-frame-lifetimes.md](call-and-frame-lifetimes.md) states the
  finalizer queue and its drain points.

### 5.3 Materialization as one step

The log compiler has one function, `emit_call`, that reads the class and
emits the IR before the call, and one, `after_call`, that emits it after the
call on the followed edge: `trace.Flush`, the queue test, the `disturbed`
guards. Materialization is IR, so the passes and the verifier see it. The
backend's call sequence never flushes and never decides a class.
[jit.md](jit.md) 'Calls' states the trace-level rules.

### 5.4 The call

`_PyTraceCodegen_Call` in `trace_backend.c` is the one call sequence, the
same for every target and every call the backend makes: the rows, the exit
handler's `_PyTrace_Exit`, `_PyTrace_Dealloc`, `_PyTrace_DropPayload` and,
under `Py_REF_DEBUG`, `_PyTrace_RefDup` and `_PyTrace_RefClose`. It takes the
callee's `_PyTraceCSig` and one `_PyTraceCallArg` per argument: a value's
location, an immediate, a word of the frame or the address of one. A row's
call (`lower_call`) runs in this order:

1. **Arguments**: the operands in signature order, a recipe as an aggregate
   from its `trace.Slot`, then the out parameter, last: the op's IR out slot
   when the trace reads that memory later, otherwise the result area's
   address. A memory result takes the result area's address as the hidden
   first integer argument.
2. **Stress check**, for an op with more than one case.
3. **The sequence**, bracketed in an assert build by entering and leaving
   the extern's honesty scope (§5.7):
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
   `_PyTrace_DropPayload` and goes to the exit.
5. **The payload** goes to the result's location, extended once if it is
   narrow, or loaded from the result area for a memory part.

No argument needs converting on SysV: a `BOOL` is 0 or 1, an `I64` carries an
`int`'s low half, a `PyValue` is its word.

**The result area** is a region of the frame between the spill slots and the
struct slots. Words 0 to 2 receive an out parameter or a memory result; word
0 also keeps a slot row's out-slot address across the call. Words 3 and 4
save the honesty scope in assert builds. Exits read its words as spill
locations. `op->symbol` is the extern's C address; for a `static inline`
body, taking its address in the op table's translation unit makes the C
compiler emit one out-of-line instance.

### 5.5 The remaining conventions

- **A second payload word and an out parameter**: the out slot's address is
  the last argument, and the second word is read from the slot. An out
  parameter that the trace never reads later points into the result area.
- **More than six integer arguments** (10 rows, pinned by `test_trace_abi`):
  the extra arguments go in the outgoing area (§3.3). No loop compiles with
  one (§7).
- **A struct by value** (9 rows, pinned by `test_trace_abi`): a recipe in a
  `trace.Slot`. Every recipe is over 16 bytes, so it goes to the outgoing
  area (a static assert says so), and the call sequence copies its words
  from the slot. The generated prototype takes the struct by value, so the C
  compiler checks each body.
- **A span that holds its container** (`obj.UnpackIterable`,
  `obj.TupleSpan`, `obj.ListSpan`, `obj.TupleItemsHeld`,
  `obj.ListCopyItems`, `obj.UnpackStar`): the C function returns
  `_PyRopItems {items, hold, count}`, a memory result in words 0 to 2 of the
  result area. The `.rop` declaration lists a `held(%hold: O)` case beside
  the span case. Null `hold` follows the span case, with the span as its
  payload; non-null follows `held`, with the hold as its payload. The hold is
  an owner in the IR, so the passes and the verifier see it.

### 5.6 The outcome test

A call leaves six numbered parts: R0 and R1 (the result registers), M0 to
M2 (the result area's words) and SLOT (the IR out slot's address). Each
case's outcome is data in the op table (`_PyTraceCOutcome`): up to two tests
that hold together exactly when the C function took the case, each on a part
at its C width and sign, and a payload part.

| Test | After the call (SysV) |
|---|---|
| none (a row with one case) | none |
| `true`, `false` on a `bool` | `test al, al` and `jz` or `jnz` to the exit |
| `zero`, `nonzero`, `negative`, `positive`, `nonnegative` on an `int` | `test eax, eax` and the condition |
| `nonnull`, `null` on a word or pointer | `test rax, rax`; on a memory part, `cmp qword [slot], 0` |
| `index`: the part is the case's position (`case_index` on R0 at width 4, `case_payload` on R0 at width 8) | `cmp rax, ncase` |

Cases are mutually exclusive, so a trace tests only the case it follows: one
compare and one branch. One decoder, `_PyTrace_CallOutcome`, reads the six
parts and returns the case and payload; the unfollowed owner's drop, a
continuation exit and the evaluation adapters use it. An adapter,
`_PyTraceEval_N(args, parts)`, converts the operand words to the extern's C
parameter types, calls the extern under its prototype and writes the parts,
so the folder, the evaluation mode and the recorder's deciders call a row as
the backend does.

### 5.7 Prototypes and honesty

- A layout parameter (`Obj<L>`) is declared `const L *` when the extern's
  `writes` name no field of `L` (a bare `writes()` means every field), so
  the C compiler refuses a body that writes through it. A `_Static_assert`
  checks each extern's prototype against its C definition, and every body is
  called under its true prototype, with no `void *` cast.
- In assert builds, a call of an extern runs under a scope, a thread-local
  set of the events its declared effects forbid, with its name
  (`_PyRop_Extern`, `Include/internal/pycore_honesty.h`,
  `Python/honesty.c`). The scope nests. The interpreter's arms, the
  evaluation adapters and the trace's call sequence set it. `switches_frame`
  and transfer rows have no scope.

  | Event | Checked at | Allowed when the extern declares |
  |---|---|---|
  | runs Python | every evaluator entry; the finalizer drain's entry | `runs_python`, `polls`, a `releases` that drains |
  | allocates | `new_reference` | `allocates`, `runs_python`, or any effect that may raise |
  | raises | `_PyErr_SetRaisedException` | `raises`, an `Err` case, `allocates`, `runs_python` |

  The finalizer queue's pushes run under their own scope that forbids
  Python, so a push that drains is caught under any extern.
  `PYTHONHONESTY=report:FILE` logs each distinct violation instead of
  aborting. A release that drains without a declaration is not detected.
  `test_trace_contracts` runs every extern over its corpus inside its scope.
- `allocates(absorbed)` marks an extern whose C body allocates and clears its
  own `MemoryError` (`own.RetireFrame`, `call.Classify`).
  `call.PushPython` and `call.PushPythonEx` declare `runs_python`: binding a
  keyword default compares keys, and a key's `__eq__` can run Python.

## 6. Bindings for builtins

### 6.1 A binding

- `bind "ml_name"(p: Kind, ...) -> target;` names an entry of
  `builtin_methods` by `ml_name`. A call with keywords never binds.
- `bind method "m"(self: Exact<T>, p: Kind, ...) -> target;` binds a method
  of an exact builtin type (`Objects/listobject.rop`: `append`). The arm is
  `py.Call.BoundMethod2`, with self at `CALL_SELF = 0x80`. The registry is
  keyed by the method definition and the arity.
- The target is an extern or a macro of the module whose parameters are the
  admitted types (§6.2). Its value cases are results; every other case has no
  payload and is `refused`. A target with an `Err` case is refused.
- **Refused means generic.** A refused case is restartable: the word runs
  the generic call, which computes the language's answer, raises its
  exception and runs any Python. A target may not declare `runs_python`,
  `polls` or `switches_frame`, or release in a way that drains.
- **A module file** begins `module NAME;` and declares only `NAME.*` names.
  It uses root names freely; the root never names a module's declarations.
  `Python/bltinmodule.rop` is the builtins module's.
- The checker also refuses a `bind` outside a module file, a target of
  another module, a second binding of one name and arity, and an arity other
  than 1 or 2.

### 6.2 Admission and results

| Kind | Admits | Gives |
|---|---|---|
| `Any` | every word | `B` |
| `Exact<T>` | an object of exact type `T` | `B`, with the fact `obj.IsExact(p, T)` proved before the target |

Each of the five targets takes `Any` and branches inside; no `Float` or
`Int` kind exists. A result is boxed by its type (`F64` by
`obj.FloatResult`, `Scaled51` and `Size` as an inline int, `Bool` by
`val.TruthObject`, `O` as it is, `B` by `own.Dup`). In a trace the `inverse`
rules remove a box that the next unbox undoes.

### 6.3 What the generator writes

From each `bind`, `Tools/cases_generator/rop_bind.py` writes four things.

- **The binding macro**, `MODULE.Bind<Target>` (`builtins.BindLen`), parsed
  into the program before checking. Its parameters are `Any`; its cases are
  `value(%z: O)` and `refused()`; its effects are the target's. The body is
  the admission tests, the target call and the box of each value case.
- **The adapter**: `int _PyRop_Bind_<module>_<name>(PyValueBorrow a0, ...,
  PyValue *out)`. It returns 0 for `value` with `*out` set, 1 for `refused`.
  It takes no thread and no callable. In an assert build it runs under the
  target's honesty scope.
- **The table**, `Python/generated_rop_bindings.h`: one `_PyRopBinding` per
  binding.
- **The templates**: one per (bound arm, binding). The arm's `call.Bound<n>`
  is replaced by the binding macro (`rop_bind.bound_variant`).
  `_PyTrace_BoundTemplates` names each by handler, binding id and slot.

### 6.4 The registry and the arms

`_PyRopBinding` (`Include/internal/pycore_rop_bind.h`) holds the `ml_name`,
the arity, the binding's id (the key of its templates), the adapter and the
`PyMethodDef` once registered.

- `_PyRop_RegisterBindings`, in `Python/rop_bind.c`, runs at builtin
  initialization. It matches each entry by `ml_name`, sets its `def` and
  adds it to the process registry. Registration is idempotent.
  `_PyRop_FindBinding(def, nargs)` scans the registry when a site adapts.
- `CallEntry` has `binding` and `bound_def`, in the union with `plan` and
  `callee`. `call.Classify` writes both; a respecialization clears both.
- `call.Classify` has the cases `bound_1` and `bound_2`: an exact
  `builtin_function_or_method` whose `m_ml` has a binding of the call's
  arity, no self slot, no keywords. It installs `py.Call.Bound1` or
  `py.Call.Bound2`. No binding of three arguments exists.
- `py.Call.Bound<n>` checks `frame.SelfAbsent`, loads `bound_def`, tests
  `call.CalleeBound %fn, %def` (the callee is an exact
  `builtin_function_or_method` whose `m_ml` is `def`; a cleared entry fails
  it, as a miss), loads `binding`, calls `call.Bound<n>` and publishes as a
  call does.
- `call.Bound<n>` is an extern, `c _PyRop_CallBound<n> as case_index`, that
  calls the adapter. Its declared effects cover every binding of its arity,
  and the generator checks each binding macro's effects against them.

### 6.5 The tiers

- **Interpreter and baseline.** The arm's C calls `_PyRop_CallBound<n>`, an
  indirect call to the adapter. The baseline's stencil is that C.
- **Trace.** The log compiler reads `CallEntry.binding` and expands the
  binding's template in place of the arm's. The recorder logs the arguments
  as call elements (position `ROP_LOG_CALL_ELEMENT + k`), not the callable,
  which the guard checks. The admission branches are exact-type tests of
  logged operands, which settle by the logged type ([jit.md](jit.md)
  'Compilation from the log'). For `len(list)`, the trace is a guard and a
  size load. A refused case is a miss: an exit before the word.
- **The C wrapper** forwards: `builtin_len_impl` calls the adapter and takes
  `PyObject_Size` only on `refused`. `abs`, `isinstance`, `min` and `max` do
  the same. The generic call, the adapter and the trace run one body.

### 6.6 The builtins

| Builtin | Admission | Target | Trace code for the fast case |
|---|---|---|---|
| `len(x)` | `Any` | `builtins.Len`: `List.size` of an exact list, `Tuple.size` of an exact tuple, `builtins.SizeOf` of a set, frozenset, dict, str or bytes; else refused | a type guard, often folded, and a load; a call for `SizeOf` |
| `isinstance(x, c)` | `Any`, `Exact<type>` | `builtins.Isinstance`: `true` when `builtins.IsInstanceOf` finds the type of `x` is `c` or a subtype; otherwise refused | a type compare, or a call |
| `abs(x)` | `Any` | `builtins.Abs`: an inline int by `arith.AbsChecked` (overflow refused); an inline float by `arith.AbsDouble` (machine-lowered) | a sign test and a negation, or a mask |
| `min(a, b)`, `max(a, b)` | `Any`, `Any` | `builtins.Min2`, `builtins.Max2`: on two inline ints or two inline floats, `b` if `b < a` (`b > a`) else `a`, as `min_max` compares; mixed kinds refused | a compare and a select |

- `isinstance`'s false case is refused: deciding it needs the instance's
  `__class__`, which may run Python. `Exact<type>` rules out metaclasses, so
  no `__instancecheck__` applies.
- `min` and `max` bind only for two positional arguments.

### 6.7 Room for modules

No module binding is built. A C module that binds functions would get a
`.rop` file beside its C (`Modules/mathmodule.rop`) with externs over its
Clinic `_impl` functions, one generated header (prototypes, adapters, the
binding table) and a `Py_mod_bindings` slot that registers it. The root
would keep the op rows and templates with address slots that registration
fills. A shared module's functions may lie out of rel32 reach, so
`_PyTraceTarget_Call` would then choose near or far at emission: an
indirect call through r11 or a per-trace table of far targets. Extensions
built outside the tree stay on `METH_VALUE` or vectorcall until the public
extension API settles.

### 6.8 Binding checks

`test_rop_bind` checks the grammar and the generated code. A differential
test runs the corpus of `test_trace_contracts` through each builtin
generically and through its adapter (`_testinternalcapi.call_binding`): a
value equals the generic result, a refusal changes nothing, and every case
is reached. Loops over the bound builtins whose argument kinds change run
under every `PYTHON_JIT` and `PYTHON_TRACE` mode.

## 7. Known gaps

- **The ten rows over six integer arguments (#802).** They are callable, and
  no loop compiles with one. Three blockers stop them upstream of the call
  sequence: `own.RetireSources` has no lowering and refuses the `super()`
  paths; the recorder aborts `f(*a)` at `py.CallEx.Py`; `len(*t)` refuses on
  `py.CallEx.NonPy`'s unsettled `^Prepared` edge.
- **`call.CalleeBound`** is a call. Its two loads and compares are
  loop-invariant, so it can be machine-lowered or hoisted.
- **`builtins.IsInstanceOf`** is not folded where the trace knows the types.
- **The interpreter's indirect adapter call** costs richards 1.5% of its
  instructions.
- **`Frame` and `Thread` handles are not `const`** in extern prototypes;
  about 25 externs take them.
- **The baseline's stencils have no honesty checks**: the stencil reader
  refuses the scope's relocation.
- **nbody reloads one double twice.** A use that reads the slot in place is
  followed by a use that needs a register, so the split value is loaded
  again (§4.4).
- **Far calls** wait for a shared module that needs them (§6.7).
- **Other targets**: only SysV x86-64 has an ABI table. Win64 and AAPCS64
  are written when a port starts.
