# PyJIT

PyJIT rebuilds CPython around canonical 8-byte NaN-boxed `PyValue` words, single-ended 64-byte
frames, headerless mimalloc-backed cyclic GC, and a 4-tier execution engine generated from one
declarative `.rop` operation language (`Python/register_ops/*.rop`): a tail-calling register
interpreter, an observing evaluator, a 2-tier flat-CFG SSA Method JIT (`Python/jit/method/`), and a
hot-loop tracing JIT (`Python/jit/trace/`) sharing `_PyJitIR` (`Python/jit/ir/`) and a 3-layer
x86-64 backend (`Python/jit/backends/x86_64/`). Native extensions are rebuilt and ported via a
containerized local ports tree ([ports/README.md](ports/README.md)).

## Current Snapshot

- **Local golden**: `6a6a4fe37f1` (`pyjit-golden-20261212-iter19`, branch `pyjit/tj95` / local `pyjit/golden`)
- **16-app real-world suite (Clang 21 ThinLTO+PGO, `TRACE=on`, vs upstream CPython)**:
  **`0.5680×`** (**`1.76×` faster**), Core 8 `0.5236×–0.5344×` (`1.87–1.91×`), Other 8 `0.6036×` (`1.66×`), 14/14 beat upstream CPython
- **Verification**: 71/71 `PYTHONMALLOC=debug` suites (3,493 tests, 0 failures), 25/25 static lint rules = 0 findings, `check_header_deps.py` exit 0, 117/117 stdlib modules across all 4 configs
- **Ecosystem ports**: 89/89 verified wheels (70 native, 8 Tier 0, 11 pure-Python); 100% pass on Marin `iris` (3,194), `zephyr` (438), and `fray` (87) test suites under `PYTHON_JIT=on PYTHON_TRACE=on`

Full numbers, methodology, and open limits live in [STATUS.md](STATUS.md).

## Architecture

```mermaid
flowchart TD
    SRC["Python source & bytecode (co_code, .pyc)"] --> REG["Register CFG Compiler (Python/regcfg/, Python/ir_assemble.c)"]
    ROP["Declarative .rop DSL (Python/register_ops/*.rop, lib/layouts.rop)"] --> GEN["Generated Tables (Python/jit/generated/, Python/generated_rop_*.h)"]
    REG --> EVAL["Tail-Calling Interpreter (Python/ceval_normal.c, ceval_observing.c)"]
    GEN --> EVAL
    EVAL <--> SPEC["Adaptive Specializer (Python/specialize*.c)"]
    EVAL -->|"warm-up (Python/jit/core/)"| MJ["Method JIT (Python/jit/method/, 2-tier CFG SSA + PEA + inlining)"]
    GEN --> MJ
    MJ -->|"Jump.Warm OSR (Python/jit/trace/policy.c)"| TJ["Trace JIT (Python/jit/trace/, virtual frames + fast-link exits)"]
    GEN --> TJ
    MJ --> BACK["Shared _PyJitIR, Regalloc & x86-64 Backend (Python/jit/{ir,target,backends/x86_64}/)"]
    TJ --> BACK
    BACK --> MEM["Shared W^X Hot/Cold Arenas & Unwind (Python/jit/core/{memory,unwind}.c)"]
    BACK -->|"exits & hand-offs"| EVAL
```

| Layer | Runtime Paths | Responsibility |
| --- | --- | --- |
| Values & GC | `Include/internal/pycore_{pyvalue,value,gc}.h`, `Python/gc.c` | Canonical 8B NaN-boxed `PyValue`, explicit ownership, headerless mimalloc GC, deferred finalizer queue |
| Register IR & `.rop` | `Python/regcfg/`, `Python/ir_assemble.c`, `Python/register_ops/*.rop`, `Tools/cases_generator/rop_*.py` | Stack-to-register CFG lowering, single-source `.rop` op/layout definitions, generated C + JIT tables |
| Interpreter | `Python/ceval_{normal,observing,call,steps}.c`, `Python/specialize*.c` | Tail-calling normal & observing evaluators, single-ended 64B frames, adaptive feedback |
| JIT Core & IR | `Python/jit/core/`, `Python/jit/ir/`, `Python/jit/ir/intrinsics.def`, `Python/jit/generated/` | Lifecycle, config, logging, 512 MiB W^X hot/cold arenas, shared `_PyJitIR`, facts, simplifier, intrinsics |
| Method JIT | `Python/jit/method/`, `Python/jit/method/passes/` | Flat-CFG SSA compiler, small-callee inlining, dominator opt, LICM, PEA, RC elision, direct `call rel32` |
| Trace JIT | `Python/jit/trace/`, `Python/jit/trace/passes/` | Hot-loop recorder, SSA trace compiler, virtual frames, allocation sinking, fast-link trampolines |
| Target & Backend | `Python/jit/target/`, `Python/jit/backends/x86_64/` | Linear-scan regalloc, SysV/tail ABI classifier, typed x86-64 encoder (`asm.h`), MacroAssembler (`masm.c`) |

## Quickstart

This checkout holds canonical documentation, benchmarks, ports, and host tools; do not build
CPython here. The runtime source tree lives at
`/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95` (branch
`pyjit/tj95`), with preconfigured builds under `.../build/tj95-{assert,release,clang,pgo,pgo-prefix}`.

```bash
# Run PyJIT (default: Method JIT + Trace JIT enabled)
.../build/tj95-pgo-prefix/bin/python3 script.py

# Toggle execution tiers and diagnostics
PYTHON_JIT=off .../build/tj95-release/python script.py          # register interpreter only
PYTHON_TRACE=off .../build/tj95-release/python script.py        # Method JIT only
PYTHON_JIT_PERF_MAP=1 .../build/tj95-pgo-prefix/bin/python3 ... # emit /tmp/perf-PID.map

# Static lint (25 mechanical rules, <2s) & Makefile header dependency check
python3 pyjit/tools/lint_static.py --strict
python3 .../worktrees/tj95/Tools/build/check_header_deps.py .../build/tj95-release

# Test with PYTHONMALLOC=debug on the assert build
PYTHONMALLOC=debug .../build/tj95-assert/python -m test -j8 test_jit test_trace_contracts

# Build & install ecosystem extensions via minimal-privilege Docker containers
python3 pyjit/ports/build_ports.py --list
python3 pyjit/ports/serve_pypi.py --port 8765
```

See [HANDOFF.md](HANDOFF.md) for full paths, build commands, CPU-15 timing, and operational rules.

## Documentation Map

| Document | Purpose |
| --- | --- |
| [STATUS.md](STATUS.md) | Current golden SHA, verified benchmarks, test/lint health, ports health, and open limits |
| [GOAL.md](GOAL.md) | Target goals, runtime pillars, standing decisions, and success criteria |
| [ROADMAP.md](ROADMAP.md) | Forward-looking workstreams from current state toward `<0.50×` (`2×`) and wider ecosystem |
| [HANDOFF.md](HANDOFF.md) | Operational quick-reference: worktrees, build configs, flags, tests, lint, ports, timing |
| [PROCESS.md](PROCESS.md) | Development workflow, verification gates, crash policy, and local golden tagging |
| [DIVERGENCES.md](DIVERGENCES.md) | Authoritative CPython divergence contract (zero internal waivers, Tier-A non-negotiables, Tier-B accepted IDs) |
| [STYLE.md](STYLE.md) | Single-author coding, banner, pass, specialization, naming, and comment guide for all PyJIT-owned code |
| [ports/README.md](ports/README.md) | Containerized ports tree, shared Cython/PyO3/pybind11/nanobind patches, 89-wheel inventory |
| [design/runtime-architecture.md](design/runtime-architecture.md) | Runtime subsystem map and shared invariants |
| [design/jit.md](design/jit.md) | Method JIT, Trace JIT, shared `_PyJitIR`, W^X arenas, and tier hand-offs |
| [design/externs-and-call-backend.md](design/externs-and-call-backend.md) | 3-layer backend, register allocator, SysV/tail ABIs, externs, and `.rop` bindings |
| [design/register-ir.md](design/register-ir.md), [design/interpreter.md](design/interpreter.md) | Register IR (`.rop` DSL, layouts, facts, effects) and tail-calling interpreter |
| [design/pyvalue.md](design/pyvalue.md), [design/value-api.md](design/value-api.md), [design/native-boundary.md](design/native-boundary.md) | `PyValue` encoding, internal value API, and native borrow boundary |
| [design/call-and-frame-lifetimes.md](design/call-and-frame-lifetimes.md), [design/lifetimes-and-language-semantics.md](design/lifetimes-and-language-semantics.md) | 64B frame layout, call protocol, generators, finalizer queue, and ownership guarantees |
| [design/handler-and-observer-contract.md](design/handler-and-observer-contract.md), [design/debugger-frame-transfers.md](design/debugger-frame-transfers.md) | Monitoring/observing evaluator and debugger frame transfers |
| [design/extension-api.md](design/extension-api.md) | Private extension ABI, bundled value-native modules, and opaque-handle direction |
| [design/coding-guide.md](design/coding-guide.md) | Hardware-agnostic 3-layer contract and architectural rubric |
| [lint/catalog.yaml](lint/catalog.yaml), [tools/lint_static.py](tools/lint_static.py) | 25 mechanical + advisory `pj-*` lint rules and `<2s` checker |
| [design/validation.md](design/validation.md), [design/measurement.md](design/measurement.md), [design/process-accounting.md](design/process-accounting.md) | Qualification gates, benchmark methodology, and box/process accounting |
| [bench/README.md](bench/README.md), [tools/README.md](tools/README.md) | Internal benchmark suites and host tooling |
| [results/](results/) | Sealed benchmark evaluation archives (read-only evidence) |
