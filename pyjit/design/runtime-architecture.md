# Runtime architecture

The runtime is a CPython fork with one value representation, a register IR, a
generated tail-calling interpreter, reference counting with a cycle collector,
and two native JIT tiers sharing one IR, backend, and W^X code allocator. This
page maps the tiers and links the page that owns each subsystem.
[Status](../STATUS.md) holds the selected golden, its measurements, and its
current limits.

```mermaid
flowchart TD
    SRC["Python source and stack bytecode (co_code, .pyc)"] --> REG["Layer 0: Register CFG Compiler (Python/regcfg/, Python/ir_assemble.c)"]
    ROP["Single .rop DSL (Python/register_ops/*.rop)"] --> GEN["Generated Tables (Python/jit/generated/: _PyTraceTpl, _PyJit_Ops, _PyJit_Machine)"]
    REG --> EVAL["Layer 1: Tail-Calling Evaluators (ceval_normal.c, ceval_observing.c)"]
    GEN --> EVAL
    EVAL <--> SPEC["Adaptive Specializer (specialize*.c, _PyFbHeader/_PyFbPoly)"]
    EVAL -->|"warm-up (Python/jit/core/jit.c)"| MJ["Layer 2A: 2-Tier Method JIT (Python/jit/method/, Tier-1/Tier-2 CFG SSA)"]
    GEN --> MJ
    MJ -->|"Jump.Warm OSR (Python/jit/trace/policy.c)"| TJ["Layer 2B: Trace JIT (Python/jit/trace/, virtual frames + fast-link)"]
    GEN --> TJ
    MJ --> BACK["Layer 3: Shared _PyJitIR, Regalloc & x86-64 Backend (Python/jit/{ir,target,backends/x86_64}/)"]
    TJ --> BACK
    BACK --> MEM["Layer 4: Shared W^X Code Memory & Unwind (Python/jit/core/{memory,unwind}.c)"]
    BACK -->|"exits and hand-offs"| EVAL
```

## Parts

| Part | What it is | Key runtime files | Owner page |
| --- | --- | --- | --- |
| PyValue | One 8-byte word for every Python value: inline int51, non-NaN float, tagged index, or object pointer; reference counted | `Include/internal/pycore_pyvalue.h` | [PyValue](pyvalue.md) |
| Value API | The C interface over `PyValue`, and the `PyObject *` compatibility thunks | `Include/internal/pycore_value.h` | [value API](value-api.md) |
| Register IR | 8-byte words over frame slots lowered from stack CFG; families, arms, facts, and effects declared in `.rop` | `Python/regcfg/*.c`, `Python/ir_assemble.c`, `Python/register_ops/*.rop` | [register IR](register-ir.md) |
| Interpreter | Generated tail-calling handlers; separate observing compilation for monitoring and recording; adaptive feedback | `Python/ceval_evaluator.h`, `Python/ceval_{normal,observing}.c`, `Python/specialize*.c` | [interpreter](interpreter.md), [handler and observer contract](handler-and-observer-contract.md) |
| Calls and frames | Owning frames in thread chunks, binding plans, return continuations, generators, finalizer queue | `Python/ceval_call.c`, `Python/ceval_steps.c` | [calls, frames and lifetimes](call-and-frame-lifetimes.md) |
| Debugger | Observer transactions, `f_lineno` jumps, `f_locals` writes | `Python/instrumentation.c`, `Objects/frame_jump.c` | [debugger transfers](debugger-frame-transfers.md) |
| Memory | Reference counting, cycle collection, release and reentry rules | `Python/gc.c`, `Python/gc_verify.c` | [lifetimes](lifetimes-and-language-semantics.md) |
| Native boundary | Per-thread borrow stack and parser/Clinic entry points | `Include/internal/pycore_borrow.h` | [native boundary](native-boundary.md) |
| Extensions | Private ABI, owned bridges, containerized ports | `Modules/`, `Objects/`, [ports/](../ports/README.md) | [extension API](extension-api.md) |
| Method and tracing JIT | Direct-lowering 2-tier flat-CFG SSA Method JIT, loop-tracing JIT with virtual frames and direct exit linking, shared `_PyJitIR` / `_PyJitAsm` / x86-64 backend and hot/cold arenas | `Python/jit/{core,ir,target,method,trace,backends/x86_64}/` | [JIT design](jit.md), [externs and the call backend](externs-and-call-backend.md) |
| Coding standard | Hardware/generic layering contract, 8 architectural rules, and static lint suite | `pyjit/lint/catalog.yaml`, `pyjit/tools/lint_static.py` | [coding guide](coding-guide.md) |
| Measurement | Benchmarks, timing rules, process accounting, and admission gates | `pyjit/bench/`, `pyjit/tools/` | [measurement](measurement.md), [validation](validation.md), [process accounting](process-accounting.md) |

## Shared invariants

- **Fixed Python semantics.** Descriptors, custom hooks, arbitrary-precision
  integers, object identity, exceptions, and callbacks are preserved. Every
  specialization guards the fast case and keeps the generic fallback.
- **Canonical frame homes.** A frame slot is a memory home (`frame->slots[s]`),
  not a machine register or SSA name. Every word boundary is a valid
  interpreter state so any tier can hand off at a word.
- **Explicit ownership.** A home owns its value; a borrow is a C-local view of
  an owner that must outlive it. Every handler and extern declares its contract;
  the `.rop` generator verifies it rather than inferring it.
- **No Python in release.** Finalizers and weakref callbacks queue onto a
  per-thread finalizer queue and run only at explicit drain points.
- **Zero-cost unmonitored execution.** Monitoring compiles into a separate
  observing evaluator; the normal evaluator and compiled tiers pay no
  per-instruction monitoring check.
- **Shared W^X code memory.** Both JIT tiers allocate from one 512 MiB near-text
  reservation (`Python/jit/core/memory.c`) split into upward-growing hot pages (with
  2 MiB THP promotion) and downward-growing cold pages (kept 4 KiB-paged) so every runtime call and
  hot/cold branch stays within `rel32` reach.

## Supported profile

Linux x86-64 with the GIL, built with GCC 15 (`no_callee_saved_registers`) or
clang (`preserve_none`) for guaranteed tail calls (`musttail`). Free-threaded
(`Py_GIL_DISABLED`) and 32-bit builds do not compile. Extensions are rebuilt
against the private ABI.
