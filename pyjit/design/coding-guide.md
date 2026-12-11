# PyJIT Coding Design Guide & Architectural Rubric

Canonical engineering standard for the PyJIT compiler, trace runtime, and
backend (`Python/method_*.{c,h}`, `Python/trace_*.{c,h}`, `Python/jit*.{c,h}`,
`Python/regcfg*.{c,h}`, `Include/internal/pycore_{jit,method_jit,trace,rop,ir}*.h`).
Mechanical invariants are enforced by
[`pyjit/tools/lint_static.py --strict`](../tools/lint_static.py) and paired
with the review-lane catalog in [`pyjit/lint/catalog.yaml`](../lint/catalog.yaml)
(`interfaces`, `meta`, and `complexity` lanes; `pj-...` rule codes).

## 1. Hardware-Agnostic Layering Contract

All JIT code follows a strict three-layer boundary (analogous to V8 Maglev /
Ruby ZJIT):

```
+-------------------------------------------------------------------------+
| Layer 1: Target-Agnostic Frontends & Shared SSA IR (_PyJitIR)           |
|   method_{plan,ebb,expand,inline_*,opt,pea,special_*}.c                 |
|   trace_{loop,reduce,expand*,state,vframe,facts,fold,mem,rc,sink,...}.c |
|   Language: _PyJitIR (_PyJitRef, _PyJIT_OP_*, mem.Load/Store,           |
|             trace.TplLoad/Store, own.Close/CloseNoDrain)                |
|   FORBIDDEN: x64/arm register names, opcodes, patch lengths, ABI detail |
+-------------------------------------------------------------------------+
| Layer 2: Target-Agnostic Allocation, CFG Placement & Policy             |
|   trace_alloc.c / trace_abi.c / trace_backend.c / method_codegen.c      |
|   trace_policy.c / jit.c / jit_asm.c (_PyJitAsm) / jit_memory.c         |
|   Language: abstract _PyJitLoc, _PyTraceRegFile / _PyTraceAbi traits,   |
|             _PyJitTarget_* hooks, opaque _PyJitPatchSaved               |
|   FORBIDDEN: R12/R13, preserve_none/SysV assumptions, 4B/5B slide math  |
+-------------------------------------------------------------------------+
| Layer 3: Target Backend (ALL arch-specific code lives ONLY here)        |
|   jit_x64_asm.h (typed encoder) / jit_x64_masm.c (MacroAssembler &      |
|   patching) / trace_x64.c / trace_x64_lower.c / method_x64.c / unwind   |
|   Owns: x64_* helpers (zero raw bytes outside jit_x64_asm.h), lockstep  |
|         stack-probe + DWARF CFI, ABI tables, OSR/divert/call patching   |
+-------------------------------------------------------------------------+
```

Generic modules (`Python/method_*.c` except `method_x64.c`, `Python/trace_*.c`
except `trace_x64*.c`, `Python/jit.c`, `Include/internal/pycore_jit_target.h`)
must contain zero matches for `R12`, `R13`, `RAX`, `ENDBR64`, `NOP5`, `0xE9`,
`0xF7`, `preserve_none`, or `SysV`. Query pinned registers and patching through
`_PyJitTarget_PinnedThreadReg()`, `_PyJitTarget_PinnedFrameReg()`, and
`_PyJitTarget_{LinkOsrSite,UnlinkOsrSite,DivertEntry,DivertGate}`.

## 2. Eight Core Rules

1. **Strict target & consumer isolation (`pj-target-leak`, `pj-raw-x64-outside-asm`, `pj-consumer-policy-in-shared`).**
   Generic headers (`pycore_jit_target.h`, `pycore_jit_asm.h`, `pycore_jit.h`,
   `pycore_method_jit.h`, `pycore_trace.h`) never expose x64 symbols or byte
   layouts. Zero raw `_PyJitAsm_Byte()` calls outside `Python/jit/backends/x86_64/jit_x64_asm.h`;
   every typed `x64_*` helper updates `a->written` and invalidates scratch
   caches. Method-JIT policy never leaks into shared `jit_*` or `trace_*`.
2. **Single owner for configuration (`Python/jit_config.c`).**
   Never call `getenv()`, `_Py_GetEnv()`, or `_Py_get_xoption()` outside
   `jit_config.c`. Parse and validate all `-X` options and `PYTHON_*` variables
   once in `_PyJitConfig_Init()` into `interp->ceval.jit_config` (per-interpreter,
   no mutable process globals).
3. **Zero-boilerplate channel diagnostics (`Python/jit_log.c`).**
   Use `JIT_LOG(interp, ch, code, fmt, ...)` / `JIT_LOG_CONT(...)` instead of
   ad-hoc `fprintf(stderr, ...)` and fixed `char name[256]` stack buffers. The
   logger short-circuits via an inline bitmask test, saves/restores `PyErr`,
   supports `%C` (`PyCodeObject *`), `%W` (`_PyIRWord`), `%R` (`_PyJitRef`),
   and `%B` (block id), and redirects cleanly to files or memory buffers.
4. **Isolate `#ifdef`s and keep debug fast-path parity (`pj-ifdef-inline-leak`, `pj-missing-fast-path-debug-parity`).**
   Wrap conditional hooks (`Py_HONESTY_SCOPES`, `Py_STATS`, `Py_DEBUG`) behind
   header `static inline` no-op stubs instead of sprinkling `#ifdef` inside
   logic. Never bypass a production fast path under `#ifndef Py_DEBUG` or
   `#ifndef Py_REF_DEBUG`. Avoid dead platform guards inside `#ifdef _PY_JIT_SUPPORTED`.
5. **One policy owner per domain.**
   `trace_policy.c` owns all trace admission, heat/budget/eviction, abort
   backoff, side-exit state (`_PyTraceSideState`), and thrash retirement;
   `jit.c` owns tier transitions, budgets, and unit publication; `method_plan.c`
   owns per-word `MJWordInfo` lowerability, `MJSpecialHandler` dispatch, and
   EBB grouping. All other modules are executors.
6. **Pit-of-success IR & builders (`pj-sentinel-overload`, `pj-rop-init-drift`).**
   Use explicit typed memory ops (`mem.Load{8,16,32,64}`, `mem.Store{8,16,32,64}`,
   `trace.TplLoad`, `trace.TplStore`) and `_PyJitOp_*` aspects rather than
   field-ID spoofing or overloaded sentinel namespaces. Enforce frame lifecycle
   phases (`MJ_FRAME_LIVE` → `MJ_FRAME_IP_PUBLISHED` → `MJ_FRAME_RETIRED`),
   verify every Method JIT and Trace JIT block with the shared structural
   verifier (`_PyJitIR_VerifyBlockStruct`), and couple stack moves with DWARF
   CFI inside `jit_x64_masm.c`.
7. **Honest naming & clean boundaries.**
   Use descriptive subsystem names (`_PyMethodJit_*`/`MJ*`, `_PyTrace*`,
   `_PyJit*`) — never roadmap tags (`M8`, `tj95`) or POSIX `*_t` names. Share
   cross-TU helpers through private `*_internal.h` headers; never add raw
   `extern` declarations in `.c` files or forwarding wrapper slop.
8. **Split on abstraction boundaries, not LOC quotas (`pj-overloaded-function`, `pj-shotgun-op-enum`, `pj-echo-across-tiers`).**
   Keep cohesive single-responsibility modules together (including uniform IR
   dispatch switches). Split only along architectural seams (e.g., policy vs.
   execution, target-neutral `method_codegen.c` vs. x64 `method_x64.c`) and
   consolidate shared logic rather than echoing optimizations across tiers.

## 3. Enforcement

Run `python3 pyjit/tools/lint_static.py --strict` on every runtime change (all
7 deterministic checks in `<2s`: `pj-raw-x64-outside-asm`,
`pj-consumer-policy-in-shared`, `pj-target-leak`,
`pj-missing-fast-path-debug-parity`, `pj-shotgun-op-enum`,
`pj-overloaded-function`, `pj-rop-init-drift`). Use `/* noqa: pj-<code> */`
only for documented line-level exceptions. See
[`pyjit/lint/catalog.yaml`](../lint/catalog.yaml) for full rule definitions and
review-lane prompts.
