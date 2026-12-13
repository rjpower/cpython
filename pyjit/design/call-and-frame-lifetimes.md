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
is a fixed 64-byte header followed inline by its homes (`PyValue slots[]`) in a
single-ended `[header | slots[]]` layout (`static_assert(offsetof(_PyInterpreterFrame, slots) == 64)` on 64-bit GIL builds). Every home holds a canonical
`PyValue` or NULL; NULL is the only mark of an empty home.

| State | Fields |
| --- | --- |
| Lifetime | `f_funcobj` (owner, or borrowed when `_PyFRAME_F_BORROWED_FUNC` is set; NULL on sentinel/trampoline frames); `f_executable` (code: borrowed from `f_funcobj` in thread frames unless `_PyFRAME_F_OWNS_CODE` is set, owned in generator/frame-object/entry frames) |
| Storage | `previous`, `owner`, `depth` (`int32_t`, Python frames up to this one; compared with `tstate->depth_soft` at `py.Start`), inline `slots[]` |
| Execution | `instr_ptr`, `ir_words`, `return_pc`, `return_slot` (`uint16_t`) |
| Derived & cold state | `f_globals` and `f_builtins` are read through `f_funcobj`; `f_locals` (for non-optimized frames) lives on `frame_obj` (`PyFrameObject *`, owner or NULL) with `_PyFRAME_F_COLD` set |
| Packed flags (`uint8_t flags`) | `_PyFRAME_F_COLD` (bit 0: rare retirement — `frame_obj` or `owns_code`, tested alone on plain return), `_PyFRAME_F_OWNS_CODE` (bit 1: thread frame owns `f_executable`, set by `func_set_code`), `_PyFRAME_F_PENDING_KWARGS` (bit 2: virtual empty `**kwargs` at `_PyFrame_PendingKwargsSlot(f)`), `_PyFRAME_F_DISTURBED` (bit 3: atomic flag set on `f_locals` write to a waiting frame), `_PyFRAME_F_LLTRACE` / `_PyFRAME_F_LLTRACE_FULL` (bits 4–5, `Py_DEBUG`), `_PyFRAME_F_BORROWED_FUNC` (bit 6: thread frame borrows `f_funcobj`) |

`owner` identifies where the contiguous `[header | slots[]]` record lives:
`FRAME_OWNED_BY_THREAD` (0, thread chunk), `FRAME_OWNED_BY_GENERATOR` (1,
embedded `gi_iframe`), `FRAME_OWNED_BY_FRAME_OBJECT` (2, `_f_frame_data` of an
escaped `PyFrameObject`), or `FRAME_OWNED_BY_INTERPRETER` (3, entry/trampoline).
If a thread frame retires while its `frame_obj` is still referenced,
`take_ownership` (`Python/frame.c`) moves its header and slots into the object.

**Borrowed function escape-promotion invariant.** A hot thread frame may set
`_PyFRAME_F_BORROWED_FUNC` to borrow `f_funcobj` without an incref/decref pair
(`_PyFrame_Traverse` skips `f_funcobj` while set; retirement clears it without
`Py_DECREF`). Whenever a frame escapes or a caller's local holding the function
may be overwritten (`_PyFrame_MakeAndSetFrameObject`, `_PyFrame_SetCold`,
`_PyFrame_SetOwnsCode`, `f_locals` writes, or transfers to
generators/tracebacks/debuggers), `_PyFrame_PromoteBorrowedFunc` /
`_PyFrame_PromoteBorrowedAbove` promotes every borrowed thread frame from the
top through the target by taking `Py_INCREF(f_funcobj)` and clearing
`_PyFRAME_F_BORROWED_FUNC`. Non-thread frames never set it.

`slots[]` holds `co_nlocalsplus` locals, cells and free variables, then
constant homes, the discard slot, and `co_stacksize` temporaries; owner
occupancy, not future-read liveness, governs slot reuse and clearing.

### Single-ended thread chunks

Thread frames grow **upward** in `_PyStackChunk` (`Include/cpython/pystate.h`,
`pycore_interpframe.h`) as contiguous `[header | slots[]]` records from
`&chunk->data[0]` to `tstate->datastack_top`, bounded by `datastack_limit`. A
push fits when `(nslots + FRAME_SPECIALS_SIZE) * sizeof(PyObject *) <
datastack_limit - datastack_top`; otherwise `_PyThreadState_PushFrame` allocates
a new chunk. Because popped headers may leave non-zero words where the next
frame's `slots[]` land, `_PyThreadState_PushFrameUncheckedFrom` advances
`datastack_top` and zeroes `slots[first..nslots-1]` inline
(`_PyFrame_ZeroSlotsFrom`, 16-byte vector stores) with no initialized frontier;
the caller writes `slots[0..first)` before any error, GC or exit. A departing
frame stays reserved through every close after unlinking and leaves all
`slots[]` NULL before `_PyThreadState_PopFrame` restores `datastack_top` (or
calls `_PyThreadState_PopChunk` when emptying a non-root chunk).

## Calls

The caller owns its call window until the callee frame is committed. Operands
move into the callee's first locals once at commit; nothing is replayed after.
The callable becomes `f_funcobj`, positionals and receiver become locals,
missing defaults are duplicated from the defaults tuple, and an empty
`**kwargs` becomes `_PyFRAME_F_PENDING_KWARGS` or an owning local.

| Arm | Admission |
| --- | --- |
| `py.Call.Exact`, `BoundExact`, `Init` | function or class version, exact positional shape, frame space, recursion budget |
| `py.Call.PyGeneral`, `BoundGeneral`, `py.CallKw.Plan`, `py.CallEx.Py` | function version and the site's `_PyBindPlan` |
| `py.Call.Generator`, `PlanGenerator`, `py.CallKw.Generator` | generator function; no thread frame (Generators) |
| `py.Call.BuiltinO`, `DescriptorFast`, `Bound1` and native arms | guarded native callable; no frame |
| `py.Call.Generic`, `CallKw.Generic`, `CallEx.Generic`, `*.Observed` | generic provider; monitored code |

Every guard of a specialized arm is a `cf.Check` that misses before any effect,
with the window intact, tail-calling the family's generic arm on the same entry.

### Binding plans

A `_PyBindPlan` (`Include/internal/pycore_feedback.h`, `_PyBindPlan_Init` in
`Python/specialize.c`) caches destinations only (keyword positions, default
ranges, `*args`, virtual/real `**kwargs`, generator flag); defaults stay on the
function. `call_bind_core` (`Python/ceval_call.h`) runs all checks and
allocations before the first move; a decline falls back to the generic provider
with operands untouched. Keywords match by identity (at most three keywords per
plan; extra names route to `**kwargs` only when every parameter and keyword name
is interned).

### Pushing and starting the callee

Header initialization splits by who knows each value:

- **Caller side:** guards (callee version, argument shape, chunk space — PEP
  523 is watched via `interp->code_execs`), frame push, `previous`, `f_funcobj`
  (owned or `_PyFRAME_F_BORROWED_FUNC`), `depth`, operands, and caller links
  (`return_slot`, `return_pc`, `instr_ptr`). `Call.Exact`, `Call.BoundExact`
  and `Return.Empty` are emitted per site.
- **Callee start (`py.Start` at word 0, via `exec->start`):** writes
  code-invariant state (`return_pc`, `return_slot`, constant image, free
  variables) through `frame.InitImage`, makes the frame current, and compares
  `depth` with `tstate->depth_soft` (one compare covering both recursion limits
  and pending eval-breaker events). `_PyFrame_Materialize` shares
  `frame.InitImage` for C entry and trace exits.
- **Operand moves.** `own.TakeRange` (`_PyRop_TakeRange`) moves temporaries and
  duplicates locals into callee `slots[]`. For bound methods,
  `frame.PushBoundExact` duplicates function and receiver, then
  `own.ReleaseCallable` closes the temporary method with `releases(nodrain)`
  under `obj.NoWeakrefs`.
- **Classes & dunders.** `py.Call.Init` allocates the instance into the
  temporary callable's home, enters `__init__` as an exact call, and returns
  through the static completion word `Completion.Call` (`IR_COMPLETE_HEAD`),
  which runs `py.Call.InitReturned` and re-enters compiled code with no shim
  frame. `py.Add.PyMethod` and `py.Binary.PyMethod` share this mechanism
  (`py.Binary.Returned`).
- **Virtual inlined frames (traces).** Traces keep exact inlined callees
  virtual (`Python/jit/trace/passes/vframe.c`), materializing outermost first through
  `_PyFrame_Materialize` only before a declared escape (`PYTHON`, `FRAME`,
  `DRAINS`) or at an exit, with hoisted depth and chunk-space guards so exits
  never allocate or raise.

### Return slots and continuations

`return_slot` names the caller home that receives the result; `return_pc` is
the word pointer (or `IR_COMPLETE_HEAD`) where the caller resumes. Keeping
`return_pc` as a word pointer rather than a JIT code address ensures waiting
frames never pin compiled units. Both are written on call entry while
`instr_ptr` stays at the call word. Monitoring can rewrite a waiting caller's
`return_pc` to `_PyEval_SwitchWord`, and a finalizer can change tracing, so
`return_pc` is read only after any release/drain.

| Arm | Selected for | Order |
| --- | --- | --- |
| `py.Return.Ordinary` | thread frame, live scratch or non-`CO_OPTIMIZED` locals | take result, `frame.Depart`, `own.RetireFrame`, drain finalizers, `frame.Deliver` |
| `py.Return.Empty` | optimized thread frame, vacant scratch | `frame.Unobserved` tests `_PyFRAME_F_COLD`; `own.RetireFixed` closes locals/discard, zeroes constants, clears/closes `f_funcobj`, pops; `frame.Deliver`; drain if pending, then re-read `return_pc` |
| `py.Return.Generator`, `GeneratorEmpty` | generator frame | depart, then `gen_return` |
| `py.Return.External`, `Observed` | entry frame; monitored code | result leaves activation; `PY_RETURN` first, then as above |

`frame.Deliver` writes the caller's `return_slot`, closes the displaced owner
(`own.Close`, draining on zero), and then reads `return_pc`. The result stays
owned in C across retirement so a finalizer sees a consistent caller.

### Home borrows and call feedback

Arms read operands in place across calls without duplicating or closing around
them: a home borrow survives `runs_python`, `polls` and releases, ending only
at `switches_frame` (`HOME_KILLS`, `Tools/cases_generator/rop_verify.py`). This
is sound because `f_locals` writes to waiting frames park old owners; failed
calls retire operands in place (`own.RetireFailedArgs`).

`py.Call.Generic` and `py.CallKw.Generic` record targets in `_PyFbCall.seen`
(`last` un-dereferenced word, `key` = none / function version / other callable /
`_PyFbCallKey_MEGA`, saturating `count`; target changes go out of line to
`_PyRop_RecordCallTargetChange`). Because `seen` owns no reference, consumers
always guard at the site.

## Cells and generators

A cell's `ob_ref` holds NULL or an owning `PyValue` (`py.CellMake.Wrap`,
`_PyFrame_CopyFreeVars`, `obj.CellGet`/`CellSwap`/`CellEmpty`, `frame.UnboundCell`).

### Generator creation, resume and chains

Calling a generator, coroutine or async generator allocates no thread frame.
`_PyGen_NewCall` (`Objects/genobject.c`) embeds the 64-byte header + inline
`slots[]` in `gi_iframe`, zeroes `slots[]`, copies freevars, sets
`FRAME_CREATED`, and sets `instr_ptr` to the first traceable word and
`return_slot` to the discard slot (computing coroutine origin before
allocation). The caller moves owned `f_funcobj` and operands into
`gi_iframe.slots`, then `_PyEval_gen_prologue_run` creates cells and opens any
outermost genexp iterator; failures free the object via `_PyGen_DiscardCall`.
When a `gi_plain` generator returns with no remaining references,
`_PyGen_TryCloseClearedNoReentry` frees it without a finalizer.

States: `FRAME_CREATED`, `FRAME_SUSPENDED`, `FRAME_SUSPENDED_YIELD_FROM`
(`..._LOCKED` on free-threaded), `FRAME_EXECUTING`, `FRAME_CLEARED`. A consumer
claims a created/suspended generator to `FRAME_EXECUTING` before linking its
frame:

| Step | What happens |
| --- | --- |
| Enter | `py.Send.Gen` / `py.ForIter.Gen` guard default eval frame, exact generator/coroutine, and claimable state (created accepts only `None`). `frame.EnterGenerator` / `EnterForGenerator` claims it, links its frame, chains `gi_exc_state` onto `tstate->exc_info`, writes the sent value into `return_slot`, and enters via `frame.Enter %c resume P complete C` |
| Yield | `py.Yield.Ordinary` exits via `ROP_SUSPEND`: saves resume home in `return_slot`, restores `exc_info` and recursion unit, unlinks and release-stores state, delivers yielded value to consumer's `return_slot`, and resumes consumer at `return_pc` |
| Return | `py.Return.Generator` departs; `gen_return` (`Python/ceval_routines.h`) sets `FRAME_CLEARED`, restores `exc_info`, clears `slots[]`, and drains finalizers with the consumer current. Interpreter-owned consumers return the value; Python consumers run `py.Send.Complete` / `py.ForIter.Complete` (redirecting if a finalizer moved the consumer) |
| Throw, close | Upstream `gen_close` / `_gen_throw`; `gi_yieldfrom` / `cr_await` read `_PyIR_DelegatedReceiverHome` |

`SEND` carries a `SendWindow` (receiver, cursor, value) and `FOR_ITER` an
`IterPair` (receiver, cursor); yield keeps receiver/cursor while completion
spends the window. Non-claimable receivers use `frame.SendStep` /
`obj.SendVirtual`. `yield from` and `await` lower to a verified four-word loop
(`Send`, `YieldFrom.Delegated` [`chain(resume)`], `Resume`, `Jump.Direct`,
checked by `check_delegation_loops` in `Python/ir_assemble.c`) so
`_PyRop_SuspendChain` and `_PyRop_EnterChain` move whole chains in one transfer,
stopping at non-generators, observed code, stale instrumentation, pending
events, unclaimable receivers, `lltrace`, or DTrace probes.

## Deferred empty kwargs

When code qualifies (`_PyIR_CODE_VIRTUAL_KWARGS`), `_Py_CALL_BIND_VIRTUAL_KWARGS`
leaves the `**kwargs` home NULL and sets `_PyFRAME_F_PENDING_KWARGS` (its slot
index is computed from `co_argcount`, `co_kwonlyargcount` and `CO_VARARGS` by
`_PyFrame_PendingKwargsSlot(f)`). The compiler inserts
`py.MaterializeKwargs.Pending` before the first read (`_PyRegCfg_PrepareKwargs`),
and `_PyFrame_MakeAndSetFrameObject` materializes it via
`_PyFrame_MaterializeKwargs` before exposing a frame object.

## Frame locals

`frame_write_home` (`Objects/frameobject.c`) is the single writer for fast
locals through `FrameLocalsProxy` (`[]=`, `update`, `|=`, `setdefault`, `exec`
into `f_locals`); cells/freevars update the cell instead. Writing to a frame
promotes any `_PyFRAME_F_BORROWED_FUNC` frames above it
(`_PyFrame_PromoteBorrowedAbove`) so rebinding a caller's local cannot drop a
descendant's borrowed function.

| Frame state | A write to a home |
| --- | --- |
| waiting on a call (thread-owned or executing generator) | stores new value, parks old owner in `frame_obj->f_parked`, atomically sets `_PyFRAME_F_DISTURBED` and `_PY_FRAME_PARKED_BIT` |
| suspended, not started or finished | stores new value and closes old owner immediately; no `_PyFRAME_F_DISTURBED` |

- `f_parked` (`_PyFrameParked`, `pycore_frame.h`) is a private array visited by
  `tp_traverse` (hidden from `gc.get_referents`), grown under the frame
  object's critical section; OOM raises `MemoryError` without mutating state.
- Parked owners close at the frame's next poll (`_Py_HandlePending` →
  `_PyFrame_ClosePolledParked`, before finalizer drain) or on retirement after
  the frame's own homes. Frames with a `frame_obj` have `_PyFRAME_F_COLD` set,
  so fast retirement pays nothing.
- `_PyFrame_TakeDisturbed` reads `_PyFRAME_F_DISTURBED` relaxed and clears it
  atomically when set. Compiled code keeping homes in registers tests it after
  any Python-capable call and reloads homes when set.
- `f_lineno` does not use `frame_write_home` or set `_PyFRAME_F_DISTURBED`; see
  [debugger frame transfers](debugger-frame-transfers.md).

## Refused caller jumps

The `f_lineno` setter (`Objects/frameobject.c`) refuses any running frame that
is not the innermost observed frame of the calling thread (raising `ValueError`
"can't jump during a call") before resolving its switch word, and refuses
suspended frames. A waiting caller's `return_pc` changes only via the
monitoring walk (`_PyEval_RedirectFrames`).

## Finalizer queue and drain points

Python never runs inside a release: deallocation is C-only (decrement, cascade,
free). Python callbacks queue on the current thread (`pycore_finalizer_queue.h`,
`Python/finalizer_queue.c`):

| Entry | Pushed by | Runs |
| --- | --- | --- |
| `finalize(obj)` | `PyObject_CallFinalizerFromDealloc` via `_PyFinalizerQueue_PushDying` (resurrected while queued); GC | `tp_finalize`, at most once per GC object |
| `callback(ref, fn)` | `PyObject_ClearWeakRefs`; GC | `fn(ref)` |
| `call(fn, a, b)` | `_PyFinalizerQueue_PushCall` (memoryview release, `_tkinter`, legacy `tp_del`, `_PyErr_FormatUnraisableDeferred`) | `fn(a, b)` |

Without a thread state, entries run inline. Entries run FIFO (an object's
`tp_finalize` precedes its weakref callbacks), saving/restoring the active
exception and routing callback errors to the unraisable hook. A nested drain
runs only what the running entry queued.

| Drain point | Where |
| --- | --- |
| Zero path of a close | `_PyValue_XCloseDraining`, `_PyObject_DecRefDraining` (`frame.Publish`, `frame.Deliver`, `own.Close`, `close_dispatch`) |
| After `runs_python` leaf | `ROP_LEAF_DRAIN` at leaf return |
| Frame retirement / unwind | `Return.Ordinary`, `Return.Empty`, `gen_return`, `_PyEval_ProcessError` |
| Poll | push sets `_PY_FINALIZERS_PENDING_BIT`; `_Py_HandlePending` drains after parked-owner close |
| Explicit / GC | `gc.collect()`, interpreter finalization, `PyThreadState_Clear`, and GC's `finalize_garbage`/weakref passes |

A draining release is a reentry for the verifier (`releases(nodrain)` marks
non-draining closes; see [jit.md](jit.md)). Under memory pressure, entries
overflow to zero-allocation intrusive spills (dying GC objects and cleared
weakrefs) or a 64-entry per-thread reserve; only if all three exhaust is an
entry lost and reported as an unraisable `MemoryError` at the next drain.
Freeing a thread's queue transfers waiting entries to the freeing thread or to
interpreter pending calls.

## Boundary of the tracing JIT

Traces ([jit.md](jit.md)) keep homes in registers and exit into these frames.
After any draining or Python-capable call, a trace tests
`_PY_FINALIZERS_PENDING_BIT` and exits to drain if set; after a Python-capable
call it also tests `_PyFRAME_F_DISTURBED` on every live frame. An exit flushes
dirty homes, takes `_PyFRAME_F_DISTURBED` and resumes in the interpreter
(`Python/jit/trace/exit.c`).

## Known gaps

- Free-threaded builds do not compile (`pycore_pyvalue.h` rejects
  `Py_GIL_DISABLED`); free-threaded atomics/locking paths are unexercised.
- A callee rewriting a caller's local in a loop grows `f_parked` until the
  caller polls or retires.
- Finalizer entries can be lost under total memory exhaustion.
- Delegation chain walks pay per level; suspended frames cannot take debugger
  jumps.
