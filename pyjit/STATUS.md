# Project status

## Live state

**Selected: `pyjit/golden` at `412063ffe16`, 2026-12-02** (tag
`pyjit-golden-20261202-struct96`; round tj96, stage 1). It fast-forwards
from docs95 (`cc56133d72a`, tag `pyjit-golden-20261202-docs95`), which is
extern95's code. Earlier goldens are tags (`pyjit-golden-*`).

What the runtime does:
- Traces see through their own operations: container bodies are visible,
  identity flows through `own.Dup`, and refcounts follow facts.
- Float guards are per operand, NaN is checked only where a double becomes a
  word, and loops are peeled so invariant guards and loads leave them.
- Every leaf is an `extern dialect.Name` with a C prototype checked at build
  time. Traces call externs directly under their own C signatures. Calls
  flush by re-entry class. Assert builds check each extern's declared
  effects at run time.
- The trace compiler is five modules: the reducer picks a template, the
  expander walks it, the frame model owns homes, frames and snapshots, the
  carry analysis precedes emission, and the loop module emits and drives.
  An arm declares that traces inline its callee (`inlines` in `.rop`).
- Optimizer rules (`lib/rules.rop`) and machine lowerings (`lib/machine.rop`,
  `lib/x64.rop`) are declared and generated; the generator checks each
  rewrite.
- Core primitives run one bound body in every tier: `len`, `isinstance`,
  `abs`, `min`, `max`, the `math` functions, `list.append`, and `enumerate`
  over a list. In traces `sqrt` is `sqrtsd`, `append` is an inline store,
  and a sink pass removes `enumerate`'s pair.
- `PYTHON_TRACE` is on by default.

The census over the 29 kernels: 95 loops compile and 21 are refused. Full
suites pass on release, assert and clang with tracing on.

Readouts: loom artifacts `tj95-stage3-readout` and `tj96-stage1-readout`.

## Timing

**Control: golden87**, `684a98eb30e` (tag `pyjit-golden-20261123-contract87`),
run with its JIT off. It ran 0.876 of upstream's time on the timed all-29
geomean (2026-11-23). Upstream has not been timed since.

Timed all-29, two rounds, CPU 15, geomean of per-kernel time over golden87
with its JIT off (below 1 is faster). Source: `tj95/bench/j96-cdb3b2256cb.table.md`,
2026-12-02, with the docs95 build timed in the same session.

| Runtime | Interpreter | Default mode | Interpreter over upstream | Default mode over upstream |
| --- | --- | --- | --- | --- |
| golden87 | 1.000 | | 0.876 (measured) | |
| docs95 (`cc56133d72a`) | 1.000 | 0.909 | 0.876 (derived) | 0.796 (derived) |
| struct96 (`412063ffe16`) | 1.009 | 0.883 | 0.884 (derived) | 0.773 (derived) |

A derived figure is the golden87 ratio times 0.876. It carries the error of two
sessions.

Kernels where tracing pays or the runtime moves most, struct96 over golden87
(interpreter / default mode):

| Kernel | Interpreter | Default mode |
| --- | --- | --- |
| nbody | 0.851 | 0.252 |
| spectral_norm | 1.094 | 0.320 |
| float | 0.926 | 0.574 |
| go | 0.977 | 0.924 |
| generators | 0.887 | 0.851 |
| richards | 0.989 | 0.927 |
| deltablue | 0.909 | 0.917 |

Against docs95 in the same session the default mode runs 0.971: spectral_norm
0.679 and float 0.756, from inline `enumerate`, `sqrt` and `append` and a
traced constructor loop.

Timing is recorded and never gates a change. The harness is noisy at about 4%
per kernel; a kernel it flags counts only after a direct 9-run median agrees.
When instruction counts are equal and the micro-op cache misses move, test code
placement (relink with padding) before blaming code.

## Known gaps

- With tracing off, spectral_norm runs 12.8% more instructions (1.198 in
  time): the interpreter's `enumerate` step allocates a fresh pair where the
  C slot reused it. The fix, a declared reuse, is in progress.
- An inlined callee still pushes, initialises and retires a real frame.
- Return aborts are the largest abort cause in the census (317 recordings).
- Polymorphic call sites end recordings; richards, deltablue and raytrace
  spend under 2% of cycles in traces. A baseline call and return costs 264 to
  340 instructions.
- The ten rows with more than six arguments are callable, but no loop compiles
  because of them (backlog #802).
- Peeling makes root traces 1.8 times larger.
- First-call lowering costs startup time; this is accepted.
- Extension ports wait until the API settles.

## Next steps

The plan is loom artifact `tj96-plan`. Stage 2, frames and calls, is
running:

1. The frame contract (`design/call-and-frame-lifetimes.md` gains it at the
   stage's join): the callee writes code invariants through a `py.Start`
   word, returns carry immediates and pass the result in a register, the
   code is borrowed, builtins derive from the function, one soft limit
   covers polls and recursion, and a PEP 523 watcher replaces the per-call
   test. `_PyFrame_Materialize` is shared by exits and entry paths.
2. Calls traces can take: `Call.Init` without the cleanup shim,
   `Binary.PyMethod` as an exact call, inlining by the observed callee, and
   the interpreter's `enumerate` pair reuse.
3. Then virtual frames: inlined frames live in snapshots and materialise at
   declared escapes.

Stage 3 is representation and ownership passes, the register allocator,
polymorphic receivers and recordings that survive a return.

Deferred by decision: extension ports (until the API settles) and the
interpreter's placement-driven timing outliers.
