# JIT design

PyJIT executes Python across four tiers sharing one value representation, one
frame layout, one `.rop` semantics DSL, one `_PyJitIR` SSA representation, one
x86-64 backend, and one W^X code allocator: a normal tail-calling interpreter,
an observing evaluator, a 2-tier flat-CFG SSA **Method JIT**, and a
loop-optimizing **Trace JIT**. The operation language is in
[register-ir.md](register-ir.md); externs, re-entry classes, the calling
convention, and the register allocator are in
[externs-and-call-backend.md](externs-and-call-backend.md). Paths are relative
to the runtime tree; [Status](../STATUS.md) owns benchmark numbers.

## Overview

- **One statement of semantics.** Register families in `.rop` define every
  operation. `Tools/cases_generator` emits the interpreter handlers, the shared
  `_PyJit_Ops` table, the `_PyTraceTpl` templates consumed by both JIT tiers,
  and a Python reference evaluator.
- **Shared frame layout and word boundaries.** Every tier reads and writes the
  same `_PyInterpreterFrame.slots[]` array and `instr_ptr`/`return_pc` fields.
  Every word boundary is a valid interpreter state, allowing clean tier
  hand-offs without a separate interpreter ABI.
- **Reentry is rare and explicit.** Python never runs inside a release:
  finalizers and weakref callbacks queue onto a per-thread queue drained at
  explicit points. A write to a waiting frame's locals parks the old owner.
  Allocation schedules GC without running it. Only calls declaring
  `runs_python`, `polls`, or `switches_frame` can re-enter Python
  ([call and frame lifetimes](call-and-frame-lifetimes.md)).
- **Implicit allocation failure.** Every allocation carries a cold failure
  edge; no trace exit allocates. Computed NaNs map to two static immortal
  floats (`_PyFloat_NaN[signbit]`).
- **Shared W^X hot/cold code memory.** `Python/jit/core/memory.c` reserves one
  512 MiB region within `+-2 GiB` of `libpython`'s text so every C helper call
  and hot/cold jump fits in a single `rel32`. Upward-growing `_PyJIT_MEM_HOT`
  pages (promoted to 2 MiB transparent huge pages once a chunk holds `>= 4`
  live pages) stay isolated from downward-growing `_PyJIT_MEM_COLD` pages
  (kept 4 KiB-paged to avoid THP poisoning; holds stubs, trampolines, constant
  pools). Blocks `< 4 KiB` pack 16-byte-aligned into 8-bucket sub-page slabs;
  blocks `>= 4 KiB` take whole pages. `Python/jit/core/unwind.c` builds heap
  `.eh_frame` entries, GDB JIT ELFs, and optional `/tmp/perf-PID.map` records
  (`-X jit_perf_map`).

### Source map

| Files | Owns |
| --- | --- |
| `Python/jit/core/{jit,config,log,policy,zone}.c`, `Python/jit/core/api/*.h` | Method JIT lifecycle, tiering, unit publication/reclamation, single-owner `-X`/`PYTHON_*` config, channel logger, pass pipeline metadata (`jit_pipeline.h`), bump zone |
| `Python/jit/core/{memory,unwind,asm}.c` | 512 MiB hot/cold W^X allocator (THP + slabs), DWARF/GDB/perf unwind, `_PyJitAsm` & `_PyJitAsm_Place{,Split}` |
| `Python/jit/ir/{ir,analysis,facts,simplify,intrinsics,intrinsic_emit}.c`, `Python/jit/ir/intrinsics.def`, `Python/jit/ir/api/*.h` | Shared `_PyJitIR`, analyses, fact derivation, pattern/rule simplifier, declarative shared intrinsic table (`intrinsics.def`) and `_PyJitEmitSink` emitters |
| `Python/jit/generated/generated_jit_*.{h,c.h}` | Generated op/field tables (`heap_class`, `writes_heap`, aspects), typed views, templates, rules, pure-IR patterns, machine & x64 tables |
| `Python/jit/target/{abi,alloc,backend}.c`, `Python/jit/target/api/*.h` | Target-neutral driver, `_PyJitCodegen_Call`, linear-scan allocator, SysV/tail ABI classifier |
| `Python/jit/backends/x86_64/{asm.h,masm.h,masm.c,method.c,trace.c,trace_lower.c,unwind.c}` | Typed x86-64 encoder (compile-time isolated); shared MacroAssembler (prologue/epilogue, stack probe + CFI, caller-save, `_PyJitTarget_*` patching); Method & Trace x64 lowering; DWARF descriptor |
| `Python/jit/method/{jit,plan,ebb,tpl_analyze,expand,codegen}.c`, `policy.h` | Method JIT driver, centralized caps (`policy.h`), `MJWordInfo` planner, EBB CSE/fact emitter, template SCCP/liveness, `.rop` expansion, target-neutral CFG codegen |
| `Python/jit/method/special_{alloc,attr,calls,containers,intrinsics}.c`, `inline_{plan,vframe,call}.c` | Modular call/attr/alloc/container/intrinsic specializations and Mode-0/Mode-1 small-callee inliner |
| `Python/jit/method/passes/{pass,dom,licm,rc,opt,pea,verify}.c` | Method CFG pass pipeline (dominators, stratified 3-bit heap effects, LICM, RC elision, CSE/forwarding/retire inlining, unified PEA, assert-mode CFG-SSA/ownership verifier) |
| `Python/jit/trace/{manager,policy,tree,telemetry,record,loop,reduce,expand,expand_calls,expand_spans,state,carry,eval,exit}.c` | Trace lifecycle, single-owner policy, tree linking, telemetry, recorder, log-to-SSA compiler, template/call/span expansion, frame model, carry analysis, continuation evaluator, exit restorer |
| `Python/jit/trace/passes/{pass,fold,mem,vframe,rewrite,rc,dce,nan,share,sink,verify}.c` | Trace-JIT pass pipeline (online fold/CSE/load-forwarding/vframe, whole-trace RC/sink/DCE/NaN/share, structural + trace proof verifier) |
| `Include/internal/pycore_jit*.h`, `Include/internal/pycore_ceval_jit.h` | Thin CPython-facing JIT facades (enforced free of IR/backend internals by `pj-facade-bloat`) |

## Values, frames, and calling conventions

Every Python value is an 8-byte `PyValue` word ([pyvalue.md](pyvalue.md)):

| Kind | Encoding | Counted |
| --- | --- | --- |
| `NULL` | `0` | no |
| inline int | 51-bit integer, scaled form `word << 13` | no |
| inline float | IEEE bits + `2^49`; NaN is one of two static immortal floats | no |
| tagged index | `0x0001` in the top bits | no |
| immortal object | pointer with bit 0 set | no |
| object | pointer, bits `1..0 == 00` | yes |

A frame (`_PyInterpreterFrame`) has a fixed 64-byte header followed inline by
`slots[]` (locals, cells, free variables, constant homes, temporaries). Thread
frames live in the thread's data-stack chunk; generator frames live in the
generator object. `frame.EnterLinks` and `frame.Depart` (`lib/thread.rop`) are
the sole writers of frame links (`return_slot`, `return_pc`, `current_frame`,
recursion depth), enforced by `rop_check`.

All tiers interoperate through `Py_IR_TAIL_CC` (`Python/ceval_tail.h`), passing
`(tstate, frame, next_instr, word)` by tail call:

| Compiler | Form | `rbx`, `r12`-`r15` at tail boundary |
| --- | --- | --- |
| Clang | `preserve_none` (args in `r12`-`r15`) | scratch |
| GCC 15 on x86-64 | `no_callee_saved_registers` (args in `rdi`, `rsi`, `rdx`, `rcx`) | scratch |
| Fallback | SysV | callee-saved (saved once in prologue) |

`rbp` is always reserved for frame-pointer unwinding. Only `ir_evaluate()`
saves the C caller's registers once per activation.

## Shared `_PyJitIR`

Both the Method JIT (per `MJBlock`) and the Trace JIT (linear SSA with at most
one `trace.Loop`) share `_PyJitIR` (`Python/jit/ir/api/jit_ir.h`,
`Python/jit/ir/ir.c`), allocated from a chunked bump zone (`Python/jit/core/zone.c`).
Each `_PyJitIns` is 24 bytes (op, rep, ownership, 16-bit `_PyJitRef` operands,
snapshot/guard index, keeper, field, immediate). Generated typed views
(`_PyJitV_<op>_of`) and builders (`_PyJitB_<op>`) eliminate untyped field
punning.

### Reps and ownership

Every SSA value carries one machine rep (`_PyJitRep`): `WORD`, `PTR`, `I64`,
`BOOL`, `SCALED` (int51 shifted left by `Py_INT_SHIFT`), `SIZE`, or `F64`. The
rep table (`_PyJitIR_RepInfo`) maps unboxed reps to snapshot restore actions
and box/unbox ops (folded by `lib/rules.rop`):

| Rep | Restore | Box | Unbox |
| --- | --- | --- | --- |
| `SCALED` | `INT` | `val.FromIntScaled` | `val.IntScaled` |
| `F64` | `DOUBLE` | `val.DoubleWord` (requires `val.NotNaN`) | `val.AsDouble` |
| `SIZE` | `INDEX` | `val.TagIndex` | `val.UntagIndex` |

Word ownership (`_PyJitOwn`) is `OWNED` (holds one count), `BORROWED` (kept
alive by `keeper`; an exit runs `own.Dup` before storing), or `UNCOUNTED`
(inline number, `NULL`, or immortal). `own.Dup` and `own.Close` specialize on
operand facts; zero-refcount paths for 1-tuples, 2-tuples, and short unicode
strings call shared leaf freelist stubs (`emit_typed_close_tuple_stub` in
`Python/jit/backends/x86_64/trace_lower.c`) before falling back to `_PyTrace_Dealloc`.

### Memory, template-slot, and trace ops

- **Memory & template slots**: typed `obj.{Load,Store,Init}Field`, raw
  width-explicit `mem.{Load,Store}{8,16,32,64}`, and `trace.Tpl{Load,Store}`
  for cross-block SSA values in Method JIT frames.
- **Trace-only ops**: `trace.Snapshot`, `trace.Guard`, `trace.Loop`,
  `trace.Phi`, `trace.PollGuard`, `trace.Flush`, `trace.CStackOk`,
  `trace.Link`, `trace.Exit`.

```
#s1 = trace.Snapshot before w14 py.GetAttr.Shape
%1  = obj.LoadField %f0, Frame.slots[obj] : B
      trace.Guard val.IsObject(%1) #s1
%2  = val.AsObject %1 : Obj
      trace.Guard obj.TypeIs(%2, 1234) #s1
      trace.Guard obj.ShapeIs(%2, 3) #s1
%3  = obj.AddressAt %2, 16 : Obj<InlineValues>
%4  = obj.LoadField %3, InlineValues.values[2] : B
```

## Method JIT

The Method JIT compiles a whole `_PyCodeExec` directly from `.rop` templates
(`_PyTraceTpl`) into a flat CFG of `_PyJitIR` blocks (`MJMethod`, `MJBlock`),
optimizes the CFG, allocates registers with `Python/jit/target/alloc.c`, and emits split
hot/cold x86-64 machine code via `_PyJitAsm_PlaceSplit`.

### Compilation pipeline and canonical memory invariant

1. **Plan (`method/plan.c`)**: Builds one immutable `MJWordInfo` table deciding
   CFG leaders (including `_PyIR_ExceptionNext()`), lowerability, the single
   `MJSpecialHandler` dispatch table (jumps, frame start, `Call.PolyExact`,
   unpacks, generic binary/add, `GetAttr.PointerSlot`, generator iter/send/yield/return),
   body-gate placement, miss fallback (`_PySpec_FbHasMissed`), OSR `Jump.Warm`
   site indices, and straight-line EBB grouping (up to 64 words at Tier-2, 16
   at Tier-1).
2. **Expand & specialize (`method/expand.c`, `method/ebb.c`, `method/special_*.c`)**:
   Expands each lowerable word from its `_PyTraceTpl` (or special handler) into
   block-local `_PyJitIR` with EBB CSE/fact propagation (`MJEbbState`).
   **Canonical memory invariant**: every Python home (`frame->slots[s]`) is
   stored eagerly in memory before any block boundary, branch, C call, guard,
   or exit, so guard misses and exceptions require zero snapshot
   reconstruction. Template-internal cross-block values travel in dedicated
   `trace.Tpl{Load,Store}` slots.
3. **Small-callee inlining (`method/inline_{plan,vframe,call}.c`)**: Inlines
   hot callees up to depth 2 (covering `Call.Exact`, `Call.BoundExact`,
   `Call.Init`, planned `Call.PyGeneral`/`CallKw.Plan`, `Binary`/`Add.PyMethod`,
   `GetAttr.Property`, and `GetItem.Getitem`) in two modes:
   - **Mode-0 (pure / 2PC commit-tail)**: zero-frame speculative execution
     with a straight-line commit tail (up to 4 guarded shape writes).
   - **Mode-1 (owned + lazy materialization)**: virtual callee slots backed by
     `tpl` slots with read-only borrowed caller params and cold materialization
     via `_PyMethodJit_MaterializeInlined` on guards/calls/raises.
4. **CFG optimization (`method/passes/{dom,licm,opt,pea,rc,verify}.c`)**:
   - Empty-jump threading, exit deduplication, and constant `TplStore` jump
     folding.
   - Intra- and cross-block RC elision (`own.Dup`/`own.Close` cancellation and
     borrowed-RC elision).
   - Dominator-scoped fact propagation & **LICM** (`mj_licm_hoist_loop`: hoists
     loop-invariant guards and function-globals / object-field pointer chains),
     plus `ForIter` index optimization.
   - **Unified Partial Escape Analysis (`method/passes/pea.c`)**: scalarizes
     non-escaping tuples up to 4 elements (PEA-1), fixed-length lists up to 4
     elements (PEA-2B), and small shaped instances up to 6 inline attributes
     (PEA-2A), followed by post-PEA inline 2/3-tuple lowering.
   - Dominator-scoped virtual temps, dead-local move elimination, and
     frame-slot forwarding, verified by `_PyJitIR_VerifyBlockStruct`.
5. **Codegen & placement (`method/codegen.c`, `backends/x86_64/method.c`)**: Pins `tstate`
   and `frame` in callee-saved registers (`_PyJitTarget_PinnedThreadReg/FrameReg`),
   selects up to 3 hot loop locals to pin in callee-saved registers (`r15`,
   `r14`, `rbx`) with cold write-back flush stubs, plans cross-block register
   carry (`MJCarry`, up to 6 slots across `<= 4` preds), runs `target/alloc.c`
   per block, emits hot blocks into `_PyJIT_MEM_HOT` and cold stubs/constants
   into `_PyJIT_MEM_COLD`, and seals both RX.

### Two-tier lifecycle and budgets (`core/jit.c`, `core/config.c`)

- **Modes**: `PYTHON_JIT=off|on|always` (`-X jit=...`). `always` compiles on
  the first event (up to `_PyJIT_MAX_COMPILES = 8` recompiles); `on` compiles
  after `_PyJIT_WARMUP = 1024` events (frame entries and backward jumps),
  rising to `_PyJIT_WARMUP_OVER = 16384` once live hot bytes exceed
  `_PyJIT_CODE_BUDGET = 2 MiB` (`-X jit_code_budget` / `PYTHON_JIT_CODE_BUDGET`)
  or cold bytes exceed `_PyJIT_COLD_BUDGET = 32 MiB`.
- **Two-tier option**: `_PyJIT_TIER1_WARMUP` defaults to `0` (direct Tier-2
  compilation at 1024, avoiding double-compilation and stranded Tier-1 units).
  Passing `-X jit_tier1_warmup=N` (`PYTHON_JIT_TIER1_WARMUP=N`) enables compact
  Tier-1 baseline units (`_PyJIT_TIER1_CODE_BUDGET = 1 MiB`, `<= 512` words)
  that promote to Tier-2 after `_PyJIT_TIER2_PROMOTE = 2048` events.
- **Diversion & reclamation**: When specialization rewrites a word's arm,
  `_PyJit_MarkWordChanged()` diverts that word's entry and body gate
  (`_PyMethodJit_DivertWord()`) to `_PyEval_JitDiverted` and marks the unit
  stale (up to `_PyJIT_MAX_DEOPTS_ON = 2` deopt recompiles, plus 1 miss
  recompile). Departing words set `tstate->jit_departing` (`frame.MarkDeparture`);
  superseded/dead units wait on the dead list until `_PyJit_Reclaim()` proves
  no thread is inside or in a departure window.

### Fast call conventions, PICs, and inline fast paths

- **Native call/return entries (`backends/x86_64/method.c`)**:
  - `fast_entry`: direct `call`/`ret` entry for units with `<= 1024` words and
    `<= 512 B` native frame (bounded to native depth `MJ_FAST_CALL_MAX_DEPTH = 64`),
    paying zero callee-save overhead in caller-clobbered tail-call ABIs and
    folding the caller's `eval_breaker` check into the callee return path.
  - `fast_entry_tuple2`: unboxed 2-tuple return protocol (avoiding heap tuple
    allocation when the caller immediately unpacks a 2-tuple return).
  - `leaf_entry`: frameless register-argument fast path for small leaf/pure
    functions (`<= 96` words, `<= 12` locals, `<= 20` slots, `<= 4` args,
    `<= 256 B` frame, max depth 64; combined worst-case C stack `< 64 KiB`).
  - **Direct `call rel32` patching (`MJCallPatchSite`)**: monomorphic call sites
    emit a 5-byte `0xE8` `call rel32` linked onto `callee->jit_call_sites`
    (`FAST1`, `FAST2`, `LEAF`, `LEAF_PURE`) and automatically patched or
    reverted as callee units publish or retire (`_PyMethodJit_SyncCallSites`).
  - **`_PyFRAME_F_BORROWED_FUNC`**: synchronous local Python calls borrow the
    caller's live `PyFunctionObject` reference without incrementing/decrementing
    `f_funcobj` on push/retire.
- **Inline caches & container fast paths**: branchless 4-way `GetAttr.PolyShape`
  / `PolyInstance` / `PolyMethod`, inline class/type attribute & `Call.PolyExact`
  PICs, inline probing of the interpreter's 4-way 128B-set L1 type cache
  (`pycore_typecache.h`), inline 1-char compact-ASCII `obj.SetContains`
  bitmaps, and freelist fast paths for small tuples/lists/instances.

### Tier hand-offs

| From | To | Mechanism |
| --- | --- | --- |
| Interpreter | Method JIT | `_PyJit_TryEnter` / `_PyJit_Event` at `Resume.Warm` or `Jump.Warm` tail-calls `exec->jit_entries[word]` |
| Method JIT | Interpreter | unlowered word, guard miss, diverted word, or raise tail-calls `_PyEval_Jit{Interpret,Miss,Diverted,ProcessError}` |
| Any | Observing | monitoring/recording sets eval breaker and switches at `IR_H_SWITCH` (`_PyEval_SwitchLoop`); observed code never enters JIT |
| Method JIT | Trace JIT | `py.Jump.Warm` decrements its RW `_PyTraceSlot` counter, calls `_PyTrace_Hot()`, then patches its OSR gate to jump via trampoline to the trace |
| Trace JIT | Method JIT / Interpreter | unlinked exit restores homes and tail-calls `exec->jit_entries[X]` (or evaluator); hot depth-0 exits install a direct fast-link trampoline |

## Trace JIT

The Trace JIT records hot loops from Method JIT `py.Jump.Warm` OSR sites in
the observing evaluator, compiles linear SSA traces with speculative guards,
virtual inlined frames, and loop peeling, and links hot side exits directly
in machine code.

### Policy (`trace/policy.c`, `trace/api/jit_trace.h`)

`Python/jit/trace/policy.c` is the sole owner of trace admission, budgets,
eviction, backoff, side-exit state (`_PyTraceSideState`), and thrash
retirement (`PYTHON_TRACE=off|on|always|exits|deopt`, default `on` when Method
JIT is on):

- **Warm-up & limits**: `_PyTRACE_T_LOOP = 500` backedges for a root;
  `_PyTRACE_T_SIDE = 40` exits for a side trace (scaled by depth in `on` mode).
  In `on` mode: max 24 sides per root, max side depth 4, max inline depth 4,
  max 6 distinct inlined codes, max 3 residual retries (test modes: 100 sides,
  depth 8, 4 retries). 4 aborts (or 1 generator abort, or 2 consecutive return
  aborts) blacklist a loop/exit.
- **Short-trip pre-filter (`prefilter_short_foriter`)**: O(1) check at
  `_PyTrace_Hot` before entering recording: rejects `< 8`-trip loops over exact
  `list`/`tuple`/`str`/`bytes` (blacklists after 6 samples) and defers
  `<= 1`-remaining `range_iterator`/indexed loops (up to 4 defers, blacklists
  after 8) so healthy loops don't abort on their final iteration.
- **Single-root profitability & code budgets**: `on` mode rejects a compiled
  root over `36 KiB` (`_PyTRACE_MAX_ROOT_CODE_LEN`), or with `>= 3`
  materialized real frames and `> 16 KiB`, or residual Python calls and
  `> 20 KiB`, or `>= 48` spill slots with Python calls / `>= 2` real frames.
  Global budget is `_PyTRACE_CODE_BUDGET = 2 MiB` (`PYTHON_TRACE_CODE_BUDGET`)
  with cold-tree eviction (activity per KiB, up to 2 evictions per call).
  Per-tree budget is `48 KiB` under heat gating (`_PyTRACE_HEAT_TREE_CODE_BUDGET`,
  `128 KiB` otherwise).
- **Thrash retirement & probation (`_PyTrace_TreeExit`)**: Evaluates every
  `_PyTRACE_THRASH_WINDOW = 256` unlinked exits (linked exits staying in
  compiled code never count toward thrash):
  - Early thrash check at 64 exits (`< 64` iters, or `>= 2` sides with `< 2`
    iters/exit) and mean-trip gate at 128 exits (`< 8` iters/exit).
  - Probation (`seen_iters < 65536`): requires `20` iters/exit (or `28` when
    `>= 1` side and linked exits exceed 50% of iterations); severe thrash
    (`< 18` iters/exit) blacklists on first retirement.
  - Steady-state (`seen_iters >= 65536`): requires `8` iters/exit; 2
    retirements blacklist the header (propagated across sibling backedges).
  - **Reactive polymorphic call demotion**: if a depth-0 call-site guard
    accounts for `>= 25%` of unlinked exits, that call word is demoted to
    residual (up to 4 sites per loop) and the loop retraces cleanly instead of
    blacklisting.

### Recording, compilation, and guards

- **Path log (`trace/record.c`)**: Recording sets the thread's recording bit in
  `ceval_observing.c` and logs up to 2,000 word entries (word index, arm ID,
  edge, frame event, operand tag/type/shape facts, and `IR_LOG_CASE` trails).
  Recording closes when depth 0 returns to the header; aborts classify into
  `_PyTrace_ABORT_*` (`return`, `raise`, `generator`, `observed`, `length`,
  `leaves`, `refused`, `frame`, `thrash`, etc.).
- **Log-to-SSA expansion (`trace/loop.c`, `trace/reduce.c`, `trace/expand*.c`)**:
  Walks the log synchronously under the GIL, expanding each word's `_PyTraceTpl`
  with per-frame slot maps, trace-local specialization of generic arms (via
  `decides` / `sufficient(...)` facts), per-operand admission (`admit_operands`),
  inline 1-char compact-ASCII bitmap `obj.SetContains`, and bound builtins/methods
  (`bltinmodule.rop`, `mathmodule.rop`, `listobject.rop`). Every multi-edge hot
  terminator must satisfy the generator's `settle` contract (`LIVE`, `FOLD`,
  `CHECKED`, `TRAIL`, `EXIT`, `FACTS`).
- **Guards & snapshots**: Untaken edges become `trace.Guard` (or fused
  checked ops like `arith.AddChecked`). Restartable edges resume before the
  word; post-action edges resume at a declared point or through a
  **continuation snapshot** (`_PyTRACE_SNAP_CONT`, finishing the word in
  `trace/eval.c`). Snapshots list active frames (root to innermost), dirty or
  committed homes (`KEEP`/`STORE`/`DUP`/`INT`/`INDEX`/`BOOL`/`DOUBLE`), and
  releases closed after homes are written.

| Guard | Fact established | Survives `PYTHON` call |
| --- | --- | --- |
| Tag (`val.BothInlineInt`, `val.IsObject`, etc.) | tag class | yes |
| Exact builtin type (`obj.IsExact`) | exact type & layout | yes (no `__class__` reassignment) |
| Overflow / NaN cold cases | numeric result kind | yes |
| Type version, shape (`obj.TypeIs`, `obj.ShapeIs`) | version / `HasValues` | no |
| Function / dict-keys version, bounds (`ListStep`) | version / `InBounds` | no |
| `trace.PollGuard`, `Frame.disturbed`, `trace.CStackOk` | runtime safety checks | per backedge / call |

- **Calls & virtual frames (`trace/passes/vframe.c`, pass `vframe`)**: Call
  materialization is driven solely by `_PyJitOpInfo.reentry` (`NONE`, `FRAME`,
  `DRAINS`, `PYTHON`; see [externs](externs-and-call-backend.md)). Inlined
  exact/bound calls (`py.Call.Exact`, `Call.BoundExact`) start **virtual**
  (`VFRAME` marker; frame fields derived from `layouts.rop` `virtual(...)`
  declarations; arguments kept as dirty homes). Virtual frames materialize
  lazily (`frame.Materialize`) only before escaping ops (`PYTHON`/`DRAINS`/`FRAME`,
  freevar reads, unhandled frame uses) or on exit (`_PyFrame_Materialize`).
  `Call.PyGeneral`, `CallKw.Plan`, and `Call.Init` inline with real frames;
  residual calls run under `trace.CStackOk`.

### Optimizer passes (`trace/passes/pass.c`)

All passes operate in `O(n)` or `O(n log n)` (checked by scaling tests), using
word-root identity through `own.Dup`. Assert builds verify the IR after every
pass (`trace/passes/verify.c`).

| Pass | Form | Role |
| --- | --- | --- |
| `fold`, `cse`, `guards`, `load_cse`, `forward` | online rules | Constant/pattern folding (`lib/rules.rop`), pure CSE, guard elimination, field load CSE, store-to-load forwarding |
| `peel` | online rules | Emits peeled iteration before `trace.Loop`, hoisting invariant guards/loads (`<= 4000` ops pure, `<= 900` with flushes) |
| `vframe` | online rules | Virtual frame placement and lazy materialization (`trace/passes/vframe.c`) |
| `sink` | whole-trace | Allocation sinking (`trace/passes/sink.c`, e.g., eliding `enumerate` tuples) |
| `refcount` | whole-trace | Uncounted RC elision and `own.Dup`/`own.Close` pair cancellation (`trace/passes/rc.c`) |
| `dce`, `nan`, `share` | whole-trace | Dead code removal, boundary-only NaN checks (`val.FloatWord`), snapshot sharing |
| `compact`, `verify` | mandatory | Renumber live snapshots/ops; prove ownership, facts, reps, keepers, and flushes |

Representation selection runs across two walks: loop-carried numeric homes get
unboxed `SCALED`/`F64`/`SIZE` phis so boxing disappears from loop bodies.

### Backend, exits, and direct fast-link trampolines

- **Code generation (`target/{backend,alloc}.c`, `backends/x86_64/{trace,trace_lower}.c`)**:
  Forward linear-scan allocation (`xmm0`-`xmm13` for doubles, 12 allocatable
  GPRs), max `64 KiB` stack frame (`MAX_FRAME = 65536`) with page-by-page stack
  probing (`backends/x86_64/masm.c`) and DWARF CFI.
- **Slow exit path (`trace/exit.c`)**: Guard jumps to a stub that writes its
  exit ID and jumps to the shared handler, saving GPRs/XMMs into
  `_PyTraceExitState` and calling `_PyTrace_Exit()`, which materializes any
  virtual frames, writes dirty homes by restore action (`STORE`/`DUP`/`INT`/
  `INDEX`/`BOOL`/`DOUBLE`, never allocating), closes releases, drains
  finalizers, updates counters, and tail-calls the target.
- **Direct fast-link trampolines (`backends/x86_64/trace.c`)**: Instead of routing hot
  linked exits through `_PyTrace_Exit`, `_PyTraceTarget_LinkExit()` (for side
  traces) and `_PyTraceTarget_LinkMethodExit()` (lazily installed after
  `_PyTRACE_METHOD_EXIT_MIN_HITS = 4` hits on terminal depth-0 exits to Method
  JIT) emit a cold trampoline that checks pending finalizers (and Method JIT
  compile generation / thrash window for method exits), checks non-const
  doubles for NaN, stores dirty homes inline, tears down the trace frame, and
  tail-jumps directly to the target — patched into the exit stub via a 5-byte
  `jmp rel32`.
- **Invalidation**: Traces hold strong references only to inlined code objects.
  Unlinking restores the OSR gate (and patches fast-link stubs back to 5-byte
  NOPs); memory is reclaimed by `_PyTrace_Reclaim()` once no thread is inside
  or in a departure window.

## Validation and known gaps

**Validation** ([validation.md](validation.md)): differential reference
evaluator (`test_rop_eval`), template vs. interpreter arm checks, x64 vs. C
machine-lowering tests (`test_machine_lowerings`), perturbed log replay,
`PYTHON_TRACE=off|on|always|exits|deopt` differential & exit-fuzzing suites,
injected allocation-failure and refleak tests, assert-build honesty scopes, and
`pyjit/tools/lint_static.py --strict`.

**Known gaps**:
- Linux x86-64 GIL builds only (`Py_GIL_DISABLED` and other architectures are
  unsupported).
- Heap facts die across opaque `PYTHON` calls (no watcher-based cross-call
  heap invalidation in traces).
- No `BOOL` unboxed rep in traces (loop-carried bools stay words).
- A root recording that returns aborts; `py.Return.Ordinary` is not inlined in
  traces, and `CallEx` with `*args` still faces refusals on unsettled edges.
