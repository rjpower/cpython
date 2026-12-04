# Calls, frames and lifetimes

This page states who owns a frame, its homes and its call operands at each
step, and how calls, generators, frame-locals writes and finalizers keep
that ownership. [Register IR](register-ir.md) owns words and operand forms,
[interpreter](interpreter.md) owns dispatch, and the
[observer contract](handler-and-observer-contract.md) owns observation.
[Lifetimes and language semantics](lifetimes-and-language-semantics.md)
separates what Python requires from what this runtime chooses.
[jit.md](jit.md) gives the reasons for the release and borrow rules.
[Status](../STATUS.md) owns qualification. Arms are `py.Family.Arm` and leaves
`dialect.Name`, declared in `Python/register_ops/*.rop`.

## One owning frame

A frame (`_PyInterpreterFrame`, `Include/internal/pycore_interpframe_structs.h`)
is a fixed header and a run of homes. Every home holds a canonical `PyValue`
or NULL. NULL is the only mark of an empty home; no bitmap shadows it.

| State | Fields |
| --- | --- |
| Lifetime | `f_funcobj` (owner); `f_executable` (code) is borrowed from `f_funcobj` in thread frames unless `owns_code` is set on `__code__` reassignment (owned in generator, frame-object, and entry frames) |
| Storage | `previous`, `base` (the homes), `owner`, `depth` (Python frames up to this one; compared with `tstate->depth_soft` at `py.Start`) |
| Execution | `instr_ptr`, `ir_words`, `return_pc`, `return_slot` |
| Derived caches | `f_globals` (borrowed, stored by caller); `f_builtins` is derived from `f_funcobj` (`_PyFrame_GetBuiltins()`) |
| Dynamic bindings | `f_locals` (owner, may be NULL), `pending_kwargs` (a local index, or `IR_NO_DST`) |
| Observation & cold path | `frame_obj` (owner, may be NULL), `cold` (frame object or `owns_code`: single test for fast retirement), `owns_code`, `disturbed` |

The header is 96 bytes in the GIL build; a static assert keeps it. `owner`
says where the homes live: `FRAME_OWNED_BY_THREAD` (the thread's value stack),
`FRAME_OWNED_BY_GENERATOR` (`gi_iframe.owned_slots`),
`FRAME_OWNED_BY_FRAME_OBJECT` (`owned_slots` of a frame object that outlived
its call) or `FRAME_OWNED_BY_INTERPRETER` (entry and trampoline frames). A
frame object is optional. A thread frame that retires while its object is
still referenced hands its homes to the object (`take_ownership`,
`Python/frame.c`).

Homes are the slots of one frame: locals, cells, free variables, constant
homes, then temporaries. A local stays observable after its last read, and a
dead temporary owns its value until an operation consumes it. So owner
occupancy, not future-read liveness, decides when a home may be reused or
cleared. GC traversal and frame copies read the actual homes.

### Storage frontier and thread chunks

A thread's frames live in chunks (`_PyStackChunk`, `Include/cpython/pystate.h`).
In a chunk the homes form a value stack that grows up from the start, and the
headers form a frame stack that grows down from the end. A push fits when its
words are fewer than the gap between `datastack_top` and `datastack_limit`;
otherwise `push_chunk` adds a chunk.

Each chunk has one initialized frontier. Below it, unused value cells are
NULL and live homes are canonical. A push truncates the frontier to the
header it is about to write, fills only a newly exposed suffix with NULL
(`_PyStackChunk_EnsureFrameStorage`; the cold `_PyStackChunk_ExtendInitialized`)
and commits the stack ends. The commit allocates nothing, releases nothing and
runs no Python.

A departing frame stays reserved through every close, even after it is
unlinked, and leaves NULL cells before the stack pops
(`retire_thread_frame`, `Python/ceval_call.h`). A finalizer in the close can
move the frontier, so a pop writes only the stack ends. A fresh chunk starts
at its data and assumes no zeroed memory.

## Calls

The caller owns its call window until the callee frame is committed.
Operands move into the callee's first locals; the callee owns them from then
on. Ownership transfers once, at the commit, and nothing is replayed after it.
The callable becomes the callee's function owner, positional arguments and
receiver become its locals, missing defaults are duplicated from the defaults
tuple, and an empty `**kwargs` becomes the pending index or an owning local.

| Arm | Admission |
| --- | --- |
| `py.Call.Exact`, `BoundExact`, `Init` | function or class version, exact positional shape, frame space, recursion budget |
| `py.Call.PyGeneral`, `BoundGeneral`, `py.CallKw.Plan`, `py.CallEx.Py` | function version and the site's `_PyBindPlan` |
| `py.Call.Generator`, `PlanGenerator`, `py.CallKw.Generator` | a generator function; no thread frame (Generators) |
| `py.Call.BuiltinO`, `DescriptorFast`, `Bound1` and the other native arms | a guarded native callable; no frame |
| `py.Call.Generic`, `py.CallKw.Generic`, `py.CallEx.Generic`; `py.Call.Observed` and the other observed arms | anything: the generic provider; monitored code |

Each guard of a specialized arm is a `cf.Check` and misses before any effect,
with the window intact. A miss is a tail call to the family's generic arm on
the same entry.

### Binding plans

A plan (`_PyBindPlan`, `Include/internal/pycore_feedback.h`) says how a site
fills a callee's frame: where each keyword goes, which positional and
keyword-only homes take defaults, and whether the call needs `*args`, a new or
pending `**kwargs`, or a generator. It follows from the code and the shape of
the site, which the function version guards (`_PyBindPlan_Init`,
`Python/specialize.c`). It caches destinations only; defaults and the function
stay with the function and each call reads them.

- `call_bind_core` (`Python/ceval_call.h`) runs every test and allocation
  before the first move. A decline changes nothing and the call takes the
  generic provider, which reports every error with its message. An allocation
  failure leaves the operands untouched.
- A keyword name matches a parameter by identity. A name that matches none
  goes to `**kwargs` only if it and every parameter name are interned;
  otherwise the site does not specialize. A plan holds at most three keywords.

### Pushing and starting the callee

The frame header is split by who knows each value:

- **Caller side:** guards (callee version, argument shape, arena room — PEP 523
  is watched via `interp->code_execs` rather than tested per call), arena push,
  `previous`, `f_funcobj`, `f_globals`, `depth`, operands, and caller links
  (`return_slot`, `return_pc`, `instr_ptr`). `Call.Exact`, `Call.BoundExact`
  and `Return.Empty` are emitted per site (not outlined).
- **Callee start (`py.Start` at word 0, entered via `exec->start`):** writes
  the code-invariant image (`f_executable`, `ir_words`, `instr_ptr`, small
  header flags, `f_locals`/`frame_obj`, constant image, free variables) through
  `frame.InitImage`, makes the frame current, and checks `depth` against
  `tstate->depth_soft` (one compare covering both recursion limits and pending
  eval-breaker events). `_PyFrame_Materialize` shares `frame.InitImage` for
  C entry and trace exits.
- **Operand moves.** `own.TakeRange` moves operand `first + k` of the window
  into callee local `k + d`. A temporary moves; a local is duplicated. Its C
  lowering is `_PyRop_TakeRange`. `frame.SelfPresent`, `SelfAbsent` and
  `ExactPositional` test the call word.
- **Bound methods.** `frame.PushBoundExact` duplicates the method's function
  and receiver. `own.ReleaseCallable` then closes the temporary method with
  `releases(nodrain)`: `obj.NoWeakrefs` guards that it has no weakrefs, and the
  callee counts both parts, so no finalizer runs.
- **Classes & dunder methods.** `py.Call.Init` allocates the instance into the
  temporary callable's home, enters `__init__` as an exact call, and returns
  through the static completion word `Completion.Call` (`IR_COMPLETE_HEAD`),
  which runs `py.Call.InitReturned` and re-enters the caller's compiled unit
  with no cleanup shim frame. `py.Add.PyMethod` and `py.Binary.PyMethod` use
  the same completion mechanism (`py.Binary.Returned`).
- **Virtual inlined frames (traces).** In traces, exact inlined calls keep
  their callee frames virtual (`Python/trace_vframe.c`, driven by `virtual(...)`
  derivations in `lib/layouts.rop` and `calls.rop`). Virtual frames materialize
  outermost first through `_PyFrame_Materialize` only before a declared escape
  (`PYTHON`, `FRAME`, `DRAINS`) or at an exit, with hoisted depth and arena
  room guards so exits never allocate or raise. A virtual return pops the level
  without a frame or retirement row.

### Return slots and continuations

`return_slot` is the home of the caller that receives the result.
`return_pc` is the real word (or `IR_COMPLETE_HEAD` for completing calls) the
caller continues at. Keeping `return_pc` as a word pointer rather than a live
JIT code address (`resume`, deferred by decision) ensures waiting frames never
pin compiled units. Both are written when the call enters; `instr_ptr` stays at
the call word. A monitoring change rewrites a waiting caller's `return_pc` to
the switch word, and a finalizer can change the caller's tracing, so the head
is read after anything that can run one.

| Arm | Selected for | Order |
| --- | --- | --- |
| `py.Return.Ordinary` | thread frame, live scratch or non-`CO_OPTIMIZED` locals namespace | take the result, `frame.Depart`, `own.RetireFrame`, drain finalizers, `frame.Deliver` |
| `py.Return.Empty` | optimized thread frame, vacant scratch | `frame.Unobserved` tests `cold`; `own.RetireFixed` uses `py.Return`'s `nlocals`/`nconst` immediates to close locals/discard, zero constants, close function, and pop; `frame.Deliver`; drain if pending, then re-read `return_pc` |
| `py.Return.Generator`, `GeneratorEmpty` | generator frame | depart, then routine `gen_return` (Generators) |
| `py.Return.External`, `Observed` | entry frame; monitored code | the result leaves the activation; PY_RETURN first, then as above |

`frame.Deliver` stores the result in the caller's `return_slot`, closes the
displaced owner with `own.Close` (which drains where a count reaches zero),
and then reads `return_pc`. The result stays owned in C across the
retirement, so a finalizer sees a consistent caller.

### Home borrows cross calls

No call is anchored. An arm reads its operands in place across a call with no
duplicate and no close around it. A borrow of a home survives `runs_python`,
`polls` and releases; it ends only at `switches_frame`, which leaves the frame
(`HOME_KILLS`, `Tools/cases_generator/rop_verify.py`). This is sound because
Python reaches a waiting frame's homes only through `f_locals`, whose writes
park the old owner (below). A call that reads `x` while the callee rebinds `x`
through a proxy keeps its original `x`. A failed call retires its operands
where they stand (`own.RetireFailedArgs`).

### Generic-site call feedback

`py.Call.Generic` and `py.CallKw.Generic` record their target in
`_PyFbCall.seen` (`pycore_feedback.h`): `last` is the callable's word,
compared and never dereferenced; `key` is none, a function version, any other
callable, or `_PyFbCallKey_MEGA` after a second target; `count` saturates. A
change of target goes out of line (`_PyRop_RecordCallTargetChange`), where the
key is derived; two closures of one code are one target. The entry holds no
reference, so a freed callable's address can recur: the entry is a hint, and a
consumer guards at its site. A respecialization keeps `seen`.

## Cells

A cell is an object whose `ref` is empty or an owner. `py.CellMake.Wrap`
moves a cell variable's binding into a new cell. A free variable's home holds
the closure's cell, copied at frame creation (`_PyFrame_CopyFreeVars`). A
generator makes its cells in its creation prologue. The protocol is upstream's
(`pycore_cell.h`): a read counts the contents without a lock when no store
raced and takes the cell's critical section otherwise; a store takes the
section and publishes with a release store. The leaves are `obj.CellGet`,
`CellSwap` and `CellEmpty`. An empty cell raises through `frame.UnboundCell`.

## Generators

### Creation

A call of a generator, coroutine or async generator function makes the object
with no thread frame. `_PyGen_NewCall` (`Objects/genobject.c`) allocates it
with the frame embedded in `gi_iframe`, zeroes the homes, copies the free
variables, sets `FRAME_CREATED`, and points `instr_ptr` at the first
traceable word and `return_slot` at the discard slot. A coroutine's origin is
computed before the allocation, so its failure leaves nothing to unwind.

The caller then moves the function and operands into `gi_iframe.base` before
anything can fail, run code or collect (`py.Call.Generator`, `PlanGenerator`,
`py.CallKw.Generator`, or the generic binder). The prologue
(`_PyEval_gen_prologue_run`) makes a cell for each cell variable and, for a
generator expression, opens the iterator of its outermost iterable, so
`iter()` runs at creation as the language requires. If binding or prologue
fails, `_PyGen_DiscardCall` frees the object, which still owns the operands.
Once a `gi_plain` generator has returned and nothing refers to it,
`_PyGen_TryCloseClearedNoReentry` frees it without a finalizer.

### Resume, suspension and completion

States: `FRAME_CREATED`, `FRAME_SUSPENDED`, `FRAME_SUSPENDED_YIELD_FROM`
(the free-threaded build adds `..._LOCKED`), `FRAME_EXECUTING`,
`FRAME_CLEARED`. A consumer claims a generator (created or suspended, to
executing) before it links the generator's frame.

| Step | What happens |
| --- | --- |
| Enter | `py.Send.Gen` and `py.ForIter.Gen` guard the receiver (default eval frame, exact generator or coroutine, claimable; a created one only given None). `frame.EnterGenerator` or `EnterForGenerator` claims it, links its frame under the consumer's and hangs its exception state off `tstate->exc_info`. The value sent in goes to the generator's `return_slot`. The word enters with `frame.Enter %c resume P complete C` (resume point, completion arm) |
| Yield | `py.Yield.Ordinary` takes the value and exits through `ROP_SUSPEND`: the generator stores its resume home in `return_slot`, gives back its exception state and recursion unit, unlinks and release-stores its state. The value goes to the consumer's `return_slot`; the consumer continues at its `return_pc` |
| Return | `py.Return.Generator` departs, then routine `gen_return` (`Python/ceval_routines.h`) stores `FRAME_CLEARED`, restores the exception state, clears the homes and drains finalizers with the consumer current. An interpreter-owned consumer takes the value as its return value. Any other consumer runs the completion arm of its own word (`py.Send.Complete`, `py.ForIter.Complete`) in its own frame, which reports branch, raise or redirect. If a finalizer moved the consumer's `instr_ptr` or control generation, the result is a redirect |
| Throw, close | upstream's protocol (`gen_close`, `_gen_throw`). `gi_yieldfrom` and `cr_await` read the delegated receiver from the frame (`_PyIR_DelegatedReceiverHome`) |

`SEND` carries a `SendWindow` (receiver, cursor, value); `FOR_ITER` carries
an `IterPair` (receiver, cursor). Each consuming word declares its edges. A
yield keeps the receiver and cursor and defines the yielded value in the
value home; the sent value moved into the child. A completion spends the
whole window and defines `completed`. `ForIter.Exhausted` spends the pair.

A receiver that is not a claimable generator is stepped by `frame.SendStep`
or `obj.SendVirtual` (`py.Send.Generic`, `Virtual`, `AsyncGen`).
`py.Awaitable.Await` hands an exact coroutine that is not already delegating
to `dst` as its own awaitable (`obj.AwaitableTransfers`).
`py.CleanupThrow.Generic` ends a delegation that was thrown into: a
StopIteration's value becomes `completed` and the word jumps to `done`; any
other exception is restored and the operands stay for the unwinder.

### Delegation chains

`yield from` and `await` compile to a loop of four words: a `Send`, a
`YieldFrom.Delegated` word (the `chain(resume)` word), a one-word `Resume` and
a `Jump.Direct` back to the `Send`. The assembler checks the shape
(`check_delegation_loops`, `Python/ir_assemble.c`) and refuses code without
it. The shape lets one transfer move a whole chain:

- **Suspend** (`_PyRop_SuspendChain`). A leaf yields to a consumer waiting at
  a `chain(resume)` word. Instead of running that word, the walk suspends the
  consumer too, in `FRAME_SUSPENDED_YIELD_FROM`, and goes up. The value goes
  to the last consumer.
- **Enter** (`_PyRop_EnterChain`). `Send.Gen` enters a receiver that resumes
  at another `Send`. For each level the walk does what the level's start,
  `Resume`, jump and `Send` would: recursion debit, `instr_ptr` at the `Send`,
  `return_pc` after it, claim and link of the next receiver. It returns the
  deepest frame.

Each level still pays for its claim, links and recursion debit; the chain
saves word dispatch and home traffic. A walk stops at a frame that is not a
generator's, observed code, stale instrumentation, a pending event, an
unclaimable receiver, a `Send` of another arm, debug `lltrace` and an enabled
DTrace probe. The free-threaded build moves one level per word. Observed
code takes the word-by-word route (observer contract).

## Deferred empty kwargs

A callee whose `**kwargs` stays empty and unobserved does not allocate the
dict. When the code qualifies (`_PyIR_CODE_VIRTUAL_KWARGS`), the plan flag
`_Py_CALL_BIND_VIRTUAL_KWARGS` leaves the home NULL and sets `pending_kwargs`
to its index; it is not an unbound local. The compiler inserts
`py.MaterializeKwargs.Pending` before the first read, including reads that
register folding would absorb (`_PyRegCfg_PrepareKwargs`). Frame-object
publication materializes the binding first (`_PyFrame_MaterializeKwargs`), so
locals and the debugger see a dict. Allocation failure follows the allocation
rule in [register IR](register-ir.md#allocation-and-its-failure).

## Frame locals

Writes through `frame.f_locals` come from C code, so their target frame is
waiting on a call, suspended or finished. `frame_write_home`
(`Objects/frameobject.c`) is the one writer of a fast local; every
`FrameLocalsProxy` store reaches it (`[]=`, `update`, `|=`, `setdefault`,
`exec` into `f_locals`). A cell or free variable changes the cell's contents
instead.

| Frame state | A write to a home |
| --- | --- |
| waiting on a call (thread-owned, or an executing generator) | stores the new value, parks the old owner in the frame object's array, sets `disturbed` and the eval-breaker bit `_PY_FRAME_PARKED_BIT` |
| suspended, not started or finished | stores the new value and closes the old owner at once; no `disturbed` |

- Parked owners are a private array (`_PyFrameParked`, `pycore_frame.h`), not
  a Python object: `gc.get_referents(frame)` does not show it, and
  `tp_traverse` visits each owner. The array changes under the frame object's
  critical section. A write that cannot grow it raises MemoryError and
  changes nothing.
- The frame closes its parked owners at its next poll (`_Py_HandlePending`
  calls `_PyFrame_ClosePolledParked` between two words, before the finalizer
  drain) or when it retires, after its own homes (`_PyFrame_ClearExceptCode`,
  `tp_clear`, dealloc). A frame with a frame object never takes the unobserved
  retire, so the normal path pays nothing.
- The old owner cannot be closed at once, or earlier by a bound: a loop over
  `g(x)` where `g` rebinds `x` borrows the value that the previous write
  installed. The in-flight operation keeps the operand it read; the next read
  sees the new value.
- `disturbed` is a byte of its own, set with a release store after the park.
  `_PyFrame_TakeDisturbed` reads it relaxed and clears it with an exchange only
  if set. The interpreter never reads it. Compiled code that keeps homes in
  registers tests it after each call that can run Python and clears it when it
  rereads the homes.
- The `f_lineno` setter does not use `frame_write_home` and does not set
  `disturbed`; [debugger frame transfers](debugger-frame-transfers.md) owns it.

## Refused caller jumps

The `f_lineno` setter (`Objects/frameobject.c`) refuses a running frame that
is not the innermost observed frame of the calling thread. It raises
`ValueError` "can't jump during a call". A frame with a call in flight has a
callee that is running or has not yet returned to it, and a frame that runs on
another thread is the same case. The refusal comes before the setter resolves
the frame's switch word. The setter also refuses a suspended frame. It still
jumps the observed frame with callers above it.

A waiting caller's continuation changes only through the monitoring walk,
which rewrites its `return_pc` to the switch word. A generic arm has no
pending-redirect state, post-call redirect check or redirect exit. A callback
may still redirect the frame that it observes (`_PyIR_REDIRECT`).

## Finalizer queue and drain points

Python never runs inside a release. A deallocation is C only: decrement,
cascade, free. What would run Python goes to the current thread's queue
(`pycore_finalizer_queue.h`, `Python/finalizer_queue.c`):

| Entry | Pushed by | Runs |
| --- | --- | --- |
| finalize(object) | `PyObject_CallFinalizerFromDealloc` via `_PyFinalizerQueue_PushDying` (the object is resurrected, count held by the entry); the collector | `tp_finalize`, at most once per GC object |
| callback(ref, fn) | `PyObject_ClearWeakRefs`; the collector | `fn(ref)` |
| call(fn, a, b) | `_PyFinalizerQueue_PushCall`: memoryview buffer release, `_tkinter`, legacy `tp_del`, deferred unraisable reports (`_PyErr_FormatUnraisableDeferred`, from deallocators and watcher callbacks) | `fn(a, b)` |

With no thread state, an entry runs where it is made. Entries run in FIFO
order, and an object's finalize entry precedes its callbacks. A drain runs
until the queue is empty, saves and restores the thread's pending exception,
and sends an exception from an entry to the unraisable hook. A drain point
inside a running entry runs only what that entry queued.

| Drain point | Where |
| --- | --- |
| zero path of a close | `_PyValue_XCloseDraining`, `_PyObject_DecRefDraining`: the retire lists of `frame.Publish`, `frame.Deliver`, `own.Close`, and `close_dispatch` (the tail closes an arm parked) |
| after a `runs_python` leaf | `ROP_LEAF_DRAIN`, where the leaf returns |
| frame retirement | `Return.Ordinary` and `Return.Empty`; `gen_return`; the error unwinder (`_PyEval_ProcessError`) at the raise, after a handler's entry clears values, and after the scratch and the frame clear |
| poll | a push sets `_PY_FINALIZERS_PENDING_BIT`; `_Py_HandlePending` drains after the parked-owner close |
| explicit | `gc.collect()`, interpreter finalization, and `PyThreadState_Clear`, which drains after each clear that releases user objects, in upstream's order |
| collector | `finalize_garbage` and the weakref pass drain in the pass, before the resurrection check |

A release that may drain is a reentry for the verifier: its kills apply after
it, so an arm reads what it needs before it releases. A release that drains
nothing says `releases(nodrain)` and names why (see [jit.md](jit.md)). A close
that reaches zero deallocates in C first and drains after. `frame.Publish`
writes the new homes, then closes its retired owners in order, so a finalizer
sees a coherent frame.

- **No room in the array.** A push from a release never runs its entry. An
  entry that the array cannot hold goes to a spill that links through the
  object itself and needs no memory: a dying GC object through its GC header
  (GIL build), a cleared weak reference through `wr_next`. Any other entry goes
  to a reserve of 64 entries, allocated with the thread state. A drain runs the
  array, then the reserve and the spill, which is not FIFO between them.
- **Lost entries.** If the array, spill and reserve are all full, the entry is
  lost: it keeps its references and never runs, and the next drain reports the
  count as an unraisable MemoryError.
- Freeing a thread's queue hands its waiting entries to the freeing thread's
  queue or to the interpreter as a pending call.

## Boundary of the tracing JIT

The tracing JIT ([jit.md](jit.md)) keeps homes in machine registers and exits
into the frames described here. After a call that can drain or run Python, a
trace tests `_PY_FINALIZERS_PENDING_BIT` and exits if it is set; the exit
drains. After a call that can run Python it also tests `disturbed` of every
frame on the stack. An exit writes the dirty homes, takes every frame's
`disturbed` bit and continues the word in the interpreter
(`Python/trace_exit.c`).

## Known gaps

- The free-threaded build does not compile (`pycore_pyvalue.h` refuses
  `Py_GIL_DISABLED`). Its cell protocol, `disturbed` atomics, parked-array
  locking, per-thread finalizer queues and one-level chain walks are written
  but unexercised. `call_bind_core` and `_PyRop_PlanFits` always decline there.
- A callee that rewrites a caller's local in a loop grows the caller's parked
  set until the caller polls or retires.
- A finalizer entry can be lost under memory exhaustion.
- Chain walks pay per level. A suspended frame cannot take a debugger jump.

Next steps that touch this contract:

1. Recordings that survive a return. Return aborts are the largest abort
   cause (298 in the census).
2. Calls inlined in traces.
3. Backlog #802: the ten rows with more than six arguments. It is blocked by
   `own.RetireSources`, the recorder at `CallEx.Py` and the `^Prepared` edge of
   `CallEx.NonPy`. Smaller: hoist or machine-lower `call.CalleeBound`.
