# Roadmap

Stages describe outcomes and gates. [STATUS](STATUS.md) has the current
qualification and measurements.

```mermaid
flowchart LR
    Runtime[1 Runtime] --> Baseline[2 Interpreter]
    Baseline --> Method[3 Baseline JIT]
    Method --> Trace[4 Tracing JIT]
    Runtime --> Extensions[5 Extensions]
```

| Stage | Outcome | Done | Remains |
| --- | --- | --- | --- |
| 1. Runtime | One runtime with canonical eight-byte values across frames, containers and attributes, reference counting with cyclic collection, and owning native boundaries (x86-64, GIL build) | Integrated; the full suites pass | None |
| 2. Interpreter | A register interpreter, generated from the `.rop` register families, with explicit ownership and observation APIs | Tail-calling interpreter; `0.926x` insns on 29 kernels (`0.996x` time across 16 apps vs golden87) | Single-ended frame stack & contiguous call windows (`F8`); placement outliers deferred |
| 3. Tracing & Baseline JIT | Copy-and-patch baseline + hot-loop SSA tracing JIT over `.rop` templates with virtual inlined frames, direct side-exit linking, and refusal elimination | `0.803x` insns on 29 kernels vs golden87 (`106` compiled / `24` refused loops, 0 call aborts); inlined side traces & direct x64 side links | Wave 3C: sub-page `jit_memory.c` allocator, principled side-trace tree budgets & steady-state exit arming (`T9`), `BranchTruth.Bool` (`B9`), observability (`-X jit_perf_map`, `trace_summary`) |
| 4. SSA Method JIT (`M8`) | Lightweight Maglev/ZJIT-style flat-CFG SSA method compiler lowering `.rop` templates directly through `_PyTraceIns`/`trace_x64`, replacing bloated copy-and-patch stencils on hot loopless/polymorphic methods | Proven need on 16 real-world apps (`1.113x` on vs `0.996x` off due to copy-and-patch iTLB bloat & non-loop ORM/parser methods) | Sub-page allocator + tier-agnostic `_PyCodeExec` dispatch + shared `trace_x64_lower` decoupling, then flat-CFG SSA frontend, dominator-scoped facts/CSE, CFG register allocation & compact deopt snapshots |
| 5. Extensions | Incremental source ports, then a deliberately opaque API | Core and bundled modules ported to the owning bridges | Wider ports wait until the API settles |

Stage 4 replaces copy-and-patch stencils rather than stacking another tier on
top: hot loopless and polymorphic methods compile directly to compact SSA
native code (~20–40 B/word vs ~250 B/word copy-and-patch), while hot loops
continue to benefit from path-specialized tracing.

Stage 4 exits when trace execution, side exits, frame reconstruction,
exceptions, native boundaries, invalidation and code lifetime are tested and
measured on representative workloads. Stage 5 exits for a declared profile when
its extensions rebuild and pass behavior, ownership, exception and resource
tests.

Workstreams run in parallel when file ownership is disjoint. The integrator
validates composition and stage exit evidence. The [architecture](design/runtime-architecture.md)
and linked designs define the contracts; STATUS lists next steps.
