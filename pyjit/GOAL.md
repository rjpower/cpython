# PyJIT goal

Build an optimized Python runtime with a baseline method JIT and a tracing JIT
on canonical eight-byte PyValues and a register IR. Rebuild and port
extensions. Preserve Python behavior, explicit ownership and useful
observation APIs.

Selected runtime: `pyjit/golden`, the one running golden branch, at
`da295629781` (tag `pyjit-golden-20261201-traceon94`), selected on
2026-12-01.  It is round tj94, visible arithmetic (`4a4b68f335d`, tag
`pyjit-golden-20261201-arith94`), with `PYTHON_TRACE` on by default: the
numeric, compare and truth fast paths are `.rop` over declared machine
primitives, one statement per operator, so traces keep ints and doubles
unboxed; trace contracts are checked; frame transitions are stated once
in the `.rop`.  97 loops compile on the 29 kernels.  Against the previous
golden (`3d6f305aa59`, tag `pyjit-golden-20261130-calls93`), timed in the
same session on the all-29 geomean, its interpreter runs 1.007, its
default mode with tracing off 1.001 and with tracing on 0.978 of the
previous golden's default mode (summaries: loom artifacts `tj94-readout`
and `tracing-perf-tj94`).  golden87 (`684a98eb30e`, tag
`pyjit-golden-20261123-contract87`) ran 0.876 of upstream's time and stays
the timing control.  Earlier goldens are tags (`pyjit-golden-*`).

Next: round tj95, trace quality and coverage, from the tracing analysis:
the thrash rule, visible GIL-build list, tuple and iteration primitives,
facts through `own.Dup` with refcounts lowered by facts, a direct float
path, and recordings that survive the root frame's return.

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
