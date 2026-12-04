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
| 2. Interpreter | A register interpreter, generated from the `.rop` register families, with explicit ownership and observation APIs | Tail-calling interpreter; 0.962 of golden87 (0.843 derived over upstream) | Placement-driven timing outliers (deferred by decision) |
| 3. Baseline JIT | Copy-and-patch from the interpreter's own arms; every word boundary is an interpreter state | Selected; per-site exact calls & returns; default mode 0.835 of golden87 (0.731 derived over upstream) | Honesty checks in the stencils |
| 4. Tracing JIT | Hot-loop compilation to SSA from the same families, with exits through the frame slots to baseline code or the interpreter | Recording, passes, peeling, direct typed extern calls, bound bodies, inlined calls with virtual frames, infallible exits; 0 call aborts (136 closed / 91 compiled loops) | Polymorphic receivers & inlined side exits, recordings surviving returns, general allocation sinking, backlog #802/#803 |
| 5. Extensions | Incremental source ports, then a deliberately opaque API | Core and bundled modules ported to the owning bridges | Wider ports wait until the API settles |

An optimizing method tier waits for evidence that traces leave a gap.

Stage 4 exits when trace execution, side exits, frame reconstruction,
exceptions, native boundaries, invalidation and code lifetime are tested and
measured on representative workloads. Stage 5 exits for a declared profile when
its extensions rebuild and pass behavior, ownership, exception and resource
tests.

Workstreams run in parallel when file ownership is disjoint. The integrator
validates composition and stage exit evidence. The [architecture](design/runtime-architecture.md)
and linked designs define the contracts; STATUS lists next steps.
