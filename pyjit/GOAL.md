# PyJIT goal

Build an optimized Python runtime with a baseline method JIT and a tracing JIT
on canonical eight-byte PyValues and a register IR. Rebuild and port
extensions. Preserve Python behavior, explicit ownership and useful
observation APIs.

Selected runtime: `pyjit/golden`, the one running golden branch, at
`9aaaf50b8e0` (tag `pyjit-golden-20261204-wave3b`), selected on
2026-12-04. [STATUS](STATUS.md) has its state and numbers. Earlier goldens
are tags (`pyjit-golden-*`); golden87 (`684a98eb30e`, tag
`pyjit-golden-20261123-contract87`) is the timing control.

## How the runtime is built

- The register families (`Python/register_ops/*.rop`) are the one statement of
  what an operation does. The interpreter's arms, the baseline's stencils, the
  tracer's templates and a reference evaluator are generated from them.
  Hand-written machine lowering is limited to a closed set of value
  primitives, each tested against its C definition.
- The current baseline JIT is copy-and-patch from the interpreter's own arms,
  one form per arm. Evidence across the unified 45-benchmark suite (29 kernels +
  16 real-world apps) shows copy-and-patch stencils (~239–281 B/word) hurt
  icache/iTLB on flat loopless OOP code (`+3–26%` vs the register interpreter);
  Stage 4 replaces copy-and-patch with a lightweight direct-lowering flat-CFG
  SSA method JIT over the same `.rop` templates and x86-64 backend.
- The tracing JIT records a hot loop as a path log in an observing evaluator,
  compiles it to SSA over field operations from the arms' templates, and exits
  through the frame slots to compiled method code or the interpreter.
- Python never runs inside a release: finalizers go to a per-thread queue.

The [roadmap](ROADMAP.md) lists stage outcomes. The
[architecture](design/runtime-architecture.md) and the designs it links define
the runtime contracts. Changes follow [process](PROCESS.md) and
[validation](design/validation.md).

## Standing decisions

- One canonical value format spans frames, containers, attributes and rebuilt
  extensions. Owning bridges support incremental ports.
- Reference counting with cyclic collection. Frame storage, calls, results,
  unwind and observation share one ownership model.
- Source and binary interfaces are rebuilt as needed. Hard extension
  compatibility is not an admission gate; Python value and control behavior
  and owners are.
- Behavior that is incidental to upstream's implementation, such as finalization
  timing or when a tracing switch takes effect, may change where that
  simplifies the design. Language behavior and ownership may not.
- Tighter hot code comes before layout rules; no placement tuning.
- Measurements compare fixed workloads against immutable controls, with one
  compiler configuration and fixed affinity and hash. Interpreter comparisons
  run with the JIT off. Timing is recorded, never a gate. Startup RSS,
  zero-box counts and exact CPython destruction or display are not throughput
  gates.
- Correctness gates each step. Performance is recorded at integration points;
  the user selects the golden.
