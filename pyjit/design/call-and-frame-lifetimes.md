# Calls, frame homes and lifetimes

This page states the contracts of frame ownership, calls, finalization
and frame-locals writes on `pyjit/ir91`. [jit.md](jit.md) gives the design
and its reasons (§2.2, §2.5-§2.7); each section below states a contract
once and links there. [Register IR](register-ir.md) owns words and body
form, [lifetimes and language semantics](lifetimes-and-language-semantics.md)
separates what Python requires from what this runtime chooses, and the
[observer contract](handler-and-observer-contract.md) owns observation.
[Status](../STATUS.md) owns qualification.

## One owning frame

A frame (`_PyInterpreterFrame`, `Include/internal/pycore_interpframe_structs.h`)
is a fixed header and a run of homes. Every home holds a canonical `PyValue`
or NULL, and NULL is the only mark of an empty home: no bitmap shadows it.

| State | Fields |
| --- | --- |
| Lifetime | `f_executable` (code) and `f_funcobj` are separate owners, because `function.__code__` is mutable |
| Storage | `previous`, `base` (the homes), `owner` |
| Execution | `instr_ptr`, `ir_words`, `return_pc`, `return_slot` |
| Derived caches | `f_globals`, `f_builtins`, borrowed |
| Dynamic bindings | `f_locals` (owner, may be NULL), `pending_kwargs` (a local index or `IR_NO_DST`) |
| Observation | `frame_obj` (owner, may be NULL), `visited`, `external`, `disturbed` |

The header is 96 bytes in the GIL build; a static assert in the header
keeps it. Thread frames keep their homes on the thread's value stack and
their headers on a header stack that grows down from the other end of the
same chunk. A generator and an escaped frame object embed the header and
their homes (`owned_slots`). A frame object is optional for ordinary calls.

Homes are the slots of jit.md §2.2: locals, cells, free variables, constant
homes, then temporaries. A local stays observable after its last read, and
a dead temporary owns its value until an operation consumes it. So owner
occupancy, not future-read liveness, decides when a home may be reused or
cleared. GC traversal and frame copies read the frame's actual homes.

| Fact | Meaning |
| --- | --- |
| Initialized | the bits are a canonical `PyValue` or NULL |
| Owning | a counted edge must stay or be retired; NULL owns nothing |
| Logically absent | no value remains logically; physical NULL proves it, but absence alone grants no readability |
| Pending empty kwargs | no dict has been exposed; one local index records it |

### Storage frontier

A thread chunk has one initialized frontier. Below it, unused value cells
are NULL and live homes are canonical. A push truncates the frontier
before it writes a header over value storage, initializes only a newly
exposed suffix (`_PyStackChunk_EnsureFrameStorage`; the cold
`_PyStackChunk_ExtendInitialized`), and then commits the stack pointers.
The commit calls no one: it allocates nothing, releases nothing and runs
no Python.

A departing frame stays reserved through every close, even after it is
unlinked, and leaves NULL cells before the stack pops. A finalizer can move
the frontier, so a pop keeps the newest frontier and never restores a saved
one. A fresh chunk starts at its data and assumes no zeroed memory.

## Calls

The caller owns its call window until the callee frame is committed.
Operands move into the callee's first locals; the callee owns them from
then on. Ownership transfers once, at the commit, and nothing is replayed
after it.

| Arm | Admission |
| --- | --- |
| `py.Call.Exact`, `BoundExact`, `Init` | function or class version, exact positional shape, frame space, recursion budget |
| `py.Call.PyGeneral`, `py.CallKw.Plan` | function version and the site's `_PyBindPlan`: defaults, `*args`, `**kwargs`, one to three keywords |
| `py.Call.Generic`, `py.CallKw.Generic`, `py.CallEx.*` | anything: the generic provider |
| `py.Call.Observed` and the other observed arms | monitored code (observer contract) |

Each guard of a specialized arm is a `cf.Check` and misses before any
effect with the window intact. The miss is a tail call to the family's
generic arm on the same entry. A plan binds only what it fully fits:

- supplied count, executable and capacity are checked, defaults come from
  the function's current defaults tuple, and an empty `*args` is the
  immortal empty tuple;
- a plan that does not fit declines at bind time and the call takes the
  generic provider;
- keyword plans compare each name by identity with the guarded code's
  name; an equal but non-identical name takes the generic provider.

A frame push and the switch into the callee are one function that the arm
and every compiled copy tail-call (`frame.Enter %c resume P`). The caller's
`return_slot` and `return_pc` give the result's recipient and a real
continuation word. A return takes the result's owner out of its home
(`own.Take`), retires the frame, drains finalizers, then delivers the
result to the caller's recipient (`py.Return.*`).

| Resource | Before the commit | After it |
| --- | --- | --- |
| Callable | caller window owner | callee's function owner |
| Positional arguments, receiver | caller window owners | the same owners as the callee's locals |
| Fixed keywords | caller window owners | callee locals, moved through at most three C-local owners |
| Missing defaults | the defaults tuple | callee-owned duplicates |
| Empty kwargs | prepared dict or virtual binding | an owning local or the pending index |

### Home borrows cross calls

No call is anchored. An arm reads its operands in place across a call with
no duplicate and no close around it.

- A borrow of a home survives `runs_python`, `polls` and releases. It ends
  only at `switches_frame`, which leaves the frame. At re-entry the borrow
  detaches from its home and keeps the value's facts; the home's facts end.
  The verifier states this once, as `HOME_KILLS`.
- It is sound because Python reaches a waiting frame's homes only through
  `f_locals`, whose writes park the old owner (below). A call that reads
  `x` and a callee that rebinds `x` through a proxy leave the call with its
  original `x`.
- A failed call retires its operands where they stand
  (`@retire_failed_args`).

### Generic-site call feedback

`py.Call.Generic` and `py.CallKw.Generic` record their target in
`_PyFbCall.seen` (`pycore_feedback.h`, jit.md §4.2):

| Field | Meaning |
| --- | --- |
| `last` | the callable's word, compared and never dereferenced |
| `key` | `NONE`, a function version, `OBJECT`, or `MEGA` after a second target |
| `count` | saturating count of calls |

The inline path tests a shared entry, then `last`, then counts. A change
of target goes out of line (`_PyRop_RecordCallTargetChange`), where the
key is derived; two closures of one code are one target. The entry holds no
reference, so a freed callable's address can recur: the entry is a hint,
and a consumer guards at its site, as every specialized arm does. A
respecialization keeps `seen`. A site of Python functions specializes after
about two calls, so the generic arms see only those calls.

## Generator entry

Creating a generator or coroutine moves the frame into its object. A
whole-image certificate lets the move copy the header and bindings and set
the new scratch to NULL; otherwise the copy keeps the scratch that
`GET_ITER` of a generator expression can leave. The code owner and the
moved values stay valid through the move.

## Deferred empty kwargs

A statically eligible immutable `**kwargs` binding is recorded as
`pending_kwargs` while its physical home is NULL; it is not an unbound
local. The compiler inserts `py.MaterializeKwargs` before the first read,
including reads that register folding would absorb. Frame-object
publication materializes the binding before locals or the debugger read
it. Allocation failure follows the allocation rule in
[register IR](register-ir.md#implicit-allocation-failure).

## Frame locals

Writes through `frame.f_locals` come from C code, so their target frame is
waiting on a call, suspended or finished (jit.md §2.6).

| Frame state | A write to a home |
| --- | --- |
| waiting on a call (thread-owned, or an executing generator) | stores the new value, appends the old owner to the frame object's `f_parked` list (made on the first park), and sets `disturbed` |
| suspended, not started or finished | stores the new value and closes the old owner at once; no `disturbed` |

- `frame_write_home` in `Objects/frameobject.c` is the one writer. Every
  `FrameLocalsProxy` write (setitem, update, `|=`, `exec` into `f_locals`,
  setdefault, delete, pop), from the frame's own C calls or from another
  thread, takes it.
- `_PyFrame_ClearExceptCode` detaches the list and closes it last, after
  the frame's own homes. A frame with a frame object takes that out-of-line
  retire already, so the normal path pays nothing.
- The in-flight operation keeps the operand it read; the next read sees the
  new value.
- `disturbed` is a byte of its own, set with a relaxed atomic store and
  read and cleared by `_PyFrame_TakeDisturbed` (a relaxed load, then an
  exchange only if set). The interpreter never reads it; compiled code
  that keeps homes in registers tests it after each call that can run
  Python and clears it when it rereads the homes.
- `frame.f_lineno = n` writes homes directly with no call in flight; it
  releases at once and does not set `disturbed`.

## Refused caller jumps

The `f_lineno` setter (`Objects/frameobject.c`, `frame_jump.c`) refuses a
frame that is not the innermost observed frame: it raises `ValueError`
"can't jump during a call". A frame with a call in flight has a callee
that is running or has not yet returned to it. The setter still jumps the
observed frame with callers above it, and it still jumps a suspended
generator.

A waiting caller's continuation changes only through the monitoring walk,
which rewrites its `return_pc` to the switch word when monitoring changes.
There is no pending-redirect state, no post-call redirect check and no
redirect exit on a generic arm. `IR_REDIRECT` stays: a callback may
redirect the frame that it observes.

## Finalizer queue and drain points

Python never runs inside a release (jit.md §2.5). A deallocation is C
only. A type with `tp_finalize`, a weakref callback and a C deallocator
that calls Python push an entry onto the current thread's queue
(`pycore_finalizer_queue.h`, `Python/finalizer_queue.c`):

| Entry | Pushed by | Runs |
| --- | --- | --- |
| finalize(object) | `PyObject_CallFinalizerFromDealloc` (the object is resurrected, count held by the entry); the collector | `tp_finalize`, at most once |
| callback(ref, fn) | `PyObject_ClearWeakRefs`; the collector | `fn(ref)` |
| call(fn, a, b) | deallocators of `unicode`, curses, sqlite and `_tkinter`; type, code, function and dict watchers that run Python | `fn(a, b)` |

Entries run in FIFO order, and an object's finalize entry precedes its
callbacks. A drain runs until the queue is empty, saves and restores the
thread's pending exception, and sends an exception from an entry to the
unraisable hook.

| Drain point | Where |
| --- | --- |
| zero path of a close | `close_dispatch`; `_PyValue_XCloseDraining`; `frame.Deliver` and `frame.RetireEmpty` on their own zero paths |
| error | `process_error` |
| exit after a `runs_python` leaf | `ROP_EXIT_DRAIN`: one compare and branch on the next, branch, jump and redirect exits that every path reaches through a leaf; it tail-calls `drain_dispatch`, which drains and dispatches |
| a leaf that rejoins the hot path, and arms that enter, return, yield or transfer | where the leaf returns |
| poll | a push sets `_PY_FINALIZERS_PENDING_BIT`; the next backedge or function start drains |
| explicit | `gc.collect()`, `PyThreadState_Clear`, interpreter finalization |
| collector | `finalize_garbage` and the weakref pass drain in the pass, before the resurrection check |

The verifier treats a release as outside reentry, and the drain comes
after the arm's last use of any borrow. `Return.Ordinary` drains before it
delivers its result, so a finalizer sees a coherent caller frame. The
free-threaded build gives each thread its own queue, drained by the thread
whose decrement reached zero.

## Semantic iteration, delegation and input resume

| Outcome | Retained homes | Defined recipient | Retired homes |
| --- | --- | --- | --- |
| `FOR_ITER` body | iterator B, cursor B+1 | item A, unless discarded | consumed scratch |
| `FOR_ITER` exhaustion | the last loop item | none | B and B+1 |
| `SEND` yield | receiver B, cursor B+1 | yielded value B+2 | the sent input |
| `SEND` completion | outer anchors of the frame | value A, unless discarded | B, B+1, B+2 |
| `CLEANUP_THROW` completion | outer anchors | shared delegation result A | its four-input window |

A completion helper detaches its windows before their owners close,
publishes outputs and the continuation, and then closes. A last-owner
finalizer queued by that close runs at the next drain point, with a valid
running frame. For `IR_NO_DST` input, `SEND` detaches its source transfer
cell and commits the resumed child's frame, exception and recursion links
before it closes the held input. Delegated suspension keeps the real
receiver relationship that `yield from` inspection needs.

## First-output publication phase

`frame.Publish {dst = %v} retire [spent x, old dst, ...] at P` writes the
destination homes and then closes the retired owners in order. A close
that reaches zero queues what runs Python and does not run it, so the frame
is coherent when the close happens, and P names the state a snapshot after
the word restores. The result is published before its inputs retire.

For a folded local, the old home stays owning until retirement begins, and
the new result stays owned in C until the retirement succeeds; the final
store then replaces the home and closes the displaced owner. A failure
closes the C-owned result and keeps what callbacks wrote. For a temporary
destination, the published home owns the result and the unwinder handles
it after an error.

## Boundary of the tracing JIT

Machine registers, deoptimization snapshots and OSR belong to the tracing
JIT (jit.md §6.5, §6.6). They recover the frame described here, and test
`disturbed` after each call that can run Python.
