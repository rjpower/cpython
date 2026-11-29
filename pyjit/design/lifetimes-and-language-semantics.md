# Language requirements and runtime lifetime policy

This page separates what Python requires of object lifetime from what this
runtime chooses. [jit.md](jit.md) §1 states the rule that follows: language
behaviour is fixed, incidental behaviour is free. §2.5-§2.7 give the
design; [call and frame lifetimes](call-and-frame-lifetimes.md) states the
contracts.

## What Python requires

The [data model](https://docs.python.org/3/reference/datamodel.html#objects-values-and-types)
permits delayed or omitted garbage collection, forbids collecting reachable
objects, and calls prompt reference-counted destruction a CPython
implementation detail. `with`, `try`/`finally` and `weakref.finalize` are
the language's tools for timely cleanup.

| Constraint | What a design must show |
| --- | --- |
| Language and supported APIs | live values stay live; execution order, exceptions and explicit cleanup hold; supported observation (`sys.settrace`, `sys.monitoring`, `f_locals`) behaves as documented |
| Ownership and GC safety | every counted edge and borrowed view has a valid lifetime: no use after free, double release, missing owner or wrong GC accounting |
| Resource quality | retention is bounded through loops, recursion, suspension, frame escape and exceptional exits |
| Chosen compatibility | each retained implementation detail (finalizer order, refcount values) is named with its benefit and cost |

A difference in finalizer timing is not by itself a language violation. It
can still be an ownership bug, so a test or finding says which constraint
it exercises. A test that reads incidental timing is rewritten to check
the queue's order, not weakened to hide a failure.

## What this runtime chooses

| Topic | Choice | Contract |
| --- | --- | --- |
| Release | Python never runs inside a release. A deallocation is decrement, cascade and free; the one exception is a queue that has no memory for an entry, where the finalizer runs the upstream way | [finalizer queue](call-and-frame-lifetimes.md#finalizer-queue-and-drain-points) |
| `__del__`, weakref callbacks, `tp_finalize`, legacy `tp_del` | queued in FIFO order; run at the next drain point of the thread that released the object | same |
| Finalizer count | at most once per object; a resurrecting finalizer keeps the object and its weak references | same |
| Cyclic collection | runs at polls and `gc.collect()`; its finalizers and callbacks drain in the same pass | same |
| Writes to a waiting frame's locals | the in-flight operation keeps its operand; the old owner is parked and closed at the frame's next poll or when it retires | [frame locals](call-and-frame-lifetimes.md#frame-locals) |
| Debugger jump of a caller, or of another thread's running frame | refused with "can't jump during a call" | [refused jumps](call-and-frame-lifetimes.md#refused-caller-jumps) |
| Thread-state clear | drains after each clear that releases user objects, in upstream's order | [drain points](call-and-frame-lifetimes.md#finalizer-queue-and-drain-points) |
| Allocation failure | `MemoryError` from whatever allocation fails next, at a generated point | [register IR](register-ir.md#implicit-allocation-failure) |

The drain point at a word keeps the timing that tests read: `del x` then an
assertion on the next statement, frame-depth checks inside `__del__`, and
the lifetime of an argument. A finalizer that runs inside a C call (for
example from a `list.sort` key) runs when the call returns, not within it.

The language reference states the user-visible differences in
`Doc/reference/datamodel.rst` (`object.__del__`, frame objects),
`Doc/library/weakref.rst`, `gc.rst` and `sys.rst`.

## Frame ownership and value retirement

A frame owns its homes. A value is released when its owner is overwritten,
consumed or retired, and a dead value need not have its own instruction.

- A call result with no consumer has the destination `IR_NO_DST`, so it
  needs no home.
- A fused operation retires its inputs in its publication
  (`frame.Publish ... retire [...]`).
- Delayed cleanup is allowed but not free. A reused home accounts for its
  previous owner, a loop must not accumulate owners, and a fixed home can
  keep a large object alive for as long as the frame runs. Disposing of an
  unused result at once can cost less than moving it into a home to release
  it later.

`POP_TOP` names a register home and releases its owner. It is not an
operand-stack pop and the IR does not need it; removing one requires an
owner destination and cleanup protocol, not just its deletion.

## Observation and re-entry

Line and instruction monitoring and debugger positioning share words with
value operations. Removing a release word must still keep the supported
observation contract, which is a different requirement from keeping a
finalizer at that word.

When the runtime releases an owner, the release runs no Python, so the
frame needs no coherent state for it. Python runs at a drain point, a
poll, or a call, and the frame, `instr_ptr`, homes and exception state
are coherent there. The verifier treats a release that may drain as a
reentry: what follows it assumes no borrow, `Head` value or heap fact of
the arm survives (jit.md §2.5). The return path holds its result in C across the
callee's retirement and then publishes or discards it; that protocol is
this runtime's, not a language rule. A change to it defines its own safe
transition and the behaviour that differs.

Observation is a mode of execution, not an instruction property: monitored
code runs in a second evaluator, and the normal path pays no test (jit.md
§1, [observer contract](handler-and-observer-contract.md)).

## Scope of this page

This page governs new proposals. The golden tags and sealed historical
reviews stay unchanged. See [interpreter](interpreter.md) for the
evaluator.
