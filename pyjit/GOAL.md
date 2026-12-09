# PyJIT goal

Build an optimized Python runtime around canonical eight-byte `PyValue` words, a register IR, a
2-tier SSA method JIT, and a hot-loop tracing JIT. Rebuild and port extensions. Preserve Python
behavior, explicit ownership, and useful observation APIs.

The selected golden, benchmark progression, and active targets live in [STATUS](STATUS.md). The
[roadmap](ROADMAP.md) records stage outcomes; [runtime-architecture.md](design/runtime-architecture.md)
and its linked designs define runtime contracts. Changes follow [PROCESS](PROCESS.md) and
[validation](design/validation.md).

## How the runtime is built

- **Canonical NaN-boxed `PyValue`**: one eight-byte word (inline int51, non-NaN float, or heap
  object pointer) spans frames, containers, attributes, and rebuilt extensions.
- **Single-ended 64B frames & register bytecode**: `_PyInterpreterFrame` uses a compact
  `[header | slots[]]` layout; register families (`Python/register_ops/*.rop`) are the single
  definition generating the tail-calling interpreter arms, JIT templates, and reference evaluator.
- **2-tier SSA method JIT + trace JIT on shared `_PyJitIR`/`_PyJitAsm`**: hot methods compile via
  a flat-CFG SSA method JIT (`Python/method_*.c`) with inlining, PEA, and direct `call rel32`
  dispatch; hot loops compile specialized traces (`Python/trace_*.c`) on the same IR and 3-layer
  x86-64 backend, exiting cleanly through frame slots.
- **Reference counting with `_Py_NO_GC_HEAD` mimalloc GC**: headerless cyclic GC backed by mimalloc
  slabs and freelists; release never runs Python (finalizers queue to a per-thread drain).

## Standing decisions

- One canonical value format spans frames, containers, attributes, and rebuilt extensions. Owning
  bridges support incremental ports.
- Reference counting with cyclic collection: frame storage, calls, results, unwind, and observation
  share one explicit ownership model.
- Source and binary interfaces are rebuilt as needed. Hard extension compatibility is not an
  admission gate; Python value/control behavior and explicit ownership are.
- Incidental upstream behavior (such as finalization timing or when a tracing switch takes effect)
  may differ where that simplifies the design; language behavior and ownership may not.
- Tighter hot code comes before layout rules; no placement tuning.
- Measurements compare fixed workloads against immutable controls (`baseline-default` and
  `golden87`) with fixed affinity and hash; timing is recorded, never a gate. Correctness gates
  each step.
