# Externs and the call backend

This page covers four areas shared across the Method JIT and Trace JIT:
the layered x86-64 backend and calling-convention classifier, the linear-scan
register allocator, native *externs* (including re-entry classes and direct
`METH_VALUE` calls), and `.rop` bindings for builtins, `math`, and `list`.

[jit.md](jit.md) owns the JIT tiers as a whole; [register-ir.md](register-ir.md)
owns the `.rop` DSL (layouts, facts, effects, ownership). Paths are relative to
the runtime tree.

## Summary

- **Shared 3-layer backend.** Both the Method JIT and Trace JIT target one
  shared `_PyJitIR` (`_PyJitRef`, `_PyJIT_OP_*`), one `_PyJitAsm` buffer and
  placement engine (`Python/jit/core/asm.c`), one typed x86-64 encoder
  (`Python/jit/backends/x86_64/asm.h`), one shared MacroAssembler
  (`Python/jit/backends/x86_64/masm.c`), and one linear-scan allocator
  (`Python/jit/target/alloc.c`). Only `backends/x86_64/trace.c` and
  `backends/x86_64/method.c` hold tier-specific target glue.
- **Two hand-written ABIs.** Compiled code emits the C convention (SysV x86-64)
  for extern/helper calls and `Py_IR_TAIL_CC` for interpreter/tier transfers
  (plus Method JIT's direct `fast_entry`/`leaf_entry` native calls). The
  generator emits every extern's `_PyTraceCSig` from one `c_signature()` table.
- **64 KiB stack-probed frames.** Both JIT tiers support stack frames up to
  `65,536` bytes (`MAX_FRAME` / `MJ_MAX_FRAME`), emitting page-by-page stack
  probes with lockstep DWARF CFI above one 4 KiB page.
- **Externs & direct `METH_VALUE` calls.** Every called `.rop` extern is
  invoked directly under its C prototype and tested at its declared C width.
  `call.CValue0..4` invoke `METH_VALUE` C methods directly with zero wrapper
  frame or IR-word unpacking.
- **Module & builtin bindings.** `Python/bltinmodule.rop` (`len`, `isinstance`,
  `abs`, `min`, `max`), `Modules/mathmodule.rop` (15 `math` functions), and
  `Objects/listobject.rop` (`list.append`) share one `.rop` body across
  interpreter, Method JIT, and Trace JIT.

## 1. Layered backend and target split

### 1.1 Files

| Layer / File | Holds |
| --- | --- |
| `Python/jit/ir/api/jit_ir.h`, `Python/jit/generated/generated_jit_ops.h` | Shared `_PyJitIR`, `_PyJitRef`, `_PyJIT_OP_*`, `_PyJitOpInfo`, `_PyTraceCSig`, `_PyTraceCOutcome` |
| `Python/jit/core/api/jit_asm.h`, `Python/jit/core/asm.c` | Layer A: tier-agnostic `_PyJitAsm` (hot/cold buffer, labels, fixups, CFI) and `_PyJitAsm_Place{,Split}` |
| `Python/jit/target/api/jit_target.h` | Target interface: `_PyJitCodegen`, `_PyTraceRegFile`, `_PyTraceAbi`, `_PyTraceCallLayout`, `_PyJitMachineRow` |
| `Python/jit/target/backend.c`, `Python/jit/target/alloc.c`, `Python/jit/target/abi.c` | Target-neutral driver, `_PyJitCodegen_Call`, forward linear-scan allocator + holds + parallel moves, SysV classifier |
| `Python/jit/method/codegen.c`, `Python/jit/trace/exit.c` | Method JIT CFG allocation/placement driver; neutral `_PyTrace_Exit` home restorer |
| `Python/jit/backends/x86_64/asm.h` | Layer B: pure typed x86-64 encoder over `_PyJitAsm *` (zero raw opcodes outside this header; compile-time isolated via `JIT_BACKEND_CFLAGS`) |
| `Python/jit/backends/x86_64/masm.c`, `Python/jit/backends/x86_64/unwind.c` | Layer C: shared x86-64 MacroAssembler (prologue/epilogue, stack probe + CFI, caller-save, all `_PyJitTarget_*` patching) and x86-64 DWARF/CFI target descriptor |
| `Python/jit/backends/x86_64/trace.c`, `Python/jit/backends/x86_64/trace_lower.c` | Thin Trace x64 adapter (register file, ABI tables, moves, exits, fast-link trampolines) and shared `MACHINE` op isel + typed tuple/unicode close stubs |
| `Python/jit/backends/x86_64/method.c` | Thin Method x64 adapter (`fast_entry`/`fast_entry_tuple2`/`leaf_entry`, direct dispatch, OSR gates, pinned local sync) |

### 1.2 Target interface, exits, and reach

`Python/jit/target/api/jit_target.h` defines `_PyTraceRegFile` (per class: register count,
`allocatable`/`scratch` masks, parallel-move cycle register, DWARF columns),
`_PyTraceAbi` (arg/result registers, `preserved` mask, stack alignment),
`_PyTraceCallLayout` (up to `_PyTRACE_MAX_C_ARGS = 8` args and 0-3 result
words), and `_PyJitMachineRow` (operand/reuse/flag constraints). On x86-64:
12 allocatable GPRs (`r10`/`r11` scratch; `rsp`/`rbp` reserved) and 14
allocatable XMMs (`xmm14`/`xmm15` scratch).

For Trace JIT slow exits, a guard jumps to a stub that writes its exit number
and transfers to the trace handler, which saves GPRs/XMMs into
`_PyTraceExitState` (16 GPRs + 16 FPRs on x86-64), calls `_PyTrace_Exit()`
through `_PyJitCodegen_Call`, and tail-calls the returned target. Hot linked
side exits and depth-0 method exits bypass `_PyTrace_Exit` via direct fast-link
trampolines emitted in `backends/x86_64/trace.c`.

Every internal runtime call is a `rel32` fixup; `Python/jit/core/memory.c` keeps
the 512 MiB hot/cold reservation within `+-2 GiB` of `libpython`'s text so
every internal symbol reaches (`_PyJitMemory_InRel32Range()` checks reach for
external C symbols before emitting a direct call). Only Linux x86-64 GIL
builds are supported (`_PY_JIT_SUPPORTED` in `Include/internal/pycore_jit_memory.h`);
`Python/jit/core/unwind.c` retains an AArch64 unwind branch.

## 2. Calling-convention layer

### 2.1 Signatures and SysV classification (`target/abi.c`)

One function, `c_signature(extern)`, drives both the generated C prototype
(verified by `_Static_assert`) and `_PyTraceCSig` in `_PyJit_Ops[]`:

| DSL / C type | `_PyTraceCScalar` | SysV x86-64 placement |
| --- | --- | --- |
| `I64`, `Size`, `Scaled51`, `B`, `O` (`PyValue`/`PyValueBorrow`), `Ptr`/`Obj`/`Thread`/`Frame`/`Args` | `INT 8` / `PTR 8` | next of `rdi`, `rsi`, `rdx`, `rcx`, `r8`, `r9` |
| `Bool`/`uint8_t`, `uint16_t`, `int`/`I32`/`uint32_t` | `INT 1` / `2` / `4` | same GPR arg list (no pre-call extension needed) |
| `F64` (`double`) | `F64 8` | next of `xmm0`-`xmm7` |
| `Span<B>`, `Span<O>` | two args | pointer + size |
| Struct by value (`_PyTRACE_C_AGG`, e.g. recipes) | `AGG(size, f64_words)` | up to 2 eightbytes in free GPR/FPRs; larger (`>16 B`, all recipes) copied into outgoing stack area |
| Scalar result | `INT`/`PTR`/`F64` | `rax` or `xmm0` |
| `case_payload` / `_PyStatusValue` pair | 2 words | `rax:rdx` (or `rax:xmm0` for `F64` payload) |
| `_PyRopItems` (3 words: `{items, hold, count}`) | memory result | hidden pointer to result area passed as first GPR arg |
| `Err`, tokens, tickets | none | nothing passed |

- **Stack arguments & alignment**: Overflow arguments, memory structs, and
  aggregate register-staging words sit at `[rsp + 8*i]` in the outgoing area
  at the bottom of the native frame (sized by a linear pre-pass, 16-byte
  aligned). `rsp` stays 16-byte aligned from prologue to every call; variadic
  externs are forbidden.
- **Width & clobbers**: Upper bits of narrow C returns (`bool`/`int`) are
  undefined, so outcome tests read `al`/`eax` and kept narrow payloads are
  extended once. A C call clobbers `allocatable & ~preserved` (`rax`, `rcx`,
  `rdx`, `rsi`, `rdi`, `r8`-`r11`, all XMMs on SysV).
- **Tail convention (`_PyTraceTarget_TailAbi`)**: Mirrors `Py_IR_TAIL_CC`
  (`r12`-`r15` with empty `preserved` under clang `preserve_none`;
  `rdi`/`rsi`/`rdx`/`rcx` with empty `preserved` under GCC 15
  `no_callee_saved_registers`; SysV `preserved` otherwise). Prologues save
  only `TailAbi.preserved & allocatable` (zero pushes on GCC 15 / clang).
- **Stack probing (`backends/x86_64/masm.c`)**: `_PyJitX64_EmitStackAlloc()` supports
  frames up to `MAX_FRAME = 65536` (`MJ_MAX_FRAME = 65536`), probing every
  4 KiB page (`or qword [rsp], 0`) with lockstep DWARF CFI rows when
  `above + frame_size > 4096` (unrolled up to `STACK_PROBE_UNROLL_MAX = 16 KiB`,
  looped above).

## 3. Register manager (`target/alloc.c`)

### 3.1 Declared constraints and debug verification

Each machine-lowered op has a `machine` row (`lib/machine.rop` or module
`.rop`) and a `lower x64` row (`lib/x64.rop`), generating `_PyJit_Machine[]`
and `_PyTraceTarget_Rows[]`:
- Operand read mode: `reads reg` (needs a register/hold), `reads any` (register
  or spill slot in place), or `reads none`.
- Flags: `reuse` (result may reuse dead operand 0's register on non-exiting
  ops), `fuses` (condition flags fuse into following guard/branch), `phis`,
  `leaves`, `calls(...)`, plus fixed `clobbers(...)` (`rax`/`rdx` for `idiv`,
  `rcx` for shifts).

In assert builds, `x64_wrote()` records every written register in
`_PyJitAsm.written[]` and the backend asserts that every lowering writes only
its result, scratch registers, declared clobbers, and (when flagged) phis or
caller-saved registers.

### 3.2 Forward linear scan, constants, holds, and hints

The scan runs forward in `O(n)` over SSA order (bounded per position by the
register count and checked by the pass scaling suite):
1. **Non-crossing values** take a free register (caller-saved first, honoring
   hints); under pressure the active interval ending last spills for its whole
   lifetime and returns its spill slot to a free list on expiry.
2. **Call-crossing values** take a free callee-saved register; if none is free,
   they are *split*: stored once to a spill slot at definition and given
   caller-saved **holds** over call-free use stretches (or read in place by
   `reads any` ops). Each SSA value keeps one stable exit location (register or
   slot) with no exit renaming.
3. **Constants (`trace.Const`)** occupy no register or slot (`_PyJIT_LOC_CONST`):
   encoded as immediates where legal, loaded into scratch otherwise, or fetched
   for doubles via RIP-relative `[rip + K]` from the deduplicated constant pool.
4. **Fixed clobbers & hints**: Prefix counts of clobbers (`idiv`, shifts,
   calls) forbid assigning a register clobbered strictly inside an interval.
   Call results prefer layout result registers, dying call args prefer their
   arg registers, and reusing ops prefer operand 0's register (hints never
   evict).

## 4. Externs and re-entry classes

### 4.1 Declaration and re-entry classes

An extern declares its name, C symbol and convention (`c SYMBOL as CONV`),
typed parameters (`B` borrowed, `O` spent, `O` result owned), result or
mutually-exclusive `cases(...)`, per-case effects (`writes(...) for (case)`),
`requires`/`ensures`/`test`/`sufficient`, and audit `evidence(...)`:

```
pure extern arith.FloatPower(%x: F64, %y: F64)
  cases(value(%z: F64), cold refused())
  effects()
  c _PyRop_FloatPower as case_payload
  evidence(review: "...", contract: "...");
```

The generator derives `_PyJitOpInfo.reentry` from the highest applicable
declared effect; trace compilation (`trace/expand_calls.c`) materializes
solely by class (`emit_call` / `after_call`):

| Class | Declared by | Before call | After followed edge | Kills |
| --- | --- | --- | --- | --- |
| `NONE` | `pure`, `reads`, `writes`, `allocates`, `raises`, `releases(nodrain)` | nothing | case outcome test | declared `writes` |
| `FRAME` | `Args` operand without `runs_python` | window `trace.Flush` (call window slots only) | nothing | declared `writes` |
| `DRAINS` | `releases` without `nodrain` (C deallocs queue finalizers) | nothing | finalizer-queue check (continuation drains) | declared `writes`, `Thread.eval_breaker` |
| `PYTHON` | `runs_python`, `polls`, `switches_frame` | full `trace.Flush` (all frames + `instr_ptr`) | queue check + per-frame `Frame.disturbed` guards | all heap facts, `Head` values, interior borrows |

Allocation is not re-entry (it schedules GC without running it).
`own.RetireFrameEmpty` / `own.RetireFixed` declare `releases(nodrain)` (`NONE`)
and check `frame.FinalizersPending` after `frame.Deliver`.

### 4.2 Call sequence, outcomes, and special conventions

`_PyJitCodegen_Call()` (`Python/jit/target/backend.c`) is the single call sequence
used for all externs, `_PyTrace_Exit`, `_PyTrace_Dealloc`,
`_PyTrace_DropPayload`, and ref-debug helpers:
1. Classify `_PyTraceCSig` under `_PyTraceTarget_CAbi`.
2. Write outgoing stack arguments and stage aggregate register eightbytes.
3. Execute one parallel move for register value args, then load immediates,
   stack addresses, and staged eightbytes; emit `call`.
4. Test only the followed case's `_PyTraceCOutcome` parts (`R0`, `R1`,
   `M0`-`M2`, `SLOT`) at declared width/sign; if an unfollowed case owns a
   payload, drop it via `_PyTrace_DropPayload` on the miss edge (or pass it to
   a continuation snapshot).

| Outcome test | SysV x86-64 test |
| --- | --- |
| `true` / `false` (`bool`) | `test al, al` + `jz` / `jnz` |
| `zero` / `nonzero` / `negative` / `positive` / `nonnegative` (`int`) | `test eax, eax` + condition |
| `nonnull` / `null` (word/ptr) | `test rax, rax` (or `cmp qword [slot], 0` on memory part) |
| `index` (`case_index` width 4, `case_payload` width 8) | `cmp eax/rax, ncase` |

Special conventions handled by the same classifier:
- **Out parameters**: last argument points to the op's IR out slot or result
  area (`M0`).
- **>6 integer arguments** (10 rows, pinned by `test_trace_abi`): overflow args
  go to `[rsp + 8*i]`.
- **Struct by value** (recipes `> 16 B`, pinned by `test_trace_abi`): copied
  from `trace.Slot` into the outgoing area.
- **Held container spans** (`UnpackIterable`, `TupleSpan`, `ListSpan`,
  `TupleItemsHeld`, `ListCopyItems`, `UnpackStar`): return 3-word
  `_PyRopItems {items, hold, count}` in `M0`-`M2`; non-null `hold` follows the
  `held(%hold: O)` case so passes track ownership explicitly.

### 4.3 Direct `METH_VALUE` C-calls (`Python/register_ops/lib/call.rop`)

For 0-4 positional arguments without keywords, `call.CValue0..4` declare direct
invocations of `(_PyCFunctionValue)meth(self, args, n, NULL)` (`effects(allocates, runs_python, raises)`).
JIT backends lower `call.CValue0..4` directly — emitting a `rel32` call when
`meth` is constant and in reach (`_PyJitMemory_InRel32Range`) or an indirect
register call otherwise — staging `args[0..n-1]` straight into the outgoing
call area with zero wrapper frame or IR-word unpacking. Object-form descriptors
similarly use `call.MethodDescrNoargs` and `call.MethodDescrO`.

### 4.4 Prototypes and honesty scopes

Read-only `Obj<L>` parameters emit `const L *`, and `_Static_assert` verifies
every extern prototype against its C definition. In assert builds
(`Py_HONESTY_SCOPES`, `Python/honesty.c`), interpreter arms, evaluation
adapters, and JIT call sequences bracket externs in a nested thread-local
scope (`PYTHONHONESTY=report:FILE` logs violations instead of aborting):

| Event | Checked at | Allowed when extern declares |
| --- | --- | --- |
| runs Python | evaluator entry, finalizer drain | `runs_python`, `polls`, draining `releases` |
| allocates | `new_reference` | `allocates`, `runs_python`, or raising effect |
| raises | `_PyErr_SetRaisedException` | `raises`, `Err` case, `allocates`, `runs_python` |

`allocates(absorbed)` marks helpers that clear their own `MemoryError`.

## 5. `.rop` bindings for builtins, `math`, and `list`

Module `.rop` files declare fast-path bodies once (`bind "ml_name"(...) -> target;`
or `bind method "m"(self: Exact<T>, ...) -> target;`). `Tools/cases_generator/rop_bind.py`
generates: (1) a `MODULE.Bind<Target>` macro returning `value(O)` or restartable
`refused()`, (2) a C adapter `_PyRop_Bind_<module>_<name>(args..., PyValue *out)`
that C wrappers call first, (3) `_PyRopBinding` entries in
`Python/generated_rop_bindings_*.h` registered at init (`Python/rop_bind.c`), and
(4) specialized `_PyTrace_BoundTemplates` for `py.Call.Bound1`, `Bound2`, and
`BoundMethod2`. Refusal restarts the generic call cleanly (bound targets may
never declare `runs_python`, `polls`, `switches_frame`, or draining release).

| File | Bindings | Fast-path summary |
| --- | --- | --- |
| `Python/bltinmodule.rop` | `len`, `isinstance`, `abs`, `min` (2-arg), `max` (2-arg) | `len`: inline `List.size`/`Tuple.size` or `builtins.SizeOf` (`set`/`frozenset`/`dict`/`str`/`bytes`). `isinstance`: exact type, plain metaclass (`PlainMetaclass`), or tuple of plain classes (`PlainClasses`/`IsInstanceOfAny`), handling both `true` and `false` (via `HasObjectClass`; traces follow exact-type `true`). `abs`/`min`/`max`: inline int51 (`AbsChecked`/`MinScaled`/`MaxScaled`) and inline float (`AbsDouble`/`MinDoubles`/`MaxDoubles`). |
| `Modules/mathmodule.rop` | `sqrt`, `sin`, `cos`, `tan`, `atan`, `exp`, `log`, `log2`, `log10`, `fabs`, `floor`, `ceil`, `isfinite`, `isnan`, `isinf` | `math.AsDouble` unboxes inline float or converts int51 (`IntToDouble`), then calls machine-lowered `SqrtDouble`/`AbsDouble` or pure `math.*Double` externs; domain/range/NaN errors return `refused` to `math_1`. |
| `Objects/listobject.rop` | `list.append` (`Exact<list>`) | Checks `List.size < List.allocated`, reserves via `list.Reserve` if needed, `own.Dup`, machine-lowered `list.PlaceItem`, increments `List.size`, returns `None` (refuses in `free_threaded`). |

Interpreter arms call the adapter via `call.Bound<n>` / `call.BoundMethod2`;
both the Method JIT and Trace JIT expand the binding template inline (e.g.,
`len(list)` lowers to a type guard + size load, `math.sqrt(x)` to `sqrtsd`,
`list.append(x)` to an inline bounds check + store). External out-of-tree
extensions continue using `METH_VALUE` (via `call.CValue0..4`) or vectorcall.
`test_rop_bind` and `test_trace_contracts` differentially verify every binding
and extern across all `PYTHON_JIT` and `PYTHON_TRACE` modes.

## 6. Known gaps

- **Over-6-argument rows (#802)**: Ten externs take >6 integer arguments;
  `target/abi.c` supports them (`test_trace_abi`), but `own.RetireSources` has
  no lowering and `py.CallEx` edges remain partially refused in traces.
- **`Frame` / `Thread` constness**: ~25 externs do not yet mark read-only
  `Frame`/`Thread` handles `const`.
- **Target coverage**: SysV x86-64 is the only implemented C ABI table
  (Win64 and AAPCS64 are deferred until a port starts).
- **Far calls for external shared modules**: Direct `rel32` calls require
  `_PyJitMemory_InRel32Range()`; out-of-range targets fall back to indirect
  register calls (as `call.CValue0..4` already supports).
