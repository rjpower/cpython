# PyJIT Coding Design Guide & Architectural Rubric

> Canonical engineering standard for the PyJIT compiler, trace runtime, and
> backend (`Python/method_*.{c,h}`, `Python/trace_*.{c,h}`, `Python/jit*.c`,
> `Python/regcfg*.{c,h}`, `Include/internal/pycore_{jit,method_jit,trace,rop,ir}*.h`).
> Every scout review and cleanup pass grades modules against the rules below.

---

## 1. The Hardware-Agnostic IR & Backend Contract (V8 Maglev, Ruby ZJIT & PyJIT)

A recurring source of fragility in PyJIT is **target leakage**: generic modules
(`method_codegen.c`, `trace_manager.c`, `trace_exit.c`, `pycore_trace_target.h`)
naming x86-64 registers (`R12`, `R13`), raw opcode bytes (`0xE9`, `0xF7`),
`endbr64` (4 bytes), or 5-byte NOP patch slide lengths.

### How V8 Maglev and Ruby ZJIT Solve This
- **V8 Maglev**: Frontend builds a target-agnostic SSA CFG (`MaglevGraphBuilder` →
  `BasicBlock`s of typed `Node`s and `ControlNode`s). The linear-scan register
  allocator (`StraightForwardRegisterAllocator`) allocates abstract register
  IDs parameterized by target traits (`kContextRegister`, `kReturnRegister`,
  allocatable register masks) — it never names `r12` or `x19`. Only the
  arch-specific code generator (`src/maglev/x64/`, `src/maglev/arm64/`) and
  `MacroAssembler` know instruction encodings, ABI conventions, patchable
  deopt/OSR jumps, or CFI.
- **Ruby ZJIT (and YJIT)**: Lowers bytecode to target-agnostic SSA **HIR**
  (high-level typed IR), then to target-agnostic **LIR** (virtual registers,
  abstract `Mov`/`Add`/`Cmp`/`Jcc`/`CCall`/`PatchPoint` ops, abstract `CFP`/`EC`
  pinned-state operands queried via backend traits). Arch-specific backends
  (`asm/x86_64`, `asm/arm64`) exclusively own machine opcodes, patch-point byte
  widths, stack alignment, and calling-convention glue.

### What PyJIT's Layering Contract Must Be

PyJIT **already has** most of the right layers — we just have to stop punching
holes through them:

```
┌─────────────────────────────────────────────────────────────────────────┐
│ Layer 1: Target-Agnostic Frontends & SSA IR                             │
│   method_expand / method_inline / method_plan / trace_expand / trace_*  │
│   Language: _PyTraceIR (typed SSA ops, mem.Load/Store with alias_class, │
│             own.Close / own.CloseNoDrain, explicit FrameBuilder phases) │
│   FORBIDDEN: x86/arm register names, opcode bytes, patch lengths, ABI   │
├─────────────────────────────────────────────────────────────────────────┤
│ Layer 2: Target-Agnostic Allocation, CFG Placement & Policy             │
│   trace_alloc / method_codegen (driver) / trace_policy / jit (tiering)  │
│   Language: abstract _PyTraceReg IDs, _PyTraceTargetTrait masks         │
│             (pinned_thread_reg, pinned_frame_reg, allocatable masks),   │
│             opaque _PyJitPatchSite handles, _PyTraceDecisionReason      │
│   FORBIDDEN: R12/R13, preserve_none/SysV assumptions, 4B/5B slide math  │
├─────────────────────────────────────────────────────────────────────────┤
│ Layer 3: Target Backend (ALL arch-specific code lives ONLY here!)       │
│   Python/jit_x64_* / trace_x64* / jit_unwind.c                          │
│   Owns: X64Asm (zero raw opcode bytes outside assembler), X64CfiBuilder │
│         (lockstep stack+DWARF), ABI/preserve_none/SysV prologues &      │
│         trampolines, direct-dispatch emission, OSR/divert patch sites   │
│         (_PyJitTarget_PatchGate / UnpatchGate / PatchJump / Divert)     │
└─────────────────────────────────────────────────────────────────────────┘
```

**Concrete rule:** If you grep `Python/method_*.c`, `Python/trace_manager.c`,
`Python/trace_tree.c`, `Python/trace_exit.c`, `Python/jit.c`, or
`Include/internal/pycore_trace_target.h` for `R12`, `R13`, `RAX`, `ENDBR64`,
`NOP5`, `0xE9`, `0xF7`, `preserve_none`, `SysV`, or `"5-byte"`, the answer must
be **zero matches** (except arch-specific files clearly named `*_x64*.{c,h}`).
Pinned registers like thread/frame state are queried through target traits
(`_PyJitTarget_PinnedThreadReg()`, `_PyJitTarget_PinnedFrameReg()`), and
patching a gate or jump goes through opaque target functions
(`_PyJitTarget_PatchOsrGate(site, dest)`, `_PyJitTarget_UnpatchOsrGate(site)`,
`_PyJitTarget_DivertEntry(entry, stub)`).

---

## 2. Architectural Rubric (8 Core Rules)

### Rule 1 — Strict Platform & Target Isolation
- **Generic headers (`pycore_trace_target.h`, `pycore_trace.h`, `pycore_jit.h`, `pycore_method_jit.h`) MUST NOT expose x64 symbols, instruction byte arrays, or byte-slide lengths.**
- Move x64-only codegen (e.g., M8 prologue/epilogue/trampoline/direct-dispatch/OSR-site emission, gate/jump patching, DWARF CFI) into arch-specific files (`Python/method_x64.c` / `Python/trace_x64*.c`) behind a clean target-agnostic interface in `pycore_trace_target.h`.
- Inside `*_x64*.c`, zero raw opcode bytes (`_PyTraceCodegen_Byte(c, 0xF7)`) outside the typed `x64_asm` / `trace_x64_emit.h` assembler layer; every instruction helper atomically updates `written_gpr` and invalidates scratch caches.

### Rule 2 — Single Owner for Configuration & Environment Parsing
- **NEVER call `getenv()`, `_Py_GetEnv()`, or `_Py_get_xoption()` inside compiler, trace, regcfg, or runtime modules.**
- **ONE module (`Python/jit_config.c` / `Python/jit_log.c`)** parses all JIT/Trace/RegCFG `-X` options and `PYTHON_*` env vars **once** during interpreter initialization (`_PyJitConfig_Init(interp, config)`), validates invalid values, and stores typed fields on `interp->ceval.jit_config` / `interp->ceval.jit_log`.
- No process-global `static` mutable config/filter/dump variables (must be per-interpreter for subinterpreter safety).

### Rule 3 — Ergonomic, Zero-Boilerplate Diagnostics & Custom Formatting
- **NEVER write `if (foo_enabled()) { char buf[256]; ...; fprintf(stderr, ...); }` at call sites.**
- Provide a single channel-based logger (`JIT_LOG(interp, ch, code, fmt, ...)` / `mj_diag(...)` / `trace_diag(...)`) that:
  - Short-circuits cheaply when disabled via a single inline bitmask check,
  - Supports **custom PyJIT format specifiers** directly on the sink (`FILE *`, zero fixed-size `char name[256]` stack buffers, zero truncation, automatic `PyErr` save/restore):
    - `%C` → `PyCodeObject *` (`qualname (file:line)` or `qualname`)
    - `%W` → `_PyIRWord` (handler name)
    - `%R` → `_PyTraceRef` (`%u`)
    - Standard `%s`, `%d`, `%u`, `%zu`, `%lld`, `%p`, `%x`
  - Can be redirected cleanly to `stderr`, a file, or an in-memory buffer for testing.

### Rule 4 — Isolate `#ifdef`s at Module Boundaries
- **Default rule:** Do NOT sprinkle `#ifdef Py_HONESTY_SCOPES`, `#ifndef NDEBUG`, `#ifdef Py_REF_DEBUG`, `#ifdef Py_STATS`, or `#ifdef Py_DEBUG` inline inside algorithmic functions. Isolate conditional features behind **no-op `static inline` stubs in a header** so call sites read as straight-line C.
- **Only exception:** Genuine hot-path codegen/ABI layout choices where an inline branch cannot be constant-folded, and top-of-TU feature gates (`#ifdef _PY_JIT_SUPPORTED`).
- **Never disable a production fast path under `#ifndef Py_DEBUG`:** Debug/assert CI MUST execute the same hot codegen paths (guarding only the debug-specific check, never bypassing the whole fast path).
- **Zero dead `#ifdef`s:** Do not test `!defined(Py_GIL_DISABLED)`, `SIZEOF_VOID_P == 8`, `PY_LITTLE_ENDIAN`, or `_Py_STACK_GROWS_DOWN` inside `#ifdef _PY_JIT_SUPPORTED` (unless/until a second architecture/config is actually enabled).

### Rule 5 — One Owner for Every Policy Decision (With Structured Reasons)
- Every policy domain has **exactly one owner**; all other modules are pure executors:
  - **Trace lifecycle policy** (`trace_policy.c`): admission, warmup, backoff, root/side abort classification, side-exit arming/state (`_PyTraceExitState`), heat gating (explicit booleans — never magic `t_side == 40`!), thrash retirement, and budget eviction — recording a typed `_PyTraceDecisionReason` on every denial/eviction/unlink (never `(void)cause;`).
  - **Tiering policy** (`jit.c`): Interpreter ↔ Method JIT ↔ Trace transitions, live code-budget accounting, typed compile status (`OK`/`DEFER`/`UNCOMPILABLE`), atomic unit swap, and polymorphism visibility before OSR tracing.
  - **Method compilation planner** (`method_plan.c`): single immutable `MJWordPlan` per compile deciding lowerability, special handlers (one table), `is_leader`, `needs_body_gate`, miss fallback (`_PySpec_FbHasMissed`), and EBB merge legality.

### Rule 6 — "Pit of Success" Builders & Type-Safe Invariants
Make invalid states **compile errors or immediate assertions**, not silent runtime corruptions:
- **Typed handle newtypes** instead of overloading `uint16_t _PyTraceRef` with 3 incompatible sentinel namespaces (`0xF000`, `0xFF00`, `0xFFF1+d`, `0xFFFE`): distinct `SsaRef`, `RealFrameRef`, `VFrameRef`, `RecipeRef` structs so passing a virtual frame as a `keeper` or C-helper arg fails to compile.
- **No type-punned struct field spoofing** (`be_load_u32_at` pretending to read `AttrEntry.type_version`) and **no stack-dummy bitfield probing** (`_PyInterpreterFrame probe = {0}; probe.lltrace = 1;`). Add first-class `mem.Load{8,16,32,64}` / `mem.Store{8,16,32,64}` IR ops with explicit `alias_class`, and explicit `uint8_t flags` masks on `_PyInterpreterFrame`.
- **Effect-driven emission & checked frame lifecycle:** One builder choke point derives memory invalidation and `instr_ptr` publication from `_PyTrace_Ops[op].effects` (no manual 4-field/8-op blacklists), auto-flushes deferred recipes on block terminators/splits, and enforces `FramePhase` (`LIVE_IP_STALE` → `PUBLISHED` → `RETIRING_NODRAIN` → `POPPED_UNDELIVERED` → `DELIVERED`) with explicit `own.CloseNoDrain`.
- **Immutable blocks & shared verifier:** Never pre-allocate a word's `entry_block` and later clobber it to `EXIT_INTERPRET`; verify every Method JIT block with the same structural/rep IR verifier (`_PyTraceIR_VerifyBlockStruct`) used by the Trace JIT.
- **Lockstep CFI & safe branches:** Couple stack pointer changes (`push`/`sub rsp`) with DWARF CFI inside `CfiBuilder`, and never silently truncate `rel8` jumps in release builds.

### Rule 7 — Honest Naming, Clean Boundaries & Zero Wrapper Slop
- **No roadmap milestone codes in production identifiers** (`M8`, `P8A`, `tj95`). Use descriptive subsystem names (`_PyMethodJit_*` / `MJ*` / `mj_*`, `_PyTrace*`, `_PyJit*`). No POSIX-reserved `*_t` names (`recipe_t`).
- **No fake-public forwarding stubs or `#define` alias tables** across internal TUs. If a helper is shared across two files in the same subsystem, drop `static` and declare it in the subsystem's private `*_internal.h`.
- **No raw `extern` function declarations inside `.c` files.** Declare every cross-TU symbol in the header of the module that owns it.
- **Keep test-only harnesses out of core runtime state** (no process-global non-thread-safe `static struct armed` inside `trace_exit.c`).

### Rule 8 — Organize Files on Abstraction Boundaries (Not Line-Count Quotas)
- **Do NOT split files to satisfy an arbitrary line-count threshold** (e.g., "every file < 1,500 lines"). A cohesive 2,200-line module with one clear responsibility is far better than three 700-line shards connected by a leaky private header.
- **DO split** when a single file mixes **distinct architectural layers or responsibilities** — for example:
  - Separating **target-specific x64 emission** (`method_x64.c`) from **target-agnostic method CFG placement/allocation** (`method_codegen.c`),
  - Separating **single-owner policy** (`trace_policy.c`, `method_plan.c`, `jit_config.c`) from **execution/expansion**,
  - Separating **structural block verification** (`trace_verify.c` shared with Method JIT) from **trace-only Pass 7 proof verification** only if cleanly warranted.

---

## 3. Quick Scout Checklist (Pass/Fail Per Module)

1. **Target purity**: Any x64 register name, opcode byte, `endbr64`, `NOP5`, `preserve_none`/`SysV`, or byte-slide comment outside `*_x64*.{c,h}` / `jit_unwind.c`?
2. **Config ownership**: Any `getenv()`, `_Py_GetEnv()`, or `_Py_get_xoption()` outside `jit_config.c`?
3. **Logging hygiene**: Any `fprintf(stderr, ...)`, `char name[256]` formatting boilerplate, or unprotected `PyUnicode_AsUTF8()` in dumps?
4. **`#ifdef` discipline**: Any inline `#ifdef` that belongs behind a header no-op stub, any dead platform guard, or any `#ifndef Py_DEBUG` hiding a fast path?
5. **Policy single-owner**: Any duplicated threshold/eligibility/backoff/abort/unlink decision, magic sentinel (`t_side == 40`, overloaded `0`), or discarded reason (`(void)cause`)?
6. **Pit-of-success builders**: Any untyped sentinel namespace collision, field-ID spoofing, stack-dummy bitfield probing, manual flush/invalidation/IP-publish protocol, unchecked `rel8`, or unannotated stack adjustment?
7. **Naming & boundaries**: Any leaked milestone tag, raw `.c` `extern`, wrapper stub, or cross-layer `#include` (e.g., `trace_*` including `pycore_method_jit.h`)?
