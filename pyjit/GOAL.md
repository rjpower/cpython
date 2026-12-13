# PyJIT Goal

Build a production-quality, high-performance Python runtime around canonical 8-byte `PyValue`
words, a declarative register IR, a 2-tier SSA Method JIT, and a hot-loop Trace JIT, while
preserving Python semantics, explicit ownership, and a working native extension ecosystem.

Current measurements and verified health live in [STATUS.md](STATUS.md); forward workstreams live
in [ROADMAP.md](ROADMAP.md); runtime contracts live in
[design/runtime-architecture.md](design/runtime-architecture.md).

## Target Success Criteria

1. **Real-world speed (`<0.50×` / `>=2.0×` vs upstream CPython)**: Beat upstream CPython by `>=2×`
   geometric mean across the 16-app real-world benchmark suite under default execution
   (`PYTHON_JIT=on PYTHON_TRACE=on`, Clang ThinLTO+PGO), while maintaining clean speedups on
   real application workloads such as Marin/Zephyr.
2. **Ecosystem compatibility**: Rebuild and verify the core data, ML, RPC, and web native extension
   ecosystem (`numpy`, `scipy`, `pandas`, `pyarrow`, `polars`, `duckdb`, `protobuf`, `grpcio`,
   `orjson`, `greenlet`, `sqlalchemy`, `tensorstore`, `jaxlib`, etc.) via reproducible,
   minimal-privilege containerized builds, passing downstream test suites under default JIT+Trace.
3. **Code quality & correctness invariants**: Zero findings across all 25 mechanical rules in
   [tools/lint_static.py](tools/lint_static.py), zero missing header dependencies in
   `Tools/build/check_header_deps.py`, clean 4-config builds (`assert`, `release`, `clang`, `pgo`),
   and clean `PYTHONMALLOC=debug` runs with strict hardware-agnostic layering
   ([design/coding-guide.md](design/coding-guide.md)).

## Architectural Pillars

- **Canonical NaN-boxed `PyValue`**: One 8-byte word (inline int51, non-NaN float, tagged index, or
  heap object pointer) spans frames, containers, attributes, and rebuilt extensions.
- **Single-ended 64B frames & single-source `.rop` semantics**: `_PyInterpreterFrame` uses a compact
  `[header | slots[]]` layout; `Python/register_ops/*.rop` (and `lib/layouts.rop`) define every
  operation once, generating the tail-calling interpreter arms, shared JIT op/layout tables, JIT
  templates, and Python reference evaluator.
- **Method JIT + Trace JIT on shared `_PyJitIR` and 3-layer backend**: Hot methods compile via a
  2-tier flat-CFG SSA Method JIT (`Python/jit/method/`) with small-callee inlining, LICM, PEA, and
  direct `call rel32` dispatch; hot loops compile specialized traces (`Python/jit/trace/`) on the
  same `_PyJitIR` (`Python/jit/ir/`), linear-scan allocator (`Python/jit/target/`), and x86-64
  backend (`Python/jit/backends/x86_64/`), exiting cleanly through canonical frame slots.
- **Reference counting with headerless mimalloc cyclic GC**: Cyclic collection backed by mimalloc
  slabs and uncounted container freelists; release never runs Python (finalizers queue to a
  per-thread drain).

## Standing Decisions

- **One canonical value format**: Owning C bridges and minimal-privilege port recipes support
  third-party extensions; hard upstream C-API binary compatibility is not an admission gate.
- **Python semantics and explicit ownership are non-negotiable**: Incidental upstream details (such
  as exact finalization timing or when a tracing switch takes effect) may differ where that
  simplifies the design; language behavior, exception semantics, and refcount ownership may not.
- **Single-source declarative metadata**: Prefer `.rop` definitions (`layouts.rop`, `intrinsics.def`,
  generated `_PyJitOpInfo` / `_PyJitFieldInfo` tables) over hand-duplicated C switches across tiers.
- **Tighter hot code before layout tuning**: Improve IR quality, allocation/GC overhead, and machine
  code density before relying on binary layout tweaks.
- **Correctness gates every change; timing is recorded, never a gate**: Benchmarks compare against
  immutable baselines (`baseline-default`, `golden87`) on reserved CPU 15 with fixed hash seeds.
