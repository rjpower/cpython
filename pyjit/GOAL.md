# PyJIT goal

Build an optimized Python runtime with a baseline method JIT and a tracing JIT
on canonical eight-byte PyValues and a register IR. Rebuild and port
extensions. Preserve Python behavior, explicit ownership and useful
observation APIs.

Selected runtime: `pyjit/golden`, the one running golden branch, at
`1de3e678f2c` (tag `pyjit-golden-20261201-hoist95`), selected on
2026-12-01.  It is round tj95: traces see through their own operations
(visible container bodies, facts through `own.Dup`, refcounts by facts),
guard floats per operand and check NaN only where a double becomes a word,
and peel loops so invariant guards and loads leave them.  `PYTHON_TRACE`
is on by default.  Against the stage-1 golden (`40a050776ab`, tag
`pyjit-golden-20261201-see95`) its default mode runs 0.994 on the all-29
geomean, nbody 0.731; against tj94 (`da295629781`) nbody's trace runs 0.41
of the instructions (summaries: loom artifacts `tj95-stage1-readout` and
`tj95-stage2-readout`).  golden87 (`684a98eb30e`, tag
`pyjit-golden-20261123-contract87`) ran 0.876 of upstream's time and stays
the timing control.  Earlier goldens are tags (`pyjit-golden-*`).

Next: stage 3, externs and the call backend
([design](design/externs-and-call-backend.md)), and exits that never
allocate (jit.md §8.1 item 11).

## Next steps

The [tiers87 plan](design/proposals/tiers87.md) set three phases; the
[rir90 plan](design/proposals/rir90.md) moved semantics to register
families before the compilers:

1. **Contract87, the interpreter's last stack wave** (done: golden87).
2. **A baseline method JIT** (done: the selected runtime).  Copy-and-patch
   from the interpreter's own arms, one form per arm; every word boundary
   is an interpreter state, so it needs no deoptimization.
3. **The DSL on JIT-visible primitives, then a tracing JIT** (designed:
   [JIT design](design/jit.md); its preparation and the first tracing JIT
   are done: the selected runtime; round tj93 cleans the trace IR's
   representation (one compile zone, named trace operands) and brings
   calls into traces by inlining, §8.1 item 1, with snapshots that
   describe a stack of frames).  The
   families gain declared object layouts, field loads and stores,
   allocation, bounded loops and one speculation construct, so a type
   check or a list step is loads, stores and guards that every tier can
   optimize.  Python never runs inside a release: finalizers go to a
   per-thread queue.  The observing evaluator records a hot loop as a path
   log; the trace is compiled afterwards from the arms' templates to SSA
   over field operations, and exits through the frame slots to baseline
   code or the interpreter.  An optimizing method tier waits for evidence
   that traces leave a gap.

The register families (`Python/register_ops/*.rop`) are the one statement
of what an operation does.  The interpreter's arms, the baseline's
stencils, the tracer's templates and a reference evaluator are generated
from them.  Hand-written machine lowering is limited to a closed set of
value primitives, each tested against its C definition.

## Standing decisions

- One canonical value format spans frames, containers, attributes and rebuilt
  extensions. Owning bridges support incremental ports.
- Reference counting with cyclic collection is selected. Frame storage, calls,
  results, unwind and observation share one ownership model.
- Rebuild source and binary interfaces as needed. Hard extension compatibility
  is not an admission gate; Python value/control behavior and owners are.
- Semantics that are incidental to upstream's implementation, such as
  finalization timing or when a tracing switch takes effect, may change where
  that simplifies the design. Language behavior and ownership may not.
- Tighter hot code comes before layout rules; no placement tuning.
- Compare fixed workloads and immutable controls using one GCC configuration
  and fixed affinity and hash. Interpreter comparisons run with the JIT
  disabled; JIT measurements report cold and warm time separately. Startup
  RSS, zero-box counts and exact CPython destruction or display are not
  throughput gates.
- Workers implement bounded units; the coordinator owns integration,
  qualification, measurement and selection. Correctness gates each step;
  performance is recorded at integration points and selection is the
  user's.

## Controls and records

Golden87 is the runtime baseline. Golden86, golden85, golden84, golden82,
golden73 and selected57 remain immutable comparison controls; their evidence is preserved
without making it a prerequisite. [Status](STATUS.md) records the selected
runtime's measurements and limits; the [active plan](issues/interpreter-performance56/plan.md)
and each wave's record hold the work. The [trial report](issues/register-semantics59/report.md)
keeps the history of earlier selections and rejected rounds.

The [roadmap](ROADMAP.md) describes stage outcomes; the
[architecture](design/runtime-architecture.md) and linked designs define the
runtime contracts. Follow [process](PROCESS.md) and
[validation](design/validation.md) for changes.
