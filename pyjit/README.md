# PyJIT

PyJIT rebuilds CPython around canonical eight-byte values, a register
interpreter, reference counting with cyclic collection, a baseline method JIT
(copy-and-patch today; replacing with direct flat-CFG SSA lowering in Stage 4)
and a tracing JIT. Both JITs compile from one set of register families, written
in `.rop` files. Extensions are rebuilt and ported.

The selected runtime is `pyjit/golden` at `9aaaf50b8e0` (tag
`pyjit-golden-20261204-wave3b`, Stage 3 Wave 3B). The [status](STATUS.md) has
its state and numbers; the [goal](GOAL.md) says what the project is for.

## Where things are

| Read | For |
| --- | --- |
| [GOAL](GOAL.md) | What the project builds and the standing decisions |
| [STATUS](STATUS.md) | The selected runtime, its timing, known gaps and next steps |
| [ROADMAP](ROADMAP.md) | Stage outcomes and what remains |
| [PROCESS](PROCESS.md) | How a change lands |
| [HANDOFF](HANDOFF.md) | Paths, builds, scripts and hazards |
| [design/runtime-architecture.md](design/runtime-architecture.md) | Runtime structure and the design index |
| [design/jit.md](design/jit.md) | The JIT: register families, baseline, traces, exits |
| [design/externs-and-call-backend.md](design/externs-and-call-backend.md) | Externs, call layouts and the trace backend |
| [design/register-ir.md](design/register-ir.md), [design/interpreter.md](design/interpreter.md) | The register IR and the interpreter |
| [design/pyvalue.md](design/pyvalue.md), [design/value-api.md](design/value-api.md), [design/native-boundary.md](design/native-boundary.md) | Values, the value API and the extension boundary |
| [design/call-and-frame-lifetimes.md](design/call-and-frame-lifetimes.md), [design/lifetimes-and-language-semantics.md](design/lifetimes-and-language-semantics.md) | Ownership of frames and calls; which behavior is fixed |
| [design/validation.md](design/validation.md), [design/measurement.md](design/measurement.md) | Test gates and measurement rules |
| [bench/README.md](bench/README.md), [tools/README.md](tools/README.md) | The benchmark set and the tools |

Each design doc states a contract, how it is built and its known gaps. Status
and numbers live in STATUS only; design docs do not copy them.

## Build and run

This checkout holds the documentation, benchmarks and tools. The runtime
source is in the integration worktree (`pyjit/tj95`); do not build here.
[HANDOFF](HANDOFF.md) gives the worktrees, build directories and scripts.
In short: builds live outside the tree, `mkbuild.sh` makes them, and
`PYTHON_JIT` (`off`, `on`, `always`) and `PYTHON_TRACE` select the mode.

## How changes land

Each change is a unit with a brief, a worktree and a merge check. The
integrator merges, runs the full suites at joins and promotes the golden by
fast-forward plus a tag. See [PROCESS](PROCESS.md).
