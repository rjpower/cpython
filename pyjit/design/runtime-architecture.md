# Runtime architecture

The runtime is a CPython fork with one value representation, a register IR,
a generated tail-calling interpreter, reference counting with a cycle
collector, and two JIT tiers. This page names the parts and links the page
that owns each. [Status](../STATUS.md) holds the selected golden, its
measurements and its limits.

```mermaid
flowchart TD
    Source[Python source] --> Stack[Stack bytecode: co_code, .pyc]
    Stack -->|first call| IR[Register IR and its families]
    IR --> VM[Generated tail-calling interpreter]
    VM --> Feedback[Feedback and specialization]
    VM --> Baseline[Baseline JIT: copy and patch]
    Feedback --> Trace[Tracing JIT: record, optimize, compile]
    Baseline --> Native[x86-64 code]
    Trace --> Native
    Native -->|exits and hand-offs| VM
    Values[PyValue and reference counting] --- VM
    Values --- Native
    Ext[Rebuilt extensions] --> Values
```

## Parts

| Part | What it is | Owner page |
| --- | --- | --- |
| PyValue | One eight-byte word for every Python value in frames, containers and fields: inline int51 and non-NaN float, or an object pointer; reference counted | [PyValue](pyvalue.md) |
| Value API | The C interface over PyValue, and the `PyObject *` layer of thunks over it | [value API](value-api.md) |
| Register IR | One word per operation over frame slots; families, arms and facts are written in `.rop` files and checked by the generator | [register IR](register-ir.md) |
| Interpreter | Generated arms dispatched by tail call; a second evaluator for monitored code; feedback and specialization | [interpreter](interpreter.md), [handler and observer contract](handler-and-observer-contract.md) |
| Calls and frames | Owning frames in thread chunks, binding plans, return continuations, generators, finalizer queue | [calls, frames and lifetimes](call-and-frame-lifetimes.md) |
| Debugger | Entry as an observer transaction, `f_lineno` jumps, `f_locals` writes | [debugger transfers](debugger-frame-transfers.md) |
| Memory | Reference counting, cycle collection, release and reentry rules, language requirements | [lifetimes](lifetimes-and-language-semantics.md) |
| Native boundary | The per-thread borrow stack and the parser and Clinic entry points that use it | [native boundary](native-boundary.md) |
| Extensions | Private ABI, owned bridges, state of each bundled module | [extension API](extension-api.md) |
| Baseline and tracing JIT | Copy-and-patch stencils of the interpreter's arms; a trace recorder, optimizer and x86-64 backend | [JIT design](jit.md), [externs and the call backend](externs-and-call-backend.md) |
| Measurement | Benchmarks, timing rules, process accounting and admission suites | [measurement](measurement.md), [validation](validation.md), [process accounting](process-accounting.md) |

## Rules that hold in every part

- Python semantics are fixed: descriptors and hooks, arbitrary-size integers,
  object identity, exceptions and callbacks. A specialization guards the common
  case and keeps the generic path for the rest.
- A frame slot is a memory home, not a machine register or an SSA name.
- Ownership is explicit. A home owns its value; a borrow is a C-local view of
  an owner that must outlive it. Every handler and extern declares its
  contract; the generator verifies it and does not infer it.
- Release runs no Python. Finalizers queue and run at drain points.
- Monitoring is a mode of execution. The normal evaluator pays nothing for it.
- Incidental behaviour that upstream CPython has, such as finalization timing,
  may differ when that simplifies the design.

## Supported profile

Linux x86-64 with the GIL, built with GCC 15 or clang (tail calls need
`musttail`). Free-threaded and 32-bit builds do not compile. Extensions are
rebuilt against the private ABI.

## Next steps

Round tj96 Stage 2 (frame contract, `Call.Init` without the shim,
`Binary.PyMethod`, logged/opaque generic calls, and virtual inlined frames)
is promoted as `pyjit-golden-20261203-frames96`. Next: a bounded structural
cleanup pass (`trace_x64.c`, `trace_expand.c`, static-word constants, dead
header bits), then Stage 3 (polymorphic receivers, inlined side exits,
register-state linking, recordings surviving returns, representation &
ownership passes). [Status](../STATUS.md) lists current measurements and gaps.
