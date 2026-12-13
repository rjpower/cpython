# PyJIT Coding Design Guide & Architectural Rubric

Canonical engineering standard for the PyJIT compiler, trace runtime, and
backend (`Python/jit/{core,ir,target,method,trace,backends/x86_64}/`,
`Python/regcfg/`, `Include/internal/pycore_{jit,rop,ir}*.h`).
Mechanical invariants are enforced by
[`pyjit/tools/lint_static.py --strict`](../tools/lint_static.py) (25 deterministic
checks in `<2s`) and `Tools/build/check_header_deps.py`, paired with the
review-lane catalog in [`pyjit/lint/catalog.yaml`](../lint/catalog.yaml)
(`interfaces`, `meta`, and `complexity` lanes; `pj-...` rule codes).

## 1. Hardware-Agnostic Layering Contract

All JIT code follows a strict three-layer boundary (analogous to V8 Maglev /
Ruby ZJIT):

```
+-------------------------------------------------------------------------+
| Layer 1: Target-Agnostic Frontends & Shared SSA IR (_PyJitIR)           |
|   Python/jit/ir/ ({ir,analysis,facts,simplify,intrinsics*}.c)           |
|   Python/jit/method/ ({jit,plan,ebb,expand,inline_*,special_*}.c,       |
|                       passes/{dom,licm,opt,pass,pea,rc,verify}.c)       |
|   Python/jit/trace/ ({loop,reduce,expand*,state,carry,eval}.c,          |
|                      passes/{fold,mem,vframe,rc,sink,dce,nan,...}.c)    |
|   Language: _PyJitIR (_PyJitRef, _PyJIT_OP_*, mem.Load/Store,           |
|             trace.TplLoad/Store, own.Close/CloseNoDrain)                |
|   FORBIDDEN: x64/arm register names, opcodes, patch lengths, ABI detail |
+-------------------------------------------------------------------------+
| Layer 2: Target-Agnostic Allocation, CFG Placement & Policy             |
|   Python/jit/target/ ({alloc,abi,backend}.c, api/jit_*target.h)         |
|   Python/jit/method/codegen.c, Python/jit/trace/{policy,manager,tree}.c |
|   Python/jit/core/ ({jit,asm,memory,config,log,policy,zone,unwind}.c)   |
|   Language: abstract _PyJitLoc, _PyTraceRegFile / _PyTraceAbi traits,   |
|             _PyJitTarget_* hooks, opaque _PyJitPatchSaved               |
|   FORBIDDEN: R12/R13, preserve_none/SysV assumptions, 4B/5B slide math  |
+-------------------------------------------------------------------------+
| Layer 3: Target Backend (ALL arch-specific code lives ONLY here)        |
|   Python/jit/backends/x86_64/ ({asm.h,masm.h,masm.c,method.c,trace.c,   |
|                                trace_lower.c,unwind.c})                 |
|   Owns: x64_* helpers (zero raw bytes outside asm.h), lockstep          |
|         stack-probe + DWARF CFI, ABI tables, OSR/divert/call patching   |
+-------------------------------------------------------------------------+
```

Generic modules (`Python/jit/core/{config,jit,log,memory,policy,zone}.c`,
`Python/jit/ir/*.c`, `Python/jit/target/*.c`, `Python/jit/method/**/*.c`,
`Python/jit/trace/**/*.c`, `Python/jit/target/api/jit_target.h`)
must contain zero matches for `R12`, `R13`, `RAX`, `ENDBR64`, `NOP5`, `0xE9`,
`0xF7`, `preserve_none`, or `SysV`. Query pinned registers and patching through
`_PyJitTarget_PinnedThreadReg()`, `_PyJitTarget_PinnedFrameReg()`, and
`_PyJitTarget_{LinkOsrSite,UnlinkOsrSite,DivertEntry,DivertGate}`.

## 2. Eight Core Rules

1. **Strict target, header-firewall & consumer isolation (`pj-target-leak`, `pj-raw-x64-outside-asm`, `pj-consumer-policy-in-shared`, `pj-include-firewall`, `pj-facade-bloat`).**
   Thin public facades (`Include/internal/pycore_jit*.h`) never pull internal
   `Python/jit/*/api/*.h` or `generated_jit_*.h` headers; generic headers never
   expose x64 symbols or byte layouts. Zero raw `_PyJitAsm_Byte()` calls outside
   `Python/jit/backends/x86_64/asm.h` and `Python/jit/core/asm.c`; every typed
   `x64_*` helper updates `a->written` and invalidates scratch caches. Method-JIT
   policy never leaks into `core/`, `ir/`, `target/`, or `trace/`.
2. **Single owner for configuration (`Python/jit/core/config.c`).**
   Never call `getenv()`, `_Py_GetEnv()`, or `_Py_get_xoption()` outside
   `Python/jit/core/config.c`. Parse and validate all `-X` options and `PYTHON_*`
   variables once in `_PyJitConfig_Init()` into `interp->ceval.jit_config`
   (per-interpreter, no mutable process globals).
3. **Zero-boilerplate channel diagnostics (`Python/jit/core/log.c`).**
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
5. **One policy owner per domain (`pj-method-policy-location`).**
   `Python/jit/trace/policy.c` owns all trace admission, heat/budget/eviction,
   abort backoff, side-exit state (`_PyTraceSideState`), and thrash retirement;
   `Python/jit/core/jit.c` and `core/policy.c` own tier transitions, budgets,
   and unit publication; `Python/jit/method/policy.h` centralizes Method JIT
   compile-time caps; `Python/jit/method/plan.c` owns per-word `MJWordInfo`
   lowerability, `MJSpecialHandler` dispatch, and EBB grouping. All other
   modules are executors.
6. **Pit-of-success IR, declarative metadata & GC/freelist invariants (`pj-sentinel-overload`, `pj-rop-init-drift`, `pj-declared-field-offsetof`, `pj-no-string-field-classify`, `pj-freelist-gc-bits-safety`, `pj-gc-link-boundary`).**
   Use explicit typed `obj.{Load,Store}Field` for fields declared in
   `Python/register_ops/lib/layouts.rop`, static generated `_PyJitOpInfo` /
   `_PyJitFieldInfo` metadata (`heap_class`, `writes_heap`, `_PyJitField_IsImmutable`),
   and typed `mem.Load{8,16,32,64}` / `trace.Tpl{Load,Store}` ops rather than
   field-ID spoofing, raw `offsetof()`, or string-prefix matching. Enforce frame
   lifecycle phases (`MJ_FRAME_LIVE` → `MJ_FRAME_IP_PUBLISHED` →
   `MJ_FRAME_RETIRED`), verify every block with `_PyJitIR_VerifyBlockStruct`,
   and couple stack moves with DWARF CFI inside `Python/jit/backends/x86_64/masm.c`.
7. **Honest naming & clean subsystem boundaries (`pj-mimalloc-internals-boundary`, `pj-cfunction-meth-value-boundary`, `pj-api-header-inline-bloat`).**
   Use descriptive subsystem names (`_PyMethodJit_*`/`MJ*`, `_PyTrace*`,
   `_PyJit*`) — never roadmap tags (`M8`, `tj95`) or POSIX `*_t` names. Share
   cross-TU helpers through subsystem `internal.h` or `api/*.h` headers (keeping
   large emitters in `.c` files); never add raw `extern` declarations in `.c`
   files or forwarding wrapper slop.
8. **Split on abstraction boundaries, not LOC quotas (`pj-overloaded-function`, `pj-shotgun-op-enum`, `pj-echo-across-tiers`).**
   Keep cohesive single-responsibility modules together (including uniform IR
   dispatch switches). Split only along architectural seams (e.g., policy vs.
   execution, target-neutral `Python/jit/method/codegen.c` vs. x64
   `Python/jit/backends/x86_64/method.c`) and consolidate shared logic in
   `Python/jit/ir/` (and `intrinsics.def`) rather than echoing optimizations
   across tiers.

## 3. Enforcement

Run both checks on every runtime change:

```bash
python3 pyjit/tools/lint_static.py --strict
python3 .../worktrees/tj95/Tools/build/check_header_deps.py .../build/tj95-release
```

`lint_static.py --strict` runs all **25 deterministic `pj-*` checks** in `<2s`.
Use `/* noqa: pj-<code> */` only for documented line-level exceptions. See
[`pyjit/lint/catalog.yaml`](../lint/catalog.yaml) for all 25 mechanical rules,
advisory rules, and review-lane prompts.
