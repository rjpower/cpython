# Roadmap

Stages describe outcomes and gates. [STATUS](STATUS.md) has the current
qualification and measurements.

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
| 1. Runtime | One runtime with canonical eight-byte values across frames, containers and attributes, reference counting with cyclic collection, and owning native boundaries (x86-64, GIL build) | Integrated; the full suites pass | None |
| 2. Interpreter | A register interpreter, generated from the `.rop` register families, with explicit ownership and observation APIs | Tail-calling interpreter + single-ended `[header \| slots[]]` frame stack (`F8A`) + unrolled native call fast path (`C10`); `0.912x` insns on 29 kernels vs golden87 | Placement outliers deferred |
| 3. Tracing & Baseline JIT | Copy-and-patch baseline + hot-loop SSA tracing JIT over `.rop` templates with virtual inlined frames, direct side-exit linking, W^X sub-page slab allocator, principled tree budgets/eviction, and refusal elimination | **COMPLETE (`05a77b4926a`, `pyjit-golden-20261204-stage3-final`)**: `0.7889x` insns on 29 kernels vs golden87 (~`0.691x` upstream; **117** compiled / **15** refused loops, 4 causes, 0 call aborts); all `M8` prerequisites landed | None (Stage 3 closed) |
| 4. SSA Method JIT (`M8`) | Lightweight Maglev/ZJIT-style flat-CFG SSA method compiler lowering `.rop` templates directly through `_PyJitIR`/`trace_x64`, replacing bloated copy-and-patch stencils on hot loopless/polymorphic methods | **COMPLETE (`7d14f5a0a9b`, `pyjit-golden-20261205-stage4-m8-final`)**: flat-CFG SSA compiler with EBB CSE, direct dispatch, depth-2 small-callee inlining, and full stencil retirement (`-4,703` net lines); Neon architectural cleanup (`61b234ba6e1`) | None (Stage 4 closed) |
| 5. Unified Emitter, Anti-Thrash & Perf | 3-layer V8-style backend (`_PyJitAsm`), generated op aspects (`_PyJitOp_*`), holistic trace anti-thrash, bounce-free Method-JIT trap lowering, L1 megamorphic type cache, and `-42.2%` Method-JIT code size | **COMPLETE (`5a609ecdb88`, `pyjit-golden-20261206-trackb-calls-codesize`)**: 8-app `0.862×`, 29 kernels `0.542×` vs upstream; 4-build forge green | None (Stage 5 closed) |
| 6. `.rop` C-Calls, Method-JIT Speed & Trace Hygiene | Canonical `.rop` C-call predicates & direct `METH_VALUE` calls, per-site Method-JIT dispatch + cross-block register carry, 2-way 64B L1 megamorphic attr cache, Trace extern return facts + read-only RC cancellation + direct Trace→Method exit stubs | **COMPLETE (`b4b765622bc`, `pyjit-golden-20261206-stage6-3-direct-ccalls-trace-hygiene`)**: **`3,004/3,004`** forge green; 8-app **`0.818×`**, full 14/16-app **`0.906×`** (`0.895×` vs `golden87`), 29 kernels **`0.525×`** vs upstream ([baseline archive](results/stage6_16app_baseline/cross_app_2x_amdahl_report.md)) | None (Stage 6 closed) |
| 7+. Path to 2× Real-World Speed | Reach **`0.50×` (`2.00×` faster than upstream CPython)** across the full 16-app real-world suite via 6 general levers (skipping LIR and inline short strings for now), executed through the recurring 4-phase loop (`reflect & analyze → cleanup → speedup → commit`) | Baseline archived ([results/stage6_16app_baseline/](results/stage6_16app_baseline/cross_app_2x_amdahl_report.md)) & lint infra live ([lint/catalog.yaml](lint/catalog.yaml), [tools/lint_static.py](tools/lint_static.py)) | 1. Tier-2 Method CFG SSA + code size; 2. Generalized inlining & call/frame ABI; 3. Inline containers/dict/set/str & O(1) `isinstance`; 4. Allocation sinking, lazy GC-track & fast alloc/dealloc; 5. Inline megamorphic attr + shape specialization; 6. Two-tier compilation hygiene |
| Extensions | Incremental source ports, then a deliberately opaque API | Core and bundled modules ported to the owning bridges | Wider ports wait until the API settles |

Stage 7+ focuses on the **Method JIT** (86% of real-world JIT cycles) and
universal runtime/allocation bottlenecks across all 16 real-world apps, where
the irreducible C-kernel floor is only `9.9%` (`90.1%` addressable). Separate
**LIR** and **inline short strings** are intentionally skipped right now to keep
effort concentrated on the 6 general levers.

Each Stage 7+ iteration runs the 4-phase loop (`reflect & analyze → cleanup →
speedup → commit`) with local-only golden tagging (`git branch -f pyjit/golden
HEAD` + local `git tag`; no `promote.py` until re-enabled). Extensions exit for
a declared profile when its modules rebuild and pass behavior, ownership,
exception and resource tests.

Workstreams run in parallel when file ownership is disjoint. The integrator
validates composition and stage exit evidence. The [architecture](design/runtime-architecture.md)
and linked designs define the contracts; STATUS lists next steps.
