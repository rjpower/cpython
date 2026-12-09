# Memory, lifetimes and language semantics

The runtime frees objects by reference counting and breaks cycles with a
collector. This page separates what Python requires of object lifetime from
what this runtime chooses, and states the ownership rules that follow.
[jit.md](jit.md) sets the governing rule: language behaviour is fixed,
incidental behaviour is free. [Call and frame lifetimes](call-and-frame-lifetimes.md)
holds the frame and finalizer contracts; [PyValue](pyvalue.md) holds the
ownership operations.

## What Python requires

The [data model](https://docs.python.org/3/reference/datamodel.html#objects-values-and-types)
permits delayed or omitted garbage collection, forbids collecting reachable
objects, and calls prompt reference-counted destruction a CPython
implementation detail. `with`, `try`/`finally` and `weakref.finalize` are
Python's tools for timely cleanup.

| Constraint | What a design must show |
| --- | --- |
| Language and supported APIs | live values stay live; execution order, exceptions and explicit cleanup hold; supported observation (`sys.settrace`, `sys.monitoring`, `f_locals`) behaves as documented |
| Ownership and GC safety | every counted edge and borrowed view has a valid lifetime: no use-after-free, double release, missing owner or wrong GC accounting |
| Resource quality | retention is bounded through loops, recursion, suspension, frame escape and exceptional exits |
| Chosen compatibility | each retained implementation detail (finalizer order, refcount values) is named with its benefit and cost |

A difference in finalizer timing is not by itself a language violation, though
it can still reveal an ownership bug. Tests reading incidental timing are
updated to test the queue's contract rather than weakened to hide failures.

## What this runtime chooses

| Topic | Choice | Contract |
| --- | --- | --- |
| Release | Python never runs inside a release; deallocation is decrement, cascade and free. Overflowing finalizer entries spill intrusively, then to a 64-entry reserve, and only beyond that are lost and reported as an unraisable `MemoryError` | [finalizer queue](call-and-frame-lifetimes.md#finalizer-queue-and-drain-points) |
| `__del__`, weakref callbacks, `tp_finalize`, legacy `tp_del` | queued FIFO and run at the releasing thread's next drain point; `tp_finalize` runs at most once per object and resurrection keeps the object and its weakrefs | same |
| Cyclic collection & mimalloc GC | runs at polls and `gc.collect()`, draining finalizers/callbacks in-pass. On 64-bit `WITH_MIMALLOC` GIL builds (`_Py_NO_GC_HEAD`, `Include/object.h`, `pycore_gc.h`), the 16-byte `PyGC_Head` pre-header is eliminated: GC state/generation bits live in `PyObject.ob_gc_bits`, temporary `gc_refs` in `ob_gc_refs`, gen0 card marks in `mi_page_t.py_gen0_cards`, and enumeration walks mimalloc's dedicated GC heaps; managed weakref lists move out-of-line into `interp->weakrefs` (`_Py_OUT_OF_LINE_MANAGED_WEAKREF`) | same |
| Untracked fast-path flags | `_Py_OBJ_NO_COUNTED_REFS` (`ob_flags` bit 4) marks untracked immutable containers (e.g. exact tuples) holding zero counted references so deallocation skips untracking and element closes; `_PyCFunction_NewValue` (`Objects/methodobject.c`) tracks lazily only when `cls`, `module`, or a GC-capable mortal `self` (`_Py_OBJ_HAVE_GC`) requires it | `Include/object.h`, `Objects/methodobject.c` |
| Writes to a waiting frame's locals | in-flight operation keeps its operand; old owner parks in `f_parked` and closes at the next poll or frame retirement | [frame locals](call-and-frame-lifetimes.md#frame-locals) |
| Debugger jump of a caller / other thread | refused with `"can't jump during a call"` | [refused jumps](call-and-frame-lifetimes.md#refused-caller-jumps) |
| Thread-state clear & allocation failure | drains after each user-object clear in upstream's order; `MemoryError` raises at the failing allocation point | [register IR](register-ir.md#allocation-and-its-failure) |

Drain points at instruction boundaries preserve the timing tests expect (`del x`
before an assertion, frame depth inside `__del__`, argument lifetimes); a
finalizer triggered inside a C call (e.g. a `list.sort` key) runs when that C
call returns. User-visible differences are documented in
`Doc/reference/datamodel.rst`, `weakref.rst`, `gc.rst`, and `sys.rst`.

## Frame ownership and value retirement

A frame owns its `slots[]`. A value is released when its owner is overwritten,
consumed or retired, without requiring a separate instruction:

- A discarded call result targets `IR_NO_DST` (the frame's discard slot) or is
  retired in place by fused publication (`frame.Publish ... retire [...]`).
- Reused homes must account for their displaced owner, loops must not accumulate
  owners, and fixed homes should not retain large unused values indefinitely.
- `POP_TOP` names a register home to release; removing one requires an explicit
  owner destination and cleanup protocol.

## Observation and re-entry

Line/instruction monitoring and debugger positioning share words with value
operations, so removing a release word must preserve observation independently
of finalizer timing.

Because releases run no Python, a frame needs coherent state only at drain
points, polls and calls. The IR verifier treats any draining release as a
reentry: nothing after it may assume an earlier borrow, `Head` value or heap
fact survives ([jit.md](jit.md)). Observation is an execution mode rather than
an instruction property: monitored code runs in the observing evaluator while
the normal evaluator pays zero test ([observer contract](handler-and-observer-contract.md)).

## Strong edges, release and failure

Every initialized heap field owns its object edge or an immortal value; inline
scalars carry no edge. GC traversal visits initialized strong fields, masks
ownership tags, and skips weak/borrowed aliases. Always initialize storage
before tracking or publishing, publish replacements and detach displaced owners
before closing them, and acquire independent owners before any callback-capable
lookup or allocation.

Deallocators preserve the active exception and report their own errors as
unraisable. Under the **release contract**, freeing an exact `int` or `float`
box runs no Python and leaves the exception and frame unchanged (enforced in
debug/assert builds via `_PyReleaseCheck` around allocator hooks,
`_PyReftracerTrack`, and box frees); allocator hooks and reftracers
(`PyRefTracer_SetTracer`) must honor this. Releasing any other object may run
Python via the finalizer queue, so revalidation after it remains required.

Fallible preparation precedes publication; do not roll back committed callbacks,
keep old and result owners alive across publication, and revalidate caches
through explicit version/owner proofs. Opaque extension fields and globals
require owned edges with clear/traverse/release protocols
([extension API](extension-api.md)).

## Diagnostics and known gaps

`Python/gc_verify.c` marks all objects reachable from roots after a full
collection and reports any unreachable live object (missing root or traverse
visit) without freeing anything.

- Cycle collection runs at polls and `gc.collect()`; no nursery collector is
  planned.
- Finalizer entries can be lost under total memory exhaustion.
