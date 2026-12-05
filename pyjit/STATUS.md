# Project status

## Live state

**Selected: `pyjit/golden` at `9aaaf50b8e0`, 2026-12-04** (tag
`pyjit-golden-20261204-wave3b`; Stage 3 Wave 3B — P8B inlined side traces &
direct side-exit linking + R8 refusal elimination & trace IR optimizer passes).
It fast-forwards from wave3a-clean (`f3f04ab8bab`, tag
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
- `PYTHON_TRACE` is on by default.

The census over the 29 kernels (`T/bench/wave3b/`): **106 compiled / 24 refused
loops** (636 compiled / 99 refused logs, down to 7 refusal causes; call aborts
remain 0). Full 751-module suites pass on GCC release, GCC assert, and Clang
release with `PYTHON_JIT=on` (749/751 on 32-worker `iris-forge` + 3/3 local
container-excluded tests: `test_socket`, `test_c_stack_unwind`,
`test.test_multiprocessing_forkserver.test_misc`).

Steady-state 29-kernel instruction counts (`9aaaf50b8e0`):
- vs Wave 3A-clean (`f3f04ab8bab`): **-1.12% geomean** tracing on (`0.9888x`),
  flat tracing off (`1.0005x`); led by `deltablue` (-10.0%, 1.42M direct linked
  side exits), `spectral_norm` (-9.3%, `0.1186x` vs `golden87`), `fannkuch`
  (-9.1%, -330M insns, 3.83M linked side exits), `comprehensions` (-4.2%),
  `deepcopy` (-3.7%), `logging_silent` (-3.4%), `pickle` (-1.9%), and
  `xml_etree_generate` (-1.2%).
- vs frozen `frames96` (`62833e39b71`): **-0.26% geomean** tracing off
  (`0.9974x`), **-1.22% geomean** tracing on (`0.9878x`).
- vs frozen `golden87` (`684a98eb30e`, JIT off): **0.9264x** tracing off and
  **0.8030x** tracing on (derived ~0.703x upstream CPython).

16 real-world pyperformance apps CPU-15 timing (`T/ho/out/wave3b.md`, 2
interleaved rounds vs `golden87-release` & frozen `tj95f96g-release`,
2026-12-04; now part of our unified 45-benchmark target suite — no longer
treated as a "held-out" set):
- `PYTHON_JIT=off` vs `golden87-release`: **`0.996x` geomean** (faster than
  upstream CPython 3.16; down from `1.050x` on `e95g` and `1.002x` on `f96`;
  `tomli_loads` `0.835x`, `networkx_k_core` `0.922x`, `pyflate` `0.946x`,
  `hexiom` `0.964x`, `sqlglot_optimize` `0.971x`).
- `PYTHON_JIT=on` vs `golden87-release`: **`1.113x` geomean** (down from
  `1.171x` on `e95g` and `1.143x` on `f96`; Wave 3 drops on `html5lib`
  `1.487x → 1.115x`, `argparse_many_optionals` `1.681x → 1.296x`,
  `sqlglot_optimize` `1.378x → 1.080x`, `pyflate` `1.093x → 0.961x`,
  `tomli_loads` `0.922x → 0.862x`, `mako` `0.933x`).
- `off` vs `cnp (TRACE=off)` vs `on (TRACE=on)` decomposition across all 16
  apps: `cnp/off = 1.018x`, `on/cnp = 1.078x`, `on/off = 1.098x`. Remaining gap
  splits cleanly into (1) **trace side-tree + allocator page explosion**
  (`hexiom` `2.82x` `on/cnp`, 171 sides / +754 KB; `docutils` 5.54 MB / 1,631
  pages / 231 sides; `sqlalchemy_declarative` +80.7% iTLB misses, 98 sides) and
  (2) **copy-and-patch code-size/icache overhead on flat loopless OOP code**
  (`dulwich_log` `1.26x` `cnp/off`, `argparse` `1.18x`, `html5lib` `1.17x`,
  `sympy_expand` `1.10x`).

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

- **Page-per-alloc `jit_memory.c` bomb & side-trace tree management**:
  `_PyJitMemory_Alloc()` rounds every allocation (including ~50-byte
  `fast_link` trampolines) up to a full 4 KiB page + `mprotect`s, burning
  ≥ 3 pages (≥ 12 KiB) and ~10 syscalls per side trace. Combined with blinded
  slow-linked exit thrash (`!fast_link.start` excluded from `_PyTrace_TreeExit`),
  arming both peeled-prefix and steady-state guards, `trace.Link` jumping back
  into the peeled prefix, and no global trace code budget / exit-rate gate,
  branchy apps explode (`hexiom` `2.82x` `on/cnp` with 171 sides; `docutils`
  5.54 MB / 1,631 pages; `go` 240 sides; `regex_compile` 74 sides).
- **Observability bug (`-X perf` disables tracing)**: `-X perf` installs
  `py_trampoline_evaluator`, tripping `_PyInterpreterState_CallsHooked()` and
  causing `trace_manager.c:729` to abort every backedge as `declined` (so
  `trace_backend.c:869`'s `py::trace:*` perf-map emission never fires). Also
  missing: `trace_summary()` global table walker, `-X trace_dump=summary`,
  separate trace vs baseline code-byte counters, and `-X perf_jit` jitdump.
- **`richards` `[cont]` exits on `BranchTruth.Generic`**: `TaskState` boolean
  fields compile `py.BranchTruth.Generic` (`val.ValueTruth ... [cont]`), which
  cannot arm side traces and causes `schedule()` to thrash (`on/off = 1.0000x`).
- **Loopless / flat OOP code (`1.113x` on vs `0.996x` off across the 16 apps)**:
  copy-and-patch stencils average 239–281 B/word and degrade iTLB/L1i/branches
  (`+3–26%` `cnp/off` on `dulwich_log`, `argparse`, `html5lib`, `sympy_expand`,
  `docutils`, `sqlalchemy_declarative`), while loop-only tracing misses acyclic
  ORM/parser call trees (88.7% of `sqlalchemy_declarative`'s root iterations
  live in 3 tiny result loops).
- Remaining 7 refusal causes in the 29-kernel Wave 3B census (24 refused loops):
  loops in inlined callees (19 loops), `BranchTruth.Bool_BRANCH_IF_FALSE_T` edge
  mismatch (8 loops), `Binary.Int` missed path (3), `GetItem.Generic` (3),
  `SuperMethodExplicit.Builtin` `own.RetireSources` (2), `Add.Generic` (2),
  `MaterializeKwargs.Pending` unowned home (1).
- Pre-existing `PYTHON_TRACE=exits` side-trace refcount leak on
  `Call.DescriptorFast_TT` (backlog #803).
- The ten rows with more than six arguments are callable, but no loop compiles
  because of them (backlog #802).
- Peeling makes root traces 1.8 times larger.
- First-call lowering costs startup time; this is accepted.
- Extension ports wait until the API settles.

## Next steps

1. **Wave 3C — Principled Trace Cache, Observability & `BranchTruth` (3 disjoint units)**:
   - `M9` (Sub-page executable allocator in `jit_memory.c` — solves both Wave 3C
     page/mprotect blowup AND Stage 4 `M8` blocker!).
   - `T9` (Principled side-trace tree & cache policy: per-tree + global trace
     code budgets with eviction, exit-to-entry ratio gate, steady-state-only
     exit arming, slow-linked exit thrash accounting, outer-loop preference).
   - `B9` + `O9` (`BranchTruth.Bool` specialization + 8-loop edge-mismatch fix
     for `richards`, plus `-X jit_perf_map`, `trace_summary()`, and
     `-X trace_dump=summary` observability).
2. **Stage 4 (`M8`) — Direct-Lowering Flat CFG SSA Method Compiler over `.rop` Templates**:
   - Replace bloated copy-and-patch stencils on hot loopless/polymorphic methods
     with a compact Maglev/ZJIT-style multi-block flat-CFG SSA compiler reusing
     `_PyTrace_Ops`, `trace_x64_emit.h`, `_PyTraceAbi`, and `trace_x64_lower.c`
     (phase 0: tier-agnostic `_PyCodeExec` dispatch + decoupling `trace_x64_lower`
     from linear-trace assumptions + compact exit snapshots).
3. **Stage 4 Parallel Track (`F8`) — Single-Ended Frame Stack & Contiguous Call Windows**:
   - Move `slots[]` immediately after `_PyInterpreterFrame` and allocate call
     arguments contiguously in `regcfg` to eliminate `frame->base` reloads,
     `CALL_NATIVE_GATHER`, and `_PyRop_SpendArgs` across interpreter and
     compiled tiers.

Deferred by decision: F7 step 7 (`frame->resume` live code addresses),
extension ports (until the API settles), and the interpreter's
placement-driven timing outliers.
