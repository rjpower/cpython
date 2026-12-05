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
| 2. Interpreter | A register interpreter, generated from the `.rop` register families, with explicit ownership and observation APIs | Tail-calling interpreter + single-ended `[header \| slots[]]` frame stack (`F8A`) + unrolled native call fast path (`C10`); `0.912x` insns on 29 kernels vs golden87 | Placement outliers deferred |
| 3. Tracing & Baseline JIT | Copy-and-patch baseline + hot-loop SSA tracing JIT over `.rop` templates with virtual inlined frames, direct side-exit linking, W^X sub-page slab allocator, principled tree budgets/eviction, and refusal elimination | **COMPLETE (`05a77b4926a`, `pyjit-golden-20261204-stage3-final`)**: `0.7889x` insns on 29 kernels vs golden87 (~`0.691x` upstream; **117** compiled / **15** refused loops, 4 causes, 0 call aborts); 16-app timing `1.066x` on (6 apps beat golden87); all `M8` prerequisites (`M9`, `T10`, `F8A`, `M8-Prep`) landed | None (Stage 3 closed) |
| 4. SSA Method JIT (`M8`) | Lightweight Maglev/ZJIT-style flat-CFG SSA method compiler lowering `.rop` templates directly through `_PyTraceIns`/`trace_x64`, replacing bloated copy-and-patch stencils on hot loopless/polymorphic methods | All prerequisites landed (`M9` sub-page allocator, `T10` tier-agnostic `_PyCodeExec.compiled_entry` seam, `F8A` single-ended frames, `M8-Prep` decoupled `trace_x64_lower.c` + 64 KiB stack-probe prologue + deduplicated exit metadata); proven opportunity on flat OOP apps (`1.066x` on vs golden87) | Flat-CFG SSA frontend over `.rop` `TplBlock`s + `_PyFbPoly`, dominator-scoped facts/CSE, CFG register allocation & edge moves, OSR to loop traces |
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
