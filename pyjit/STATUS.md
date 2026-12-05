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

16-app held-out real-world CPU-15 timing (`T/ho/out/wave3b.md`, 2 interleaved
rounds vs `golden87-release` & frozen `tj95f96g-release`, 2026-12-04):
- `PYTHON_JIT=off` vs `golden87-release`: **`0.996x` geomean** (faster than
  upstream CPython 3.16; down from `1.050x` on `e95g` and `1.002x` on `f96`;
  `tomli_loads` `0.835x`, `networkx_k_core` `0.922x`, `pyflate` `0.946x`,
  `hexiom` `0.964x`, `sqlglot_optimize` `0.971x`).
- `PYTHON_JIT=on` vs `golden87-release`: **`1.113x` geomean** (down from
  `1.171x` on `e95g` and `1.143x` on `f96`; Wave 3 drops on `html5lib`
  `1.487x → 1.115x`, `argparse_many_optionals` `1.681x → 1.296x`,
  `sqlglot_optimize` `1.378x → 1.080x`, `pyflate` `1.093x → 0.961x`,
  `tomli_loads` `0.922x → 0.862x`, `mako` `0.933x`). Remaining gap is dominated
  by unbounded side-trace tree growth (`hexiom` `2.011x` on with 190 sides,
  `dulwich_log` `1.350x`) and copy-and-patch code-footprint/icache overhead on
  loopless flat OOP code (`+3–17%` `cnp/off`).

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

- **Unbounded side-trace tree growth & thrash budget**: excluding linked side
  exits from thrash unlocked `deltablue` (-10%) and `fannkuch` (-9.1%), but
  combinatorially branchy loops now grow excessive side-trace trees (`hexiom`
  190 sides → `2.011x` on vs `0.964x` off; `go` 240 sides → `+2.5%`;
  `regex_compile` 74 sides → `+4.7%`). Needs per-tree side budget / hit-rate
  gating and inner-vs-outer loop selection (`nbody` `+6.8%` because inner loop
  `advance@88` is no longer blacklisted).
- **`richards` `[cont]` exits on `BranchTruth.Generic`**: `TaskState` boolean
  fields compile `py.BranchTruth.Generic` (`val.ValueTruth ... [cont]`), which
  cannot arm side traces and causes `schedule()` to thrash (`on/off = 1.0000x`).
- **Loopless / flat OOP code (`1.113x` on vs `0.996x` off on 16 held-out apps)**:
  copy-and-patch stencils average 239–281 B/word and degrade icache/iTLB by
  `+3–17%` on flat business-logic apps (`argparse`, `dulwich_log`, `docutils`,
  `sqlalchemy`, `sqlglot`), while return aborts (478 in 29-kernel census) keep
  trace coverage below 1% on flat OOP code.
- Remaining 7 refusal causes in the Wave 3B census (24 refused loops): loops in
  inlined callees (19 loops), `BranchTruth.Bool_BRANCH_IF_FALSE_T` edge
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

1. **Trace tree health & quick wins (Wave 3C)**:
   - Per-tree side-trace budget + exit-ratio / compile-cost gating (curing
     `hexiom` 2.01x, `dulwich_log` 1.35x, `regex_compile` +4.7%, `go` +2.5%).
   - `BranchTruth.Bool` specialization / trace lowering on `bool` fields (unlocking
     `richards` side tracing) and `BranchTruth.Bool_BRANCH_IF_FALSE_T` edge
     mismatch fix (clearing 8 refused loops).
   - Outer-loop preference heuristic (or inner-loop exit-rate check) for `nbody`
     and `trace.Switch` polymorphic dispatch for `deltablue`/`raytrace`/`richards`.
2. **Flat CFG SSA Method Compiler over `.rop` templates (Stage 4 / `M8`)**:
   - Replace bloated copy-and-patch stencils on hot loopless/polymorphic methods
     with a compact Maglev/ZJIT-style multi-block CFG SSA compiler reusing
     `_PyTraceIns`, `_PyTraceFacts`, `trace_vframe`, and `trace_x64`.
3. **Frame arena & contiguous outgoing call windows (`F8`)**:
   - Single-ended `[header | slots[]]` stack frames + contiguous call argument
     windows in `regcfg` to eliminate `frame->base` reloads, `CALL_NATIVE_GATHER`,
     and `_PyRop_SpendArgs` across interpreter and compiled tiers.

Deferred by decision: F7 step 7 (`frame->resume` live code addresses),
extension ports (until the API settles), and the interpreter's
placement-driven timing outliers.
