# Roadmap

Stages describe outcomes and gates. [STATUS](STATUS.md) holds the current
golden, qualification, measurements, and Iter 12+ next steps.

```mermaid
flowchart LR
    Runtime[1 Runtime] --> Baseline[2 Interpreter]
    Baseline --> Trace[3 Tracing JIT]
    Trace --> Method[4 SSA Method JIT]
    Method --> Stage5[5 Emitter & Perf]
    Stage5 --> Stage6[6 .rop C-Calls & Attr]
    Stage6 --> Stage7["7+ 2x Real-World (0.50x)"]
    Runtime --> Extensions[Extensions]
```

| Stage | Outcome | Done | Remains |
| --- | --- | --- | --- |
| 1. Runtime | Canonical 8-byte `PyValue` across frames, containers, and attributes; RC + cyclic GC; owning native boundaries (x86-64, GIL) | Integrated; full suites pass | None |
| 2. Interpreter | Register interpreter generated from `.rop` families with explicit ownership, single-ended `[header \| slots[]]` frames (`F8A`), and unrolled native calls (`C10`) | `0.912×` insns on 29 kernels vs `golden87` | Placement outliers deferred |
| 3. Tracing JIT | Hot-loop SSA tracing JIT over `.rop` templates with virtual inlined frames, direct side-exit linking, W^X sub-page slabs, tree budgets/eviction, and refusal elimination | **Closed** (`05a77b4926a`, `stage3-final`): `0.7889×` insns on 29 kernels vs `golden87`, 0 call aborts | None |
| 4. SSA Method JIT | Flat-CFG SSA method compiler (`M8`) with EBB CSE, direct dispatch, small-callee inlining, full copy-and-patch stencil retirement (−4,703 L), and Neon cleanup | **Closed** (`7d14f5a0a9b` / `61b234ba6e1`): 4-build forge green | None |
| 5. Unified Emitter & Perf | 3-layer `_PyJitAsm` backend, generated `_PyJitOp_*` aspects, trace anti-thrash, bounce-free trap lowering, L1 type cache, −42.2% method-JIT code size | **Closed** (`5a609ecdb88`): 8-app `0.862×`, 29-kernel `0.542×` vs upstream | None |
| 6. `.rop` C-Calls & Attr | Canonical `.rop` direct `METH_VALUE` C-calls, per-site method dispatch, 2-way L1 megamorphic attr cache, Trace extern return facts & direct Trace→Method exit stubs | **Closed** (`b4b765622bc`, `3,004/3,004` forge green): 16-app `0.906×`, 29-kernel `0.525×` | None |
| 7+. Path to `0.50×` (2×) | Reach **`0.50×`** across the 16-app real-world suite via the recurring 4-phase loop | **Iter 1–11 complete** ([STATUS](STATUS.md)): 16-app **`0.906× → 0.6712×`** (−25.9%, 16/16 beat `golden87`), 29-kernel **`0.525× → 0.4524×`**, `lint_static == 0` (64B frames, `_Py_NO_GC_HEAD`, 2-tier SSA, direct `call rel32`, 4-way L1 cache, probation trace policy, freelists) | **−25.5%** wall left across 5 structural walls (Alloc/RC/GC, 32 KiB L1d type cache, inline `Cont/Op`, `Calls`, short-trip trace compile) |
| Extensions | Incremental source ports, then a deliberately opaque API | Core and bundled modules ported to owning bridges | Wider ports wait until the API settles |

Stage 7+ focuses on the **Method JIT** (`20.76%` of 10-app cycles vs `3.57%`
Trace JIT) and universal runtime/allocation bottlenecks across all 16 real-world
apps, where the irreducible C-kernel floor is `9.40%` (`90.6%` addressable).
Separate **LIR** and **inline short strings** remain intentionally skipped.

Each iteration executes the recurring 4-phase loop with local-only golden
tagging; see [PROCESS](PROCESS.md). Extensions exit for a declared profile when
its modules rebuild and pass behavior, ownership, exception, and resource tests.

Workstreams run in parallel when file ownership is disjoint. The integrator
validates composition and stage exit evidence. See
[runtime-architecture.md](design/runtime-architecture.md) for runtime contracts
and [STATUS](STATUS.md) for current gaps and next steps.
