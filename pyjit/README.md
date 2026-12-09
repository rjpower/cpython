# PyJIT

PyJIT rebuilds CPython around canonical eight-byte NaN-boxed `PyValue` words, single-ended 64B
frames, reference counting with mimalloc-backed cyclic GC, and a 4-tier execution engine compiled
from one set of `.rop` register families: a tail-calling register interpreter, a 2-tier SSA method
JIT (`Python/method_*.c`), and a hot-loop tracing JIT (`Python/trace_*.c`) sharing `_PyJitIR` and
the 3-layer `_PyJitAsm` x86-64 backend. Extensions are rebuilt and ported.

See [STATUS](STATUS.md) for the selected golden, benchmark progression, known gaps, and Iter 12+
targets toward `0.50×` on the 16-app suite; see [GOAL](GOAL.md) for scope and standing decisions.

## Where things are

| Read | For |
| --- | --- |
| [GOAL](GOAL.md) | What the project builds and standing decisions |
| [STATUS](STATUS.md) | Selected golden, measurements, known gaps, and next steps |
| [ROADMAP](ROADMAP.md) | Stage outcomes and Stage 7+ progress |
| [PROCESS](PROCESS.md) | Recurring 4-phase loop and how changes land |
| [HANDOFF](HANDOFF.md) | Paths, builds, runtime flags, scripts, and hazards |
| [design/runtime-architecture.md](design/runtime-architecture.md) | Runtime structure and design doc index |
| [design/jit.md](design/jit.md), [design/externs-and-call-backend.md](design/externs-and-call-backend.md) | Method & trace JITs, externs, and call backend |
| [design/register-ir.md](design/register-ir.md), [design/interpreter.md](design/interpreter.md) | Register IR (`.rop`) and interpreter |
| [design/pyvalue.md](design/pyvalue.md), [design/value-api.md](design/value-api.md), [design/native-boundary.md](design/native-boundary.md) | `PyValue`, value API, and extension boundary |
| [design/call-and-frame-lifetimes.md](design/call-and-frame-lifetimes.md), [design/lifetimes-and-language-semantics.md](design/lifetimes-and-language-semantics.md) | Frame/call ownership and language semantics |
| [design/validation.md](design/validation.md), [design/measurement.md](design/measurement.md) | Test gates and measurement rules |
| [design/coding-guide.md](design/coding-guide.md) | Architectural rubric and module boundaries |
| [lint/catalog.yaml](lint/catalog.yaml), [tools/lint_static.py](tools/lint_static.py) | `pj-*` lint catalog and `<2s` static checker |
| [results/](results/) | Stage 6+ and per-iteration 16-app / 29-kernel evaluations |
| [bench/README.md](bench/README.md), [tools/README.md](tools/README.md) | Benchmark suites and host tools |

Status and numbers live in [STATUS](STATUS.md) only; design docs state contracts without duplicating them.

## Build and run

This checkout holds docs, benchmarks, and tools; do not build here. The runtime source lives in
`pyjit/tj95`. See [HANDOFF](HANDOFF.md) for worktrees, builds, `PYTHON_JIT`/`PYTHON_TRACE` flags,
and scripts.

## How changes land

Stage 7+ runs as a recurring 4-phase loop (`reflect & analyze → cleanup → speedup → commit`) guarded
by `lint_static.py --strict` and 4-config qualification. See [PROCESS](PROCESS.md) for unit workflow
and local-only golden tagging rules.
