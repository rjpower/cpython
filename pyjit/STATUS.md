# Project status

## Live state

**Selected: `pyjit/golden` at `5eb469e9324`, 2026-12-04** (tag
`pyjit-golden-20261204-wave3c`; Stage 3 Wave 3C — M9 sub-page W^X slab
allocator, T9O9 trace-tree/cache budgets & observability, B9 `BranchTruth.Keep*`
specialization & false-path `isinstance` settlement, plus 6.5× faster
`test_rop_generator`).
It fast-forwards from wave3b (`9aaaf50b8e0`, tag
`pyjit-golden-20261204-wave3b`), wave3a-clean (`f3f04ab8bab`, tag
`pyjit-golden-20261204-wave3a-clean`), wave3a (`42bb0119867`, tag
`pyjit-golden-20261204-wave3a`), modular96 (`ac0ff88f14b`, tag
`pyjit-golden-20261203-modular96`), clean96 (`9ebeff21273`, tag
`pyjit-golden-20261203-clean96`), frames96 (`62833e39b71`, tag
`pyjit-golden-20261203-frames96`; round tj96, stage 2), and struct96
(`412063ffe16`, tag `pyjit-golden-20261202-struct96`). Earlier goldens are
tags (`pyjit-golden-*`).

What the runtime does:
- Traces see through their own operations: container bodies are visible,
  identity flows through `own.Dup`, and refcounts follow facts.
- Float guards are per operand, NaN is checked only where a double becomes a
  word, and loops are peeled so invariant guards and loads leave them.
- Every leaf is an `extern dialect.Name` with a C prototype checked at build
  time. Traces call externs directly under their own C signatures. Calls
  flush by re-entry class. Assert builds check each extern's declared
  effects at run time.
- The register compiler (`regcfg`), specializer (`specialize`), and `.rop`
  leaves (`Include/internal/pycore_rop_leaves.h`) are modularized into focused
  translation units (`regcfg_{translate,rules,compact,verify}.c`,
  `specialize_{attr,call}.c`), decoupling `trace_ir.c` from `ceval_shared.h`.
- The trace compiler is modularized across `trace_reduce`, `trace_expand`
  (`trace_expand_calls`, `trace_expand_spans`), `trace_state`, `trace_carry`,
  `trace_loop`, and `trace_vframe`; the x86-64 backend is split into
  `trace_x64_emit.h` (encoder), `trace_x64.c` (ABI, moves, calls, stubs), and
  `trace_x64_lower.c` (machine lowerings). Optimizer rules (`lib/rules.rop`)
  and machine lowerings (`lib/machine.rop`, `lib/x64.rop`) are declared and
  generated.
- Core primitives run one bound body in every tier: `len`, `isinstance`,
  `abs`, `min`, `max`, the `math` functions, `list.append`, and `enumerate`
  over a list (with pair reuse in the interpreter and allocation sinking in
  traces).
- **Stage 2 frame contract & calls:**
  - Code-invariant header writes live in `py.Start` (`exec->start`);
    `_PyFrame_Materialize` shares the image writer across C entry, callee
    start, and trace exits.
  - Thread frames borrow `f_executable` from `f_funcobj` (guarded by `cold`
    / `owns_code` on `__code__` assignment), derive `f_builtins` from
    `f_funcobj` (keeping `f_globals` stored), track `depth` per frame with
    a single soft depth limit for recursion and polls, and use a PEP 523
    watcher instead of a per-call test.
  - `py.Return` carries `nlocals`/`nconst` immediates (`own.RetireFixed`);
    `Call.Exact`, `Call.BoundExact` and `Return.Empty` are emitted per site
    (no longer outlined).
  - `Call.Init` runs without the cleanup shim (using `Completion.Call`),
    `Add.PyMethod`/`Binary.PyMethod` are exact inlinable calls, and logged
    generic calls inline or run opaquely (call aborts across the 29 kernels:
    183 → 0).
  - **Virtual inlined frames:** inlined callees stay virtual in traces and
    materialize outermost first only at declared escapes (`PYTHON`, `FRAME`,
    `DRAINS`) or exits, with hoisted room/depth guards and verifier
    invariants I1–I4.
- **Stage 3 Wave 3A (dicts/shapes, polymorphic calls & spans) + abstraction cleanup:**
  - Borrowed-hit `GetItem.Dict` (`_PyDict_TryGetFastBorrow`: non-reentering
    exact `str` + inline `int` dict probe, combined & split, zero
    `trace.Flush`/`obj.Subscript` on hit).
  - `GetAttr.PolyInstance` multi-shape/multi-type specialization and settled
    `AttrWrite.Instance` / `AttrWrite.Hint` trace lowering (9 + 3 → 0 refused).
  - 4-way `Call.PolyExact` polymorphic exact/bound-method inline cache (with
    proven-alternation promotion and inlined leaf helpers), settled
    `MaterializeKwargs.Pending`, and residual trace support for `CallEx.*`,
    `GetAttr.Property`, and `GetItem.Getitem`.
  - First-class `Span<O>` trace-op lowering (`obj.BuildList`, `obj.BuildMap`,
    `obj.BuildSet`, `obj.JoinText`, `obj.SliceFromParts` lowered directly in
    `rop_trace_ops.py` with gathered `trace.Slot` buffers — zero shadow
    externs, `PyDict_Type`/`PySet_Type` exactness preserved).
  - Unified `_PyFbPoly` allocation and dead `tp_version_tag` pruning across
    `PolyShape`, `PolyInstance`, `PolyMethod`, and `Call.PolyExact`, driven by
    the `.rop` `poly` arm modifier (`_PyRop_Arms[].poly`), `binds_args`
    metadata on `-> NewFrame` externs (`_PyTraceOpInfo.binds_args`),
    `_PyThreadState_HasFrameSpace(tstate, nslots)`, and `elided_walk_stop()`
    in `trace_verify.c`.
- **Stage 3 Wave 3B (inlined side traces, direct side-exit linking, refusal elimination & optimizer passes):**
  - `P8B`: linked side-trace jumps (`info->link != NULL`) and side-recording
    starts are excluded from `_PyTrace_TreeExit` thrash accounting; exits
    inside depth ≥ 1 inlined callees (`info->nframes > 1`) arm, record,
    compile, and verify with per-frame `kinds[]` and pre-existing entry frame
    chains; direct x86-64 side-exit linking (`_PyTraceTarget_LinkExit` /
    `_PyTraceTarget_UnlinkExit`) patches a 5-byte NOP at non-kernel exit stubs
    to a compact direct trampoline storing dirty homes inline and jumping
    directly to `side->entry` without calling `_PyTrace_Exit`.
  - `R8`: shared unowned-destination home publishing in `trace_expand_spans.c`
    clears all `Build.Map` unowned-dst refusals; `extern call.ResidualBinary`
    (`_PyRop_ResidualBinary`) routes adapted/mega `Binary.Generic`,
    `Add.Generic`, `GetAttr.Generic`, and untraceable `GetAttr.*` to
    `RESIDUAL_OP_BLOCK` (while letting unadapted `Add/Binary.Generic` specialize
    to `PyMethod` for inlining); new trace optimizer passes cover `None`/const/
    exact-type facts (`trace_facts.c`), algebraic identities & multi-case CSE
    (`trace_fold.c`), exact static `Object.type` load folding (`trace_mem.c`),
    `skip_home_keepers` + `borrow_holds` + `cancel_uncounted_dup` (`trace_rc.c`),
    and `elide_sunk_guards` (`trace_sink.c`).
- **Stage 3 Wave 3C (sub-page allocator, trace-tree budgets, observability & `BranchTruth.Keep*`):**
  - `M9`: W^X-preserving sub-page executable slab allocator in `Python/jit_memory.c`
    (16-byte aligned blocks < 4 KiB packed into shared `JitSlab` pages with
    out-of-band metadata, per-granule `unsealed_bits` RW/RX tracking, and page
    reclamation; cuts executable pages −31.8% on `hexiom`, −12.9% on
    `sqlalchemy_declarative`, −12.0% on `docutils` — also clears Stage 4 Blocker #1).
  - `T9O9`: principled trace-tree & cache policy (`_PyTRACE_T_SIDE = 40`,
    `_PyTRACE_MAX_SIDES = 24`, `_PyTRACE_MAX_SIDE_DEPTH = 4`, 128 KiB per-tree
    and 2 MiB global trace code budgets overridable via `PYTHON_TRACE_CODE_BUDGET`,
    peeled-prefix loop-header exit suppression, exit-rate heat gating, accurate
    post-peel iteration counting, and `window_exits` reset on side installation);
    observability via `-X jit_perf_map` / `PYTHON_JIT_PERF_MAP=1` (fixing the
    `-X perf` tracing blackout with `py::trace:root:` / `py::trace:side:` names),
    `_testinternalcapi.trace_summary()`, and `-X trace_dump=summary`.
  - `B9`: keep-mode `BranchTruth.Keep{Bool,Int,Float,List,None,Str,Plain,Slot}`
    specialization in `truth.rop` (unlocking `richards`'s `and`/`or` boolean
    guards: `BranchTruth.Generic` 12 → 0, **−17.43%** on `richards` with 1.61M
    linked exits!) and logged-type false-path `builtins.Isinstance` settlement
    in `trace_expand.c`/`trace_reduce.c` (clearing all 8 `BranchTruth.Bool`
    edge-mismatch refused loops!).
  - `test_rop_generator.py` tightened 6.47× (295.3s → 43.8s assert / 28.7s
    release, 188/188 tests preserved).
- `PYTHON_TRACE` is on by default.

The census over the 29 kernels (`T/bench/wave3c-final/`): **116 compiled / 17
refused loops** (373 compiled / 56 refused logs, down to **6 refusal causes**
from 45 refused loops on `frames96`; call aborts remain 0). Full **753-module**
suites pass on remote Clang release, remote Clang asserts, GCC release, and
GCC assert with `PYTHON_JIT=on` (`iris-forge --workers 32` + local runs for
container/srcdir-excluded tests).

Steady-state 29-kernel instruction counts (`5eb469e9324`):
- vs Wave 3B (`9aaaf50b8e0`): **-1.15% geomean** tracing on (`0.9885x`), flat
  tracing off (`0.9999x`); led by `richards` (**-17.43%**, `0.7142x` vs
  `golden87`), `regex_compile` (**-4.81%**), `fannkuch` (**-3.19%**, `0.8802x`
  vs `frames96`), `xml_etree_generate` (**-2.59%**), `xml_etree_process`
  (**-2.54%**), and `float` (**-1.50%**, `0.4481x` vs `golden87`).
- vs frozen `frames96` (`62833e39b71`): **-0.27% geomean** tracing off
  (`0.9973x`), **-2.36% geomean** tracing on (`0.9764x`).
- vs frozen `golden87` (`684a98eb30e`, JIT off): **0.9263x** tracing off and
  **0.7938x** tracing on (**−20.62%**, derived ~0.695x upstream CPython!).

16 real-world pyperformance apps CPU-15 timing (`T/ho/out/wave3c.md`, 2
interleaved rounds vs `golden87-release`, 2026-12-04; unified 45-benchmark
target suite):
- `PYTHON_JIT=off` vs `golden87-release`: **`1.000x` geomean** (parity with
  upstream CPython 3.16; `tomli_loads` `0.869x`, `networkx_k_core` `0.960x`,
  `argparse_many_optionals` `0.965x`, `mako` `0.974x`, `pyflate` `0.980x`).
- `PYTHON_JIT=on` vs `golden87-release`: **`1.063x` geomean** (**−4.5%** vs
  Wave 3B `1.113x`, **−7.0%** vs `frames96` `1.143x`, **−9.2%** vs `e95g`
  `1.171x`!):
  - Wave 3C drops: `hexiom` **`2.011x → 1.227x` (−39.0%)**, `networkx_k_core`
    **`1.083x → 0.947x` (−12.6%, faster than `golden87`!)**, `dulwich_log`
    `1.350x → 1.272x`, `docutils` `1.139x → 1.105x`, `tomli_loads`
    `0.862x → 0.840x`, `pyflate` `0.961x → 0.942x`, `mako` `0.933x → 0.915x`.
  - Remaining `+6.3%` gap is now cleanly isolated to copy-and-patch codegen on
    flat loopless OOP apps (`dulwich_log` `1.272x`, `argparse` `1.278x`,
    `html5lib` `1.147x`, `sympy_expand` `1.146x`, `sqlalchemy_declarative`
    `1.126x`, `docutils` `1.105x`) — directly addressed by `F8` + Stage 4 (`M8`).

Readouts: loom artifacts `tj95-stage3-readout`, `tj96-stage1-readout`, and
`tj96-stage2-readout`.

## Timing

**Control: golden87**, `684a98eb30e` (tag `pyjit-golden-20261123-contract87`),
run with its JIT off. It ran 0.876 of upstream's time on the timed all-29
geomean (2026-11-23). Upstream has not been timed since.

Timed all-29, two rounds, CPU 15, geomean of per-kernel time over golden87
with its JIT off (below 1 is faster). Source: `tj95/bench/j96s2-62833e39b71.table.md`,
2026-12-03, with the frozen struct96 build (`412063ffe16`) timed in the same
session.

| Runtime | Interpreter | Default mode | Interpreter over upstream | Default mode over upstream |
| --- | --- | --- | --- | --- |
| golden87 | 1.000 | | 0.876 (measured) | |
| docs95 (`cc56133d72a`) | 1.000 | 0.909 | 0.876 (derived) | 0.796 (derived) |
| struct96 (`412063ffe16`) | 1.013 | 0.886 | 0.887 (derived) | 0.776 (derived) |
| frames96 / clean96 (`62833e39b71` / `9ebeff21273`) | 0.962 | 0.835 | 0.843 (derived) | 0.731 (derived) |

A derived figure is the golden87 ratio times 0.876. It carries the error of two
sessions.

Kernels where tracing pays or the runtime moves most, frames96 over golden87
(interpreter / default mode) and vs struct96 in the same session:

| Kernel | Interpreter | Default mode | Default over struct96 |
| --- | --- | --- | --- |
| spectral_norm | 0.949 | 0.129 | 0.393 |
| nbody | 0.747 | 0.249 | 0.856 |
| float | 0.864 | 0.462 | 0.806 |
| logging_silent | 0.837 | 0.549 | 0.774 |
| deepcopy_memo | 0.913 | 0.836 | 0.939 |
| generators | 0.858 | 0.859 | 1.003 |
| raytrace | 0.857 | 0.863 | 0.922 |
| go | 0.928 | 0.905 | 1.015 |
| xml_etree_iterparse | 1.002 | 0.933 | 0.898 |
| chaos | 0.962 | 0.948 | 0.963 |
| richards | 0.914 | 0.954 | 1.032 |
| deltablue | 0.818 | 0.962 | 1.053 |

Against struct96 in the same session, frames96 runs **0.949** in interpreter
mode and **0.942** in default mode (spectral_norm 0.393 — 2.54x faster,
logging_silent 0.774, float 0.806, nbody 0.856, raytrace 0.922). On the 8 hot
kernels in default mode, instruction counts drop 62.5% on spectral_norm,
22.6% on float, 8.9% on raytrace, 5.2% on chaos, 3.5% on go, and 2.1% on
richards; with tracing off, spectral_norm drops 17.2% (curing the struct96
enumerate-pair regression).

Timing is recorded and never gates a change. The harness is noisy at about 4%
per kernel; a kernel it flags counts only after a direct 9-run median agrees.
When instruction counts are equal and the micro-op cache misses move, test code
placement (relink with padding) before blaming code.

## Known gaps

- **Loopless / flat OOP code (`1.063x` on vs `1.000x` off across the 16 apps)**:
  copy-and-patch stencils average 239–281 B/word and degrade iTLB/L1i/branches
  on flat OOP apps (`dulwich_log`, `argparse`, `html5lib`, `sympy_expand`,
  `sqlalchemy_declarative`, `docutils`), while loop-only tracing misses acyclic
  ORM/parser call trees.
- **Two-ended frame stack & scattered call operands (`F8`)**: `frame->base`
  indirection on every slot access plus `CALL_NATIVE_GATHER` / `_PyRop_SpendArgs`
  (`ir_tail_Return_Empty` is the #1 symbol on `sqlalchemy_declarative` at 2.45%).
- **Trace-manager lifecycle & cache polish**: global `for_each_entry` O(N) table
  scans on invalidation/death (can chain entries off `_PyCodeExec`), no LRU/cold
  eviction once the 2 MiB global trace budget fills, `trace.Link` still jumps to
  peeled `root->entry` instead of a steady-state post-peel entry, and virtual-frame
  side exits (`info->frames[i].exec != NULL`) don't fast-link yet.
- Remaining 6 refusal causes in the 29-kernel Wave 3C census (17 refused loops):
  loops in inlined callees (15 loops), `Binary.Int` missed path (2),
  `SuperMethodExplicit.Builtin` `own.RetireSources` (2), `Add.Generic` (2),
  `GetItem.Generic` (2), `MaterializeKwargs.Pending` unowned home (1).
- Pre-existing `PYTHON_TRACE=exits` side-trace refcount leak on
  `Call.DescriptorFast_TT` (backlog #803).
- The ten rows with more than six arguments are callable, but no loop compiles
  because of them (backlog #802).
- Peeling makes root traces 1.8 times larger.
- First-call lowering costs startup time; this is accepted.
- Extension ports wait until the API settles.

## Next steps

1. **Stage 3 Finish — Frame Stack & Call Windows (`F8`) + `M8` Prep Cleanups**:
   - `F8`: Single-ended `[header | slots[]]` frame stack (eliminating
     `frame->base` reloads across interpreter, baseline, and traces) +
     contiguous outgoing call argument windows in `regcfg` (eliminating
     `CALL_NATIVE_GATHER` and `_PyRop_SpendArgs`).
   - `T10` (lightweight prep alongside `F8`): tier-agnostic `_PyCodeExec`
     compiled-entry dispatch & hotness decoupling, decoupling `trace_x64_lower.c`
     from linear-trace assumptions, per-`_PyCodeExec` trace entry lists
     (replacing O(N) `for_each_entry` scans), and compact deopt snapshots.
2. **Stage 4 (`M8`) — Direct-Lowering Flat CFG SSA Method Compiler over `.rop` Templates**:
   - Replace bloated copy-and-patch stencils on hot loopless/polymorphic methods
     with a compact Maglev/ZJIT-style multi-block flat-CFG SSA compiler reusing
     `_PyTrace_Ops`, `trace_vframe`, `trace_x64_emit.h`, `_PyTraceAbi`, and
     `trace_x64_lower.c` (lowering `.rop` `TplBlock`s + `_PyFbPoly` directly to
     inline CFG branches/switches, ~20–40 B/word vs ~250 B/word copy-and-patch).

Deferred by decision: F7 step 7 (`frame->resume` live code addresses),
extension ports (until the API settles), and the interpreter's
placement-driven timing outliers.
