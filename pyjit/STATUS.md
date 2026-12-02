# Project status

## Live state

**Selected: `pyjit/golden` at `cc56133d72a`, 2026-12-02** (tag
`pyjit-golden-20261202-docs95`). It is extern95 (`01d58ee70f3`, tag
`pyjit-golden-20261202-extern95`; round tj95, stage 3) with the runtime
tree's documentation brought up to date; the code is unchanged, so
extern95's measurements stand. It fast-forwards from
hoist95 (`1de3e678f2c`, tag `pyjit-golden-20261201-hoist95`) and see95
(`40a050776ab`, tag `pyjit-golden-20261201-see95`). Earlier goldens are tags
(`pyjit-golden-*`).

What the runtime does:
- Traces see through their own operations: container bodies are visible,
  identity flows through `own.Dup`, and refcounts follow facts (see95).
- Float guards are per operand, NaN is checked only where a double becomes a
  word, and loops are peeled so invariant guards and loads leave them (hoist95).
- Every leaf is an `extern dialect.Name` with a C prototype checked at build
  time. Traces call externs directly under their own C signatures through one
  SysV call sequence. Calls flush by re-entry class. A register manager with
  per-op constraints, a constant pool and holds across calls allocates trace
  registers. Assert builds check each extern's declared effects at run time.
  `len`, `isinstance`, `abs`, `min` and `max` run one bound body in every tier.
- Computed NaNs are two immortal floats, so no trace exit allocates.
- `PYTHON_TRACE` is on by default.

The census over the 29 kernels: 94 loops compile and 23 are refused. Full
suites pass on release, assert and clang with tracing on.

Readouts: loom artifacts `tj95-stage1-readout`, `tj95-stage2-readout` and
`tj95-stage3-readout`.

## Timing

**Control: golden87**, `684a98eb30e` (tag `pyjit-golden-20261123-contract87`),
run with its JIT off. It ran 0.876 of upstream's time on the timed all-29
geomean (2026-11-23). Upstream has not been timed since.

Timed all-29, two rounds, CPU 15, geomean of per-kernel time over golden87
with its JIT off (below 1 is faster). Source: `tj95/bench/j95-01d58ee70f3.table.md`,
2026-12-02, golden build `tj95hoist95g-release` timed in the same session.

| Runtime | Interpreter | Default mode | Interpreter over upstream | Default mode over upstream |
| --- | --- | --- | --- | --- |
| golden87 | 1.000 | | 0.876 (measured) | |
| hoist95 (`1de3e678f2c`) | 0.993 | 0.905 | 0.870 (derived) | 0.793 (derived) |
| extern95 (`01d58ee70f3`) | 1.005 | 0.906 | 0.880 (derived) | 0.794 (derived) |

A derived figure is the golden87 ratio times 0.876. It carries the error of two
sessions.

Kernels where tracing pays or the interpreter moves most, extern95 over
golden87 (interpreter / default mode):

| Kernel | Interpreter | Default mode |
| --- | --- | --- |
| nbody | 0.752 | 0.250 |
| spectral_norm | 0.933 | 0.477 |
| float | 0.986 | 0.757 |
| go | 0.996 | 0.888 |
| generators | 0.947 | 0.857 |
| richards | 0.955 | 0.954 |
| deltablue | 0.909 | 0.927 |

Round tj95 step by step (default mode, each over the golden before it): stage 1
0.978, stage 2 0.994, stage 3 1.002. The call-heavy kernels do not move,
because their recordings still end at calls and returns.

Timing is recorded and never gates a change. The harness is noisy at about 4%
per kernel; a kernel it flags counts only after a direct 9-run median agrees.
When instruction counts are equal and the micro-op cache misses move, test code
placement (relink with padding) before blaming code.

## Known gaps

- Return aborts are the largest abort cause in the census (298 recordings).
- The ten rows with more than six arguments are callable, but no loop compiles
  because of them (backlog #802). Three blockers stop each one:
  `own.RetireSources`, the recorder at `CallEx.Py`, and `CallEx.NonPy`'s
  `^Prepared` edge.
- Interpreter outliers against hoist95 (spectral_norm 1.08, deltablue 1.07,
  generators 1.06) come from code placement: padding the link removed
  spectral_norm's loss, and two builds of one source differ by 8-13% on
  deltablue. No layout work is planned.
- Peeling makes root traces 1.8 times larger (722 KB over the 29 kernels).
- richards executes 1.5% more instructions, from the interpreter's indirect
  call to the bound builtin body.
- First-call lowering costs startup time; this is accepted.
- Extension ports wait until the API settles.

## Next steps

The next round's plan is pending review. A disassembly analysis of six
kernels (nbody, spectral_norm, float, richards, deltablue, raytrace) sets its
order:

1. Coverage. Recordings end at polymorphic call sites, at returns from short
   loops (298 in the census), at a span copy in a constructor
   (`py.Move.Copy` in float's `Point.__init__`) and at `Binary.Generic` with a Python dunder method.
   richards, deltablue and raytrace spend 0 to 1.6% of cycles in traces and
   25 to 36% of instructions in the baseline's call and return stubs.
2. Inlined calls without frames. An inlined callee still pushes, initialises
   and retires a real frame (19% of spectral_norm's cycles; 28 to 40% of
   float's loop instructions). Scalar-replace it.
3. Trace code generation: inline lowerings for `enumerate`, list step and
   append, `range`, `array` stores and `math.sqrt`; guard before dup; fused
   float check and unbox; constant-index folding; registers across back
   edges; one poll per iteration.
4. Backlog #802: the ten over-six-argument rows and their three blockers.

Smaller: hoist or machine-lower `call.CalleeBound`; fold `IsInstanceOf` on
known types; const Frame and Thread handles; honesty checks in the baseline's
stencils; add `test_register_construct` and `test_register_speculation` to
the smoke set.

Deferred by decision: extension ports (until the API settles) and the
interpreter's placement-driven timing outliers.
