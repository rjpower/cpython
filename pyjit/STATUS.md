# Project status

## Live state

**Selected: `pyjit/golden` at `f3f04ab8bab`, 2026-12-04** (tag
`pyjit-golden-20261204-wave3a-clean`; Stage 3 Wave 3A + abstraction cleanup).
It fast-forwards from wave3a (`42bb0119867`, tag `pyjit-golden-20261204-wave3a`),
modular96 (`ac0ff88f14b`, tag `pyjit-golden-20261203-modular96`), clean96
(`9ebeff21273`, tag `pyjit-golden-20261203-clean96`), frames96 (`62833e39b71`,
tag `pyjit-golden-20261203-frames96`; round tj96, stage 2), and struct96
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
- `PYTHON_TRACE` is on by default.

The census over the 29 kernels: 137 loops close, **104 compile and 33 are
refused** (up from 91 compiled / 45 refused on frames96/modular96); call aborts
remain 0. Full 749-module suites pass on GCC release, GCC assert, and Clang
release with `PYTHON_JIT=on`.

Steady-state 29-kernel instruction counts (`f3f04ab8bab` / `66a149158fa`):
- vs frozen `frames96` (`62833e39b71`): **-0.31% geomean** tracing off
  (`0.9969x`), **-0.11% geomean** tracing on (`0.9989x`); led by
  `deepcopy_memo` (-4.88%), `richards` (-3.77%), `deltablue` (-1.94% on),
  `spectral_norm` (-0.85% on), `raytrace` (-0.52%), and
  `xml_etree_{generate,process}` (-0.52%).
- vs frozen `golden87` (`684a98eb30e`, JIT off): **0.9259x** tracing off and
  **0.8121x** tracing on (derived ~0.71x upstream CPython).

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

- Return aborts are the largest abort cause in the census (377 recordings).
- Exits inside inlined frames (`arm_exits` skips `nframes > 1`) and
  polymorphic multi-target trace dispatch (`trace.Switch`) still cause
  richards, deltablue and raytrace to miss tracing opportunities (Wave 3B `P8B`).
- Top trace refusals in the Wave 3A census: `Binary.Generic` unadmitted facts
  (10 loops), loops inside inlined callees (9 loops), `Build.Map` unowned
  destination home (6 loops), `GetAttr.Generic` unadmitted facts (4 loops),
  and `BranchTruth.Bool` edge mismatch (4 loops).
- Pre-existing `PYTHON_TRACE=exits` side-trace refcount leak on
  `Call.DescriptorFast_TT` (backlog #803).
- The ten rows with more than six arguments are callable, but no loop compiles
  because of them (backlog #802).
- Peeling makes root traces 1.8 times larger.
- First-call lowering costs startup time; this is accepted.
- Extension ports wait until the API settles.

## Next steps

**Stage 3 Wave 3B** (next):
- `P8B`: trace-level polymorphic dispatch (`trace.Switch`), side exits inside
  inlined frames, and trace-to-trace register-state linking.
- `R8`: trace representation & ownership passes (loop-carried int/float/dict
  unboxing, `Build.Map` owned-dst fix, `Binary.Generic` / `GetAttr.Generic`
  refusal cleanup).
- Re-measure 29 kernels + 16-app held-out suite, then scope a Maglev/ZJIT-style
  flat CFG SSA method compiler over `.rop` templates for loopless/polymorphic
  business-logic workloads.

Deferred by decision: F7 step 7 (`frame->resume` live code addresses),
extension ports (until the API settles), and the interpreter's
placement-driven timing outliers.
