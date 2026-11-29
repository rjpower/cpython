# Calls, frame homes and lifetimes

This page states the contracts of frame ownership, calls, finalization
and frame-locals writes. [jit.md](jit.md) gives the design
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
and every compiled copy tail-call (`frame.Enter %c resume P`). The exact
pushes are macros (`frame.PushExact`, `frame.PushBoundExact`) over
`frame.Allocate`, which needs a dominating `frame.Space`, and `obj.InitField`.
The caller's `return_slot` and `return_pc` give the result's recipient and a
real continuation word. A return takes the result's owner out of its home
(`own.Take`), retires the frame, and delivers the result with the macro
`frame.Deliver`: it stores the result into the caller's `return_slot`,
closes the displaced owner with `own.Close`, which drains the finalizer
queue where the count reaches zero, and then reads `return_pc`, because a
finalizer can change the caller's tracing and with it the return head.

- **Operand moves.** An exact push moves operand `first + k` of the call
  window into callee local `k + d` with `own.TakeRange`
  ([jit.md §3.4](jit.md#34-bounded-loops)). Its C lowering is
  `_PyRop_TakeRange`: one operand-word read per four operands, the four
  takes unrolled.
- **Call-word tests.** `frame.SelfPresent`, `frame.SelfAbsent` and
  `frame.ExactPositional` are macros over `frame.HasSelf`, a test of the
  call word, and `frame.SelfOperand`, which gives `Maybe<B>`.
- **Bound methods.** `frame.PushBoundExact` duplicates the method's function
  and receiver, then `@release_callable` closes the temporary method with
  `releases(nodrain)`: the method has no weakrefs and the callee counts its
  function and receiver, so no finalizer runs. A local method stays in its
  home, uncounted.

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

## Cells

A cell is an object whose `ref` field is a `Maybe<V>`: a vacant cell is
NULL. A read counts the contents without a lock when no store raced and
takes the cell's critical section otherwise; a store takes the section and
publishes with a release store (`obj.CellGet`, `obj.CellSwap`,
`obj.CellEmpty`, after `pycore_cell.h`). The macros `obj.CellContents`,
`obj.CellExchange` and `obj.CellTake` give the arms the contents as an
owner, or the previous contents of a store. No free-threaded build has
compiled this protocol (jit.md §7).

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
| waiting on a call (thread-owned, or an executing generator) | stores the new value, parks the old owner in the frame object's owner array, sets `disturbed` and the eval-breaker bit `_PY_FRAME_PARKED_BIT` |
| suspended, not started or finished | stores the new value and closes the old owner at once; no `disturbed` |

- `frame_write_home` in `Objects/frameobject.c` is the one writer. Every
  `FrameLocalsProxy` write (setitem, update, `|=`, `exec` into `f_locals`,
  setdefault, delete, pop), from the frame's own C calls or from another
  thread, takes it.
- Parked owners are a private array (`_PyFrameParked`, `pycore_frame.h`),
  not a Python object: `gc.get_referents(frame)` does not show it, and
  `tp_traverse` visits each owner. The array is created, grown and detached
  under the frame object's critical section.
- The frame closes its parked owners at its next poll: `_Py_HandlePending`
  sees `_PY_FRAME_PARKED_BIT`, closes the current frame's owners between
  two words (`_PyFrame_TakeParked`, `_PyFrame_CloseParked`) and drains. A
  frame that retires closes them too, last, after its own homes
  (`_PyFrame_ClearExceptCode`, `tp_clear`, dealloc). A frame with a frame
  object takes that out-of-line retire already, so the normal path pays
  nothing.
- A bound per home per word would be unsound. A new run of the same word
  borrows in place the value that the previous write installed, as in a
  loop over `g(x)` where `g` rebinds `x`; closing the earlier owner would
  free a value that the in-flight call reads. A callee that rewrites a
  caller's local in a loop still grows the caller's set until the caller
  polls or retires.
- The in-flight operation keeps the operand it read; the next read sees the
  new value.
- `disturbed` is a byte of its own, set with a release store (after the
  park) and read and cleared by `_PyFrame_TakeDisturbed` (a relaxed load,
  then an exchange only if set). Upstream has no counterpart; no
  free-threaded build has run it (jit.md §7). The interpreter never reads it; compiled code
  that keeps homes in registers tests it after each call that can run
  Python and clears it when it rereads the homes.
- `frame.f_lineno = n` writes homes directly with no call in flight; it
  releases at once and does not set `disturbed`.

## Refused caller jumps

The `f_lineno` setter (`Objects/frameobject.c`, `frame_jump.c`) refuses a
running frame that is not the innermost observed frame of the calling
thread: it raises `ValueError` "can't jump during a call". A frame with a
call in flight has a callee that is running or has not yet returned to it,
and a frame that runs on another thread is the same case. The refusal comes
before the setter resolves the frame's switch word. The setter still jumps the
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
| call(fn, a, b) | deallocators of `unicode`, curses, sqlite and `_tkinter`; type, code, function and dict watchers that run Python; legacy `tp_del` (the entry holds the object, and a thread-local marker lets its release continue the dealloc) | `fn(a, b)` |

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
| explicit | `gc.collect()`, interpreter finalization, and `PyThreadState_Clear`, which drains after each clear that releases user objects, in upstream's order, and after the free-threaded `_Py_brc_remove_thread` |
| collector | `finalize_garbage` and the weakref pass drain in the pass, before the resurrection check |

A release that may drain is a reentry for the verifier: its kills apply
after it, so an arm reads what it needs before it releases. A release whose
contract drains nothing says `releases(nodrain)` with evidence (jit.md
§2.5). `Return.Ordinary` delivers through `frame.Deliver`, which drains
before the caller goes on, so a finalizer sees a coherent caller frame.

- **Without memory** for an entry, `_PyFinalizerQueue_PushDying` reserves
  its slot before it resurrects the object and reports failure;
  `PyObject_CallFinalizerFromDealloc` then finalizes the upstream way,
  inside the release.
- **Entries have a state**: waiting, running, done. Freeing a thread's
  queue hands its waiting entries to the freeing thread's queue or, failing
  that, to the interpreter as a pending call, and never frees a queue that
  still holds entries. A running entry is not pushed again.
- The free-threaded build gives each thread its own queue, drained by the
  thread whose decrement reached zero.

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
