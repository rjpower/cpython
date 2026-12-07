# PyJIT

PyJIT rebuilds CPython around canonical eight-byte values, a register
interpreter, reference counting with cyclic collection, a direct flat-CFG SSA
method JIT (`Python/method_*.c`) and a tracing JIT (`Python/trace_*.c`). Both
JITs compile from one set of register families, written in `.rop` files.
Extensions are rebuilt and ported.

The selected runtime is `pyjit/golden` at `b4b765622bc` (tag
`pyjit-golden-20261206-stage6-3-direct-ccalls-trace-hygiene`, Stage 6 Complete:
`3,004/3,004` forge green, 8-app `0.818×`, full 14/16-app `0.906×`, 29 kernels
`0.525×` vs upstream CPython). The Stage 7+ target is **`0.50×` (2.00× faster)**
across the 16-app real-world suite via 6 general levers (skipping LIR and inline
short strings for now). The [status](STATUS.md) has the current state and
numbers; the [goal](GOAL.md) says what the project is for.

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
| [design/coding-guide.md](design/coding-guide.md) | Architectural rubric and module boundaries |
| [lint/catalog.yaml](lint/catalog.yaml), [tools/lint_static.py](tools/lint_static.py) | Recurring `pj-*` lint catalog (3 lanes) and `<2s` static checker |
| [results/stage6_16app_baseline/cross_app_2x_amdahl_report.md](results/stage6_16app_baseline/cross_app_2x_amdahl_report.md) | Stage 6 16-app baseline, 10-app `perf` archive and 2× Amdahl budget |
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

Stage 7+ runs as a recurring 4-phase improvement loop (`reflect & analyze →
cleanup → speedup → commit`), with static lint (`pyjit/tools/lint_static.py`)
and `pyjit/lint/catalog.yaml` guarding architectural hygiene. Each change is a
unit with a brief, a worktree and a merge check. During the autonomous grind,
golden promotion is **local-only** (`git branch -f pyjit/golden HEAD` + local
`git tag`; do not run `promote.py` or `git push` until re-enabled). See
[PROCESS](PROCESS.md).
