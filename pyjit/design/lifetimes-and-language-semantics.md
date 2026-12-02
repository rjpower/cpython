# Memory, lifetimes and language semantics

The runtime frees objects by reference counting and breaks cycles with a
collector. This page separates what Python requires of object lifetime from
what this runtime chooses, and states the ownership rules that follow.
[jit.md](jit.md) §1 gives the governing rule: language behaviour is fixed,
incidental behaviour is free. [Call and frame lifetimes](call-and-frame-lifetimes.md)
holds the frame and finalizer contracts; [PyValue](pyvalue.md) holds the
ownership operations.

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
| Release | Python never runs inside a release. A deallocation is decrement, cascade and free. A finalizer entry that finds no queue memory spills through the object's own links, then a reserve of 64; past that it is lost and reported as an unraisable `MemoryError` | [finalizer queue](call-and-frame-lifetimes.md#finalizer-queue-and-drain-points) |
| `__del__`, weakref callbacks, `tp_finalize`, legacy `tp_del` | queued in FIFO order; run at the next drain point of the thread that released the object | same |
| Finalizer count | at most once per object; a resurrecting finalizer keeps the object and its weak references | same |
| Cyclic collection | runs at polls and `gc.collect()`; its finalizers and callbacks drain in the same pass | same |
| Writes to a waiting frame's locals | the in-flight operation keeps its operand; the old owner is parked and closed at the frame's next poll or when it retires | [frame locals](call-and-frame-lifetimes.md#frame-locals) |
| Debugger jump of a caller, or of another thread's running frame | refused with "can't jump during a call" | [refused jumps](call-and-frame-lifetimes.md#refused-caller-jumps) |
| Thread-state clear | drains after each clear that releases user objects, in upstream's order | [drain points](call-and-frame-lifetimes.md#finalizer-queue-and-drain-points) |
| Allocation failure | `MemoryError` from whatever allocation fails next, at a generated point | [register IR](register-ir.md#allocation-and-its-failure) |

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

## Strong edges and publication

Every initialized heap field owns its object edge or an immortal value. Inline
scalars have no edge. Traversal visits the initialized strong fields, masks the
ownership tags before it touches an object, and skips weak or borrowed
aliases. The cyclic collector sees container, cell, instance and extension
payload edges under the same rule.

Initialize storage before tracking or publishing it. Publish the replacement
and detach the old owner before releasing it. Capture independent owners before
an allocation or callback if a borrowed table or frame view could change; no
stale entry pointer survives a resize, a callback's mutation or a retirement.

## Release, reentry and failure

Closing an object can run Python through a weakref callback or finalizer
(queued, see above). Release order, the primary exception and initialized live
homes stay observable. A deallocator preserves the exception it entered with
and reports its own failures as unraisable.

Freeing an exact `int` or `float` box never runs Python and never changes the
current exception. Allocator hooks (for allocation as well as free) and
reftracers (`PyRefTracer_SetTracer`) never run Python, never raise and never
change the current exception. Canonicalizing a value therefore frees its box at
once. Assert builds check this in `obmalloc.c`, `_PyReftracerTrack` and the box
free in `_PyValue_Canonicalize`: the exception and frame must be unchanged
(`_PyReleaseCheck`). Releasing any other object can run Python, so
revalidation after it stays.

Fallible preparation precedes publication. Failure before commit differs from
cleanup after commit: do not roll back callbacks or overwrite their progress.
Keep old and result owners until the caller-state publication point, then
refresh interpreter and JIT state after callback-capable cleanup. Type caches
and feedback need a lifetime and invalidation proof; a pointer-kind check or a
late version comparison cannot save a dangling borrow.

Opaque extension fields, globals and buffers need owned edges and clear,
traverse and release protocols; a call-local handle never becomes a persistent
root ([extension API](extension-api.md)).

## Diagnostics

Test refcounts, traversal, cycles, reentry and, where they apply, sanitizers.
`Python/gc_verify.c` marks everything reachable from the roots after a full
collection and reports each live object it did not reach (a missing root or
traverse visit). It frees nothing.

## Known gaps

- Cycle collection runs at polls and `gc.collect()`; no nursery or other
  collector is planned.
- Finalizer entries can be lost under memory exhaustion.
