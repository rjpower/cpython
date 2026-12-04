# Project status

## Live state

**Selected: `pyjit/golden` at `ac0ff88f14b`, 2026-12-03** (tag
`pyjit-golden-20261203-modular96`; Wave 0 header/regcfg/specialize
modularization). It fast-forwards from clean96 (`9ebeff21273`, tag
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
- `PYTHON_TRACE` is on by default.

The census over the 29 kernels: 136 loops close (up from 111 on struct96),
91 compile and 45 are refused; call aborts are 0 (down from 183). Full
suites pass on release, assert and clang with tracing on.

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

- Return aborts are the largest abort cause in the census (321 recordings).
- Polymorphic call sites and exits inside inlined frames (`arm_exits` skips
  `nframes > 1`) cause richards, deltablue and raytrace to thrash or fall
  back to the baseline.
- Top trace refusals in the Stage 2 census: `AttrWrite.Instance` unsettled
  case edge (9 loops), loops inside inlined callees (8 loops), `Binary.Generic`
  unadmitted facts (8 loops), and `Build.List` value spans (5 loops).
- Pre-existing `PYTHON_TRACE=exits` side-trace refcount leak on
  `Call.DescriptorFast_TT` (backlog #803).
- The ten rows with more than six arguments are callable, but no loop compiles
  because of them (backlog #802).
- Peeling makes root traces 1.8 times larger.
- First-call lowering costs startup time; this is accepted.
- Extension ports wait until the API settles.

## Next steps

**Stage 3** (paused for architectural planning): polymorphic receivers &
megamorphic calls (`Call.PolyExact`, `trace.Switch`, side exits inside inlined
frames, register-state trace linking), recordings that survive a return /
stitching, dict/shape specialization gaps (`d["k"]` inline probing,
`AttrWrite.Instance`/`Hint` diamond trace support), representation & ownership
passes, and evaluating a flat CFG SSA mid-tier for loopless business-logic
workloads.

Deferred by decision: F7 step 7 (`frame->resume` live code addresses),
extension ports (until the API settles), and the interpreter's
placement-driven timing outliers.
