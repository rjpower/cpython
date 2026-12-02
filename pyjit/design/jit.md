# PyJIT runtime and JIT design

This page describes the runtime's design: its value and frame model, the
DSL that states every operation once, the IR that the interpreter and
both JITs share, the tiers, and the tracing JIT.  Section 8 lists the
work that remains, in order.  Evidence and prior art are in the
appendices.

Statements about V8, LuaJIT and PyPy come from memory of their designs,
not from their source; they are marked *(memory)* where a detail
matters.

## 0. Summary

- **One statement of semantics.**  Register families written in a parsed
  DSL (`.rop`) define every operation.  From them the generator prints
  the interpreter's arms, the baseline JIT's stencils, the tracing JIT's
  templates, and a reference evaluator for tests.
- **The DSL is built on JIT-visible primitives**, as LuaJIT's IR and V8's
  simplified operators are:
  - object layouts with typed fields;
  - field loads and stores;
  - allocation with initialising stores;
  - bounded loops;
  - one speculation construct.

  Helpers are visible macros unless declared opaque externs.  So a type
  check, a slot load, a list step or a frame push is a handful of loads,
  stores and guards that every tier can optimize.
- **The runtime model keeps reentry rare and explicit.**
  - Python never runs inside a release: finalizers and weakref callbacks
    go to a per-thread queue that drains at defined points.
  - A write to a waiting frame's locals parks the old value rather than
    freeing it.
  - Debugger jumps of a frame with a call in flight are refused.
  - So only a call into Python is reentry.
- **Allocation failure is implicit.**  Every allocation carries a cold
  failure edge whose raise point the generator derives.  Arms declare
  only semantic exceptions.  Loads, stores, guards, inline arithmetic,
  compares and branches cannot raise.
- **Four tiers share one frame layout:**
  - a tail-calling interpreter;
  - an observing evaluator for monitored code and trace recording;
  - a copy-and-patch baseline JIT compiled from the arms;
  - a tracing JIT.

  Every word boundary is an interpreter state, so any tier can hand a
  frame to any other at a word.
- **Named levels.**  Every operation carries its dialect: `stack`
  bytecode is transport only; `py` instructions (`py.GetAttr.Shape`) are
  what every tier runs; the body dialects (`val`, `arith`, `obj`, `own`,
  `frame`, `fb`, `call`, `cf`) are what arm bodies are written in and
  what traces are made of; `trace` and `x64` belong to the tracing JIT.
  Each body op has a C lowering and a trace lowering, and the trace
  lowering is almost always the op itself.
- **The tracing JIT** records a hot loop as a path log in the observing
  evaluator.  It compiles the trace afterwards from the `py` words,
  their templates, per-word feedback and the log, to x86-64 through SSA over
  field operations.  Exits restore every frame's slots from snapshots.
  - Exact, bound-method, plan and `__init__` calls are inlined with real
    frames.
  - Recursion, over-deep calls and the other call sites become residual
    calls in a nested activation.
- **Next** (§8): visible arithmetic externs, the remaining refusals, more
  frame entries, a compiled side-trace transfer, and the helpers that
  wait for DSL constructs.

## 1. Principles

| Principle | Meaning |
|---|---|
| One statement of semantics | Each operation is written once, in a family.  Every tier derives from it, and no optimizer restates an operation's meaning by hand. |
| Declared contracts | Every arm, macro, extern and stub declares its effects, ownership, guards, facts, feedback and resume points.  The generator verifies the declarations and never infers them.  A fact derived from a declared layout and checked is a declaration. |
| Named levels | Every operation is named with its dialect (§4.1).  A name belongs to one level, so an instruction (`py.GetAttr`) is never confused with a body op (`obj.LoadField`). |
| Visible by default | A helper is a macro over primitives, visible to every tier, unless it is declared an opaque `extern` with a reviewed C body and contract (PyPy's rule *(memory)*). |
| Explicit ownership | Values are borrowed (`B`) or owned (`O`).  Every transfer, duplicate and release is written in the family and checked. |
| Observation is a mode | Monitored code runs in a second compiled evaluator.  The normal path never tests for monitoring. |
| Language behaviour is fixed; incidental behaviour is free | Python semantics and ownership must hold.  Finalizer timing within the language's rules, opcode-level tracing details and similar incidental behaviour may change when that simplifies the design. |
| Tight hot code | Hot arm bodies are short.  The interpreter's tail calls need GCC 15 or clang. |

## 2. Runtime model

### 2.1 Values

A value is an eight-byte `PyValue` word (`pyvalue.md`):

| Kind | Encoding | Counted |
|---|---|---|
| NULL | 0 | no |
| inline int | 51-bit integer, top bits `0xFFF8...`, scaled form `word << 13` | no |
| inline float | IEEE bits + 2^49; NaN is one of two immortal floats | no |
| tagged index | `0x0001` in the top bits | no |
| immortal object | pointer with bit 0 set | no |
| object | pointer, bits 1..0 = 00 | yes |

Inline numbers carry no reference count and need no allocation.  Integer
overflow leaves the inline range and is boxed, which is an allocation
(§2.4).  A computed NaN is one of two static immortal floats, by sign, so
it allocates nothing.

### 2.2 Frames and the uniform stack

- **One layout.**  A frame (`_PyInterpreterFrame`) holds a header, then
  its slots in this order: locals, cells, free variables, constant
  homes, temporaries.  This is the only frame layout.  The interpreter,
  the baseline copies and traces read and write the same slots, and
  `instr_ptr` and `return_pc` are the same fields in every tier.
- **The arena.**  Thread frames live in the thread's arena.  An exact
  call pushes the callee's frame above the caller's and moves the operands
  into the callee's first locals; a frame never shares its caller's
  slots.  A callee's slots are higher slots of the same arena, as
  LuaJIT's callee `BASE` sits above its caller's *(memory)*.
- **Frames are allocations.**  A frame is a `frame.Allocate`
  (§3.3), and the dominating `frame.Space` guard makes it infallible.
- **Generator frames** live in the generator object, not the arena.
- **Frame transitions are stated once**, in `.rop`, as macros with
  declared effects.  The generator expands them for the interpreter, the
  baseline and the trace templates.
  - **Enter.**  `frame.EnterLinks(%t, %f, %c, %slot, %next)`
    (`lib/thread.rop`) stores the caller's `return_slot` and `return_pc`
    and the thread's `current_frame`, and takes a unit of
    `recursion_remaining`.  `rop_expand.flatten` inserts it before every
    `frame.Enter`, with `%slot` the primitive `frame.Slot` of the
    destination home.  No arm can enter without it.
  - **Depart.**  `frame.Depart(%t, %f) -> DeadFrame` makes the caller the
    thread's frame, returns the budget unit and yields the frame as a
    `DeadFrame`, through the primitive `frame.Departed`.  The `DeadFrame`
    is the token that retirement or a generator return spends (§6.6).
  - **Only these macros store frame links.**  `rop_check` refuses a store
    of `return_slot`, `return_pc`, `current_frame` or the budget anywhere
    else.  The C bindings of the transfers (`ROP_ENTER`, `ROP_RETURN`) are
    control only: which frame runs, which word.  A callee's
    `RecursionError` is raised by the start of its frame, after the debit.
  - **Binders.**  A binder that releases the method operand before the
    enter (`call_commit`, `create_init_frame*`) links its child early,
    because the release may run Python.  `frame.EnterLinks` then rewrites
    the same values.

### 2.3 Object layouts and ownership

- **Declared layouts.**  Object layouts are declared in the DSL with
  typed fields (§3.1): Object, Type, InlineValues, Dict and DictKeys,
  List, Tuple, the iterators, Cell, Function, Method, Code, Frame,
  Thread, and the feedback entries.  The C structs stay hand-written,
  and the generator checks every field against its C member.
- **Ownership is linear.**  A field of kind `V` holds an owned value, and
  a load of it gives an *interior* borrow that dies at any write to that
  field.  A store takes an owned value and returns the old one, which the
  writer must retire.
- **Destructor classes.**  Each layout declares one:
  - `leaf`: no owned fields;
  - `owns(f, ...)`: closes exactly those fields;
  - `custom(SYM)`: a reviewed C destructor.

  The class states what a release costs, and how allocation sinking
  frees an object it never built.  It does not affect correctness,
  because no release runs Python (§2.5).

### 2.4 Allocation and its failure

**The rule.**  Allocation failure is a property of allocation, not of
the operation that allocates.
- `obj.Allocate`, and every allocation-only row (one declared `allocates`
  that raises nothing else), carries an **implicit cold failure edge**.
  The generator derives the edge's raise point from the ownership state
  at the allocation site, and names it `py.F.AllocFailed`, or
  `py.F.AllocFailedSpent<Names>` when the arm has taken operands:
  - nothing is published;
  - the word's operands stay in their homes, and taken ones are spent;
  - owned values the arm holds are released;
  - the error is `MemoryError`, set by the allocator.
- Arms never write `raises` or a failure block for allocation.  They
  declare only **semantic** exceptions: `TypeError`,
  `ZeroDivisionError`, `KeyError`, `StopIteration` from a protocol, and
  the like.
- `runs_python` implies `raises`, because Python can raise anything.

**Can every operation raise?**  No.

| Operation | Can raise |
|---|---|
| loads, stores, guards, moves, tag tests | never |
| inline integer and float arithmetic, compares, branches | never; overflow takes a cold edge to boxing, and a NaN result is an immortal float |
| allocation (boxing, tuples, cells, frames on a failed `frame.Space` guard) | `MemoryError` only, through the implicit edge |
| externs with semantic errors (dict lookup of an unhashable key) | the declared exceptions |
| calls into unknown code (`runs_python`) | anything |

`py.Add.Int` therefore declares `effects(writes(Frame.slots), allocates,
releases on (dst))`.  Its overflow path is `arith.BoxI64`, whose failure
edge and raise point the generator supplies.

**How much this removes from the sources.**  Of 242 raise edges (each
raise exit traced back to the row whose error edge feeds it):
- 12 exist only because of allocation failure (`arith.BoxI64`, `obj.BuildTuple`, `obj.BuildList`,
  `obj.MakeCell`, `call.NewKwargs`, `call.NewGenerator`, `obj.SliceFromParts`,
  `obj.ListAppend`, `arith.ConcatText`);
- 5 of the 103 declared raise points exist only for allocation
  (`py.Add.BoxFailed`, `py.Binary.BoxFailed`, `py.CellMake.Failed`,
  `py.MaterializeKwargs.Failed`, `py.BuildSlice.Failed`);
- 11 of the 173 arms with a raise exit raise only because they allocate
  (`py.Add.Int`, `py.Add.Text`, `py.Binary.Int`,
  `py.Binary.Text`, `py.Build.Tuple`, `py.Build.List`, `py.CellMake.Wrap`,
  `py.BuildSlice.Generic`, `py.AddElement.Append`,
  `py.MaterializeKwargs.Pending`, `py.Call.Generator`).

`obj.FunctionMake` is not among them: creating a function fires the
function watchers, which can run Python, so it declares `runs_python`.

Frame pushes that grow the arena and builders that hash (`obj.BuildSet`,
`obj.BuildMap`) mix allocation failure with semantic errors.  They keep
one declared error edge, which carries both kinds of failure.  Only an
allocation-only row gets the implicit edge.  The method is in Appendix A.6.

**Alternatives considered.**
- *V8's rule* *(memory)*: fixed-size allocations are infallible and out
  of memory is fatal, while size-dependent allocations raise.  It would
  delete the edges rather than generate them.  But 28 tests in 23 files
  inject allocation failure (`_testcapi.set_nomemory`,
  `support.inject_memory_error`) and expect `MemoryError` from whatever
  allocation fails next.  And a generated cold edge costs one null test,
  which the allocator's return needs anyway.  Rejected.
- *Declaring allocation failure in each arm* puts 15 edges and 6 points
  in the sources that the generator can derive, and suggests that
  arithmetic raises.

### 2.5 Finalization

**The rule: Python never runs inside a release.**  Deallocation is C
only: decrement, cascade, free.  Everything that would run Python goes
to a per-thread **finalizer queue**.

**The queue.**  Each thread state holds a FIFO of entries.  An entry is
either:
- *finalize(object)*: a strong reference to an object whose type has
  `tp_finalize`, which is Python `__del__`, generators, coroutines,
  async generators and their awaitables, `_io` objects, asyncio Future
  and Task, sockets, `scandir` iterators, and sqlite objects;
- *callback(ref, callable)*: a weakref callback with the weak reference
  it is called with;
- *call(callable, args)*: a deferred call from a C deallocator that
  calls Python directly.

**How an object enters it.**
- `PyObject_CallFinalizerFromDealloc` (`Objects/object.c:606`) is
  reached when the count of an object with `tp_finalize` reaches zero.
  It resurrects the object (count 1, held by the entry) and pushes
  *finalize*, instead of calling the finalizer.  `gen_dealloc` and the
  `_io` base finalizer (`_PyIOBase_finalize`) take the same path.
- `PyObject_ClearWeakRefs` (`Objects/weakrefobject.c:1118`) clears every
  weak reference at once, as it must.  Its last loop already gathers
  `(ref, callback)` pairs; it pushes them as *callback* entries instead
  of calling them.
- The few C deallocators that call Python directly push *call*:
  - the `PyErr_FormatUnraisable` calls in `unicode_dealloc`, curses,
    sqlite statements and cursors, and a managed dict detached without
    memory;
  - `_tkinter`'s warning;
  - the dict, function, code and type watchers that run Python;
  - legacy `tp_del`, through a call entry that holds the object;
  - the release of a buffer whose exporter defines `__release_buffer__`,
    from the deallocation of a `memoryview`, a `PickleBuffer`,
    `struct.iter_unpack`'s iterator or an `Unpickler`
    (`_PyBuffer_ReleaseInDealloc`).

  Watchers written in C that run no Python keep running inline.
  Capsule destructors and a module's `m_free` are extension C, outside
  this rule.
- **A push from a release never runs its entry.**  When the queue's
  array cannot grow, the entry goes to the first of these that can hold
  it:
  1. *Spill*, which needs no memory.  A dying GC object's *finalize*
     entry chains through the pointer bits of its GC header's `prev`
     word; the object is untracked while it waits, and the flag bits
     stay.  A *callback* entry chains through the cleared weak
     reference's `wr_next`, the callable held in `wr_callback`.
  2. *Reserve*: a fixed array of 64 entries per thread, allocated when
     the thread state is set up, for *call* entries and the *finalize*
     entries of other objects.
  3. *Loss*, when the reserve is full too.  The entry's objects stay
     alive for good and the entry never runs, which is legal because they
     are never destroyed.  The next drain reports one unraisable
     `MemoryError` with the count ("Exception ignored while queueing N
     finalizers or deferred calls, which will never run").

  So a GC object's finalizer and a weakref callback are never lost.  A
  *call* entry or a non-GC object's finalizer can be lost only after a
  failed growth and more than 64 such entries at once.
- A thread with no thread state runs an entry in place: none of its
  frames runs.  The collector's pushes and the thread-state hand-off run
  an entry in place when the queue cannot store it, because both run at
  safe points (§2.8).

**Ordering.**
- Entries in the queue's array run in FIFO order, which is the order in
  which counts reached zero.
- An object's *finalize* entry precedes its *callback* entries.  When
  the finalizer resurrects the object, its weak references are not
  cleared and no callback runs.  Otherwise the dealloc that follows
  clears them and queues the callbacks.
- A drain runs the array, then the reserve, then the spilled finalizers,
  then the spilled callbacks, each in FIFO order.  Across the four the
  order is not FIFO; the spill and the reserve fill only when memory
  runs out.
- A drain runs entries until the queue is empty, including entries that
  the drain itself adds.

**Drain points.**

| Point | Tier | When | Normal-path cost |
|---|---|---|---|
| The zero path of an `own.Close` | interpreter, baseline | a close in an arm's `frame.Publish` reached zero; the arm leaves through `close_dispatch`, which drains.  Inline closes, `frame.Deliver` and `frame.RetireEmpty` drain on their own zero paths | none: only a close that reached zero drains |
| `process_error` | all | every raise, after the frame is published | none on the normal path |
| After a `runs_python` extern | interpreter, baseline | the arm's exits that every path reaches through such an extern test the queue and tail-call `drain_dispatch`, which drains and dispatches; an extern whose path rejoins the hot path, and arms that leave by entering, returning, yielding or a transfer row, drain where the extern returns | one compare and one branch at each such exit; a drain placed mid-arm stops the C compiler keeping paths apart, so the exit is the place |
| Polls | all | pushing an entry sets an eval-breaker bit; the next backedge or function start drains | none: polls already test the eval breaker |
| `gc.collect()`, `PyThreadState_Clear`, interpreter finalization | all | explicit; thread-state clear drains after each clear that releases user objects, in upstream's order | none |
| A returning frame's retirement | all | `py.Return.Empty` retires the frame with `own.RetireFrameEmpty` (`releases(nodrain)`), delivers the result, then tests the queue and drains; a trace tests it after the deliver (`frame.FinalizersPending`) and exits at the caller's next word, where the interpreter drains | one load and branch per return |
| A trace's `own.Close` | tracing | the zero path calls the C deallocator, then tests the queue; if something was queued, the trace exits at the word's point, and the interpreter drains in `close_dispatch` | none: only on the zero path |

The drain at the word keeps finalizer timing where tests read it:
`del x; assert flag`, frame-depth checks inside `__del__`, and argument
lifetime tests.  Polls alone are too late for those.  The finalizers of
a returning frame run after its result is delivered to the caller.

**Exceptions while draining.**
- The drain saves the thread's pending exception before running entries
  and restores it after, so a drain inside `process_error` keeps the
  exception being raised.
- An exception raised by a finalizer or callback goes to the unraisable
  hook (`PyErr_FormatUnraisable`), as `PyObject_CallFinalizer` does, and
  the drain continues.

**Resurrection and run-once.**  A finalizer runs at most once per object:
the drain sets `_PyGC_FINALIZED` before calling `tp_finalize`.  After the
call, the entry drops its reference.  If the count reaches zero, the
object deallocates without queueing again, because the flag is set.  If
the finalizer stored the object somewhere, the object lives on.

**The cyclic collector.**  The collector runs only at polls and at
`gc.collect()`, which are drain points.
- `finalize_garbage` (`Python/gc.c:1049`; `gc_free_threading.c:1690`)
  pushes *finalize* entries for unreachable objects with `tp_finalize`,
  and drains them before it checks for resurrection
  (`handle_resurrected_objects`).
- Weakref callbacks of unreachable objects are pushed as *callback*
  entries and drained in the same pass.
- The order and error handling are the queue's.

**Free-threaded build.**
- Each thread has its own queue.  An entry is pushed by the thread whose
  decrement reached zero, including a merge of a biased reference count,
  and runs at that thread's drain points.
- A stop-the-world collection pushes onto the collecting thread's queue,
  and drains after the world restarts.
- Freeing a thread's queue never drops an entry that is waiting: it hands
  the entry to the freeing thread's queue or, failing that, to the
  interpreter as a pending call.  An entry that is running is not pushed
  again.

**What the verifier assumes.**
- **A release that may drain is a reentry.**  A release whose zero path
  drains the queue (`own.Close`, `frame.Publish`'s retired owners, a row
  or macro whose contract says `releases` without `nodrain`) runs Python
  where it reaches zero.  What follows it sees the reentry kills: `Head`
  values, interior borrows, heap facts and facts about values in homes
  die; a borrow passed to a draining callee is refused; a draining
  release in a `cf.Each` body is refused.  The kills apply after the
  release, not before, so an arm reads what it needs first.  The facts of
  published values live until the exit that follows.
- **A release that drains nothing** says `releases(nodrain)`, and its
  evidence names why: a transitive reading of its C shows that no
  deallocation it can reach holds a finalizer or a callback.  The
  declaration is sound by construction, because no release runs Python
  even without memory; wrong evidence only delays a finalizer to a later
  drain.  An interior
  borrow or a computed control value crosses it, and heap facts survive,
  because a deallocator writes only unreachable objects and weakref
  objects, whose fields no fact names.  A `nodrain` macro over an
  `own.Close` is refused, and so is `nodrain` beside `runs_python`.
- A borrow of a home may cross a release (§2.6).
- `frame.RetireEmpty` closes locals in any order, with no need to clear
  each slot first.

**Tests that change.**
- **Breaks under any deferral.**  `test_sort::test_key_with_mutating_del`
  expects a key's `__del__`, run inside `list.sort`, to make the sort
  raise "list modified during sort".  It is rewritten to check the list
  after the sort.
- **Pass but lose their intent**: three tests.
  `test_gc_verify::test_owners_held_during_release`, a `test_capi`
  heap-type `__del__` refcount test, and the `test_dict` clear-reentrancy
  tests.
- **This project's finalizer-reentrancy tests** are rewritten once, to
  check the queue's order.
- **The other upstream tests pass with the drain at the word.**  Of 173
  upstream tests with a `__del__` class, 107 call `gc.collect()` or run a
  subprocess.  Of the remaining 66, all read by hand:
  - 14 release in a Python statement;
  - 28 release inside a C call (drained after the `runs_python`
    extern, at the word);
  - 4 need the drain at thread or interpreter clear;
  - about 15 are false positives.

  Appendix A.5 has the method.

**Alternatives considered.**
- *Drain at polls only*: too late for the 28 tests that read a
  finalizer's effect right after a C call, and for frame-depth checks.
- *Running finalizers inline, with a reentry check after each release in
  the JIT*: a finalizer would run at the release, mid-arm, so every
  release would be a reentry at an arbitrary place, which forbids borrows
  across closes and costs a check in compiled code.  Here the drain runs
  where the arm leaves, which the verifier knows.

### 2.6 Frame locals

**The rule: a write to a waiting frame's locals parks the old owner.**
- Writes through `frame.f_locals` (PEP 667's proxy,
  `framelocalsproxy_setitem` in `Objects/frameobject.c`, reached from
  `update`, `setdefault`, `pop` and `|=`) always come from C code.  So
  their target frame is waiting on a call, suspended, or finished.
- **A waiting frame**: the write stores the new value, moves the old
  owner into the frame's *parked* owners, and sets the frame's
  `disturbed` bit.  A frame with a frame object already takes the
  out-of-line retire, so this costs nothing on the normal path.
- **Parked owners** live in a private owner array of the frame object,
  not in a Python object, so `gc.get_referents` does not show them; the
  collector's traversal visits each owner.  The array grows and detaches
  under the frame object's critical section.  A park sets an
  eval-breaker bit, and the frame closes its parked owners at its next
  poll, between two words, or when it retires.  So a loop that writes
  `f_locals` does not grow the set without bound.
- **Bounding parked owners per home per word is unsound.**  A callee that
  rebinds `x` through `f_locals` in `g(x)`, run in a loop, makes the next
  run of the same word borrow in place the value that the previous write
  installed.  Closing that value at the second park would free a value
  the in-flight call still reads.  A callee that rewrites a caller's
  local in a loop still grows the caller's set until the caller polls or
  retires.
- **A suspended or finished frame** has no operation in flight, and the
  old value is released at once.
- Every frame-local writer takes this path, including the `PyFrame_*` C
  API.

**Consequences.**
- *Stack semantics*: the in-flight operation keeps the operand it
  already read, and the next read sees the new value.
- *No anchors*: arms read operands in place across calls, with no
  dup/close pair around the call to protect them.
- *Traces* keep homes in registers across calls, and test `disturbed`
  after each opaque call (§6.5).
- *Nothing upstream breaks.*  This project's anchor tests become parking
  tests.

Who writes `f_locals`: no stdlib module except `pdb`.  The 28 lines
under `Lib/` that look like writes target `locals()`, a snapshot under
PEP 667.  The writers in the tests are classified in Appendix A.4.

**Alternatives considered.**  *Read-only* `f_locals` for a frame that is
running unobserved.  It would save the trace's `disturbed` test and
about 100 lines of parking code.  It breaks 14 upstream `test_frame`
proxy tests, 3 other upstream tests, and pdb writes to an upper frame
that was already running when tracing started.

### 2.7 Debugger jumps

A jump (`frame.f_lineno = n`) of a frame with a call in flight is
refused with "can't jump during a call", as upstream does.  The setter
refuses a running frame that is not this thread's observed frame (a call
in flight, or another thread's frame) before it resolves the frame's
switch word (§5.2).  A later refusal leaves the switch word resolved,
which is harmless: resolving sets the loop-switch bit, so the frame
switches at its next poll.  So a waiting
caller's continuation changes only through the monitoring walk.  That
walk rewrites a waiting caller's `return_pc` to the switch word when
monitoring changes, so that the caller resumes in the right evaluator.

**Alternatives considered.**  *Admitting jumps of a caller waiting in a
`Call` whose result is discarded* needs a pending-redirect state, and a
post-call check after every call that can reach it, for a debugger
feature no test outside this project uses.

### 2.8 Garbage collection

Allocation only schedules a collection (`_Py_ScheduleGC` sets an
eval-breaker bit, `Python/gc.c:2006`).  Collection runs at polls and at
`gc.collect()`.  So allocation is not reentry, and the collector never
sees a frame in the middle of a word.  Its finalizers go through the
queue (§2.5); when the queue cannot store one, the collector runs it in
place, since it runs only at safe points.

## 3. The DSL

The families are written in `.rop`, a parsed language.  A family holds:
- declarations: layouts, rows, points and feedback schemas;
- **arms**: one per specialization of a word, each named `py.Family.Arm`;
- **macros**: visible helpers, each a composite op in a body dialect;
- **externs**: opaque helpers with C bodies, named `dialect.Name`.

Arm and macro bodies are written in the body dialects of §4.3, one
operation per statement, in SSA form with block arguments.  This is the
same text form as the trace IR, so each statement in a body is either
printed as C or becomes the trace op of the same name.  The checker
(`rop_check.py`, `rop_verify.py`) proves ownership, facts, restart
safety and effects over these graphs (`rop_model.Graph`).  The back ends
print the interpreter's arms, the stencils, the trace templates and the
reference evaluator's input from them.

### 3.1 Layouts

```
layout Object c PyObject {
  type: Ptr<Type> mutable keeps(static) c ob_type;   // __class__ assignment writes it
}
layout Type : Object c PyTypeObject exact(type) view(obj.IsType) {
  version: U32 mutable c tp_version_tag;        // written only by PyType_Modified (a leaf)
  basicsize: Size init c tp_basicsize;
  flags: U64 atomic c tp_flags;
}
layout List : Object c PyListObject dealloc owns(items) {
  size: Size mutable c ob_base.ob_size;
  items: Ptr<Array<V>> mutable c ob_item;
}
layout Tuple : Object c PyTupleObject dealloc owns(items) alloc(_PyRop_TupleAlloc sets(size)) {
  size: Size init c ob_base.ob_size;
  items: Inline<Array<V>, size> init c ob_item;
}
layout RangeIter : Object c _PyRangeIterObject dealloc leaf {
  start: I64 mutable c start;
  step: I64 init c step;
  len: I64 mutable c len;
}
layout InlineValues c _dictvalues {
  valid: U8 mutable c valid;
  shape: U8 mutable c shape;
  values: Inline<Array<V>> mutable c values;
}
layout Frame c _PyInterpreterFrame dealloc custom(_PyFrame_Retire) {
  executable: Own<Ptr<Code>> init c f_executable;
  previous: Ptr<Frame> init c previous;
  funcobj: Own<Ptr<Function>> init c f_funcobj;
  ...
  slots: Ptr<Array<V>> init c base;
}
```

- **What a field states**:
  - its kind (below);
  - its mutability: `init` (written only while the object is
    unpublished), `mutable` (its owner writes it), `atomic` (other
    threads write it: relaxed atomics in the free-threaded build),
    `shared` (other threads or signal handlers write it: relaxed atomics
    in every build, as `Thread.eval_breaker`), or `acquire` (a pointer or
    `Size` that another thread publishes its pointee with: acquire loads
    and release stores in the free-threaded build);
  - `keeps(static)`, for a field that facts compare with a static
    object (§3.2);
  - its C member, and optionally `alias(m, ...)` for members that share
    its storage, and a cast clause.
- **Kinds.**

  | Kind | Meaning |
  |---|---|
  | `V`, `B` | an owned or a borrowed value word; a load of `V` gives an interior borrow |
  | `Maybe<V>`, `Maybe<B>` | the same, or vacant (NULL): a load gives `Maybe<B>`, a store takes an owner or `0` and gives `Maybe<O>`, and `val.Present` or `val.OwnerPresent` test it |
  | `Head` | an instruction head of the code's image (`Frame.return_pc`): a control value that dies at reentry |
  | `Ptr<L>`, `Own<Ptr<L>>`, `Ptr<Array<K>>` | a pointer; the struct owns the pointee for `Own` |
  | `Inline<Array<K>>`, `Inline<L>` | a tail or a struct held by value |
  | `G` (a guarded word, `_PyValueGuarded`) | metadata that a version guard keeps alive: a load is a borrow that dies at reentry, and the word is not storable |
  | scalars | `Bool`, `U8`, `U16`, `U32`, `U64`, `I8`, `I32`, `I64`, `F64`, `Size`; an array index may be a narrower unsigned scalar |

- **Cast clause.**  `cast(L, "invariant")` on a `Ptr<L'>` field binds a
  C member that points to the struct of an ancestor layout `L`.  The
  invariant, a non-empty reason, says why the narrower layout holds; the
  load is wrapped in a C cast.
- **Views.**  `exact(T)` names the type object whose exactness proves a
  layout.  `view(F)` names a second fact that admits `obj.As` to the
  layout: `HeapType` is admitted by `obj.IsHeapType`, and `Type` by the
  type-subclass flag of its type, `obj.IsType`.  `obj.InlineValues` and the
  slot and dict-keys loads are views whose facts a recipe or a keys kind
  supplies.
- **Allocators.**  `alloc(SYM)` names the C allocator of a layout, and
  `sets(f, ...)` the init fields it sets itself.  Every other init field
  is unset after allocation (§3.3).
- **Named C constants.**  `const obj.HeapTypeFlag: U64 c
  Py_TPFLAGS_HEAPTYPE = 512;` declares a constant of a bool or integer
  type.  A use takes no operands.  The `= N` clause adds a static assert
  that the C value is `N`.  An `extern` constant is refused.
- **Feedback entries and recipes** are layouts in the same form.
- **Strings, sets and the dict's hash-table internals** stay behind
  externs.

### 3.2 Field operations, facts and alias classes

- **Operations.**  `obj.LoadField %o, L.f` and `obj.LoadField %o,
  L.f[%i]`; `obj.StoreField` with the same operands and a value; and
  `fb.Load %f, field` for feedback.
  - An `Obj<L>` value comes from a load of a `Ptr<L>` field, or from
    `obj.As %v, L`, which requires a fact that maps to `L`: `obj.IsExact(v, list)` gives `List`, and
    `obj.TypeIs(o, r)` with a values recipe gives `InlineValues` through
    `obj.InlineValues %o`.
  - Reference counts are not fields.  Only `own.Dup` and `own.Close`
    touch them.
  - A store to an owned field yields the field's old owner.  When the
    last access of the same field, object and index was a load, with no
    write that may reach it in between, the store names that load as its
    **keeper**.  The old owner's facts are then the loaded word's facts,
    and its `own.Close` lowers by them (§4.7).  Its ownership stays its
    own: owned, the count the field held.  Pass 7 checks the claim (§6.8).
- **A fact is named by the test that establishes it**, and defined once
  as a predicate over fields in `lib/facts.rop`.  A definition keeps its
  type parameters in its head (`fact obj.IsExact<T>(%v: B)`):

  | Fact | Definition |
  |---|---|
  | `obj.TypeIs(o, r)` | `Type.version` of `Object.type` of `o` equals `r.type_version` |
  | `obj.HasValues(o)` | `InlineValues.valid` of `obj.InlineValues o` is nonzero (`obj.ShapeIs` implies it) |
  | `obj.InBounds(i, o)` | `i` is below `L.size` of `o`, for `L` in List, Tuple |
  | `obj.IsExact(v, T)` | `v` is an object and `Object.type` of it is `&T` |
  | `val.IsInlineInt(v)` and the other tag tests | a test of the word's tag bits; the body is that one primitive test (`val.BothInlineInt %v, %v`) |
  | `thread_frame(f)`, `entry_frame(f)`, `interruptible(s)` and the other context facts | none: `fact thread_frame(%f: Frame);` has no body, and an arm's `select` items state it at the arm's entry |

  A row or macro declared `test(f1, …, fn)` states facts that are
  necessary for its true result: its true edge establishes them, and a
  failed fact makes it false.  `test(…) decides` states that they are
  also sufficient: the row is true exactly when every fact holds.  Only a
  deciding row folds to true on its operands' facts, and only a deciding
  row serves as a kind guard.  The checker verifies `decides` on a macro:
  its body computes its facts' definitions and nothing more, apart from
  what its parameters' types state.  On an extern, `decides` is
  the author's audit of the C body, and the extern's review evidence names
  the facts.
- **Sufficient sets.**  A row whose true result has several independent
  reasons states each as `sufficient(f1, …, fn)`, after `test(…)`, and
  `decides` follows the last set.  The row is then true exactly when one
  set holds, and false when a necessary fact fails.  `val.FloatOperands`
  is necessary on two inline numbers, and sufficient when one is an inline
  float.  Folding, fact analysis, logged tests and admission (§6.3) read
  the sets both ways.
- **Every fact a row requires or ensures is of one of three kinds.**  The
  generator refuses any other, so no requirement is unchecked:

  | Kind | Facts | How it is proved |
  |---|---|---|
  | lattice | facts of a value's word or of an immutable object: `obj.IsExact`, `str.CompactAscii` (an exact str of compact ASCII data, decided by `obj.CompactAsciiStr`, required by `obj.AsciiChar`), `obj.ExactAnySet`, `obj.ExactAnyDict` | the guard on a test's result; never killed |
  | home | a lattice fact of a by-address operand (`push_plan`, `new_generator`, `plan_generator` require `obj.IsExact(fn, function)`) | pass 7 proves it of the value the slot holds (`slot_value`) |
  | witnessed | relational, heap and context facts: `obj.InBounds`, `obj.TypeIs`, `obj.ShapeIs`, recipes, `instrumented`, `entry_frame`, `generator_frame` | the template names the check that establishes it; the IR records `_PyTraceDep {at, by, want}`; pass 7 proves that `by` dominates `at` and still holds there, as for an elided guard |

  A template names a witness by walking the dominating points back from
  the row to the statement after which the fact first holds: a
  `cf.Check`, a branch edge or a fused case.  A requirement stated by a
  `select` or by nothing has no witness, and the generator refuses a
  traceable arm that needs one.  Relational facts are witnessed, not
  lattice facts, because the lattice is per value and never killed:
  `InBounds` relates two values and dies at a write of the size, and a
  context fact belongs to the frame.
- **Versioned facts.**  A type-slot fact that holds for one type version
  (`obj.IterSelf`, `obj.IterByIndex`, `obj.HasIternextValue`) has no body and
  declares `reads(Object.type, Type.version)` as its kill set.  The
  recorder logs it by running its one deciding row (§6.2).  A trace never
  carries it: each use runs the extern again, and a type modified during the
  run exits.
- **`obj.HasLength(%v, %n)`** relates a tuple or list and its size.  The
  log records no length, so the fact is not an admission fact
  (§6.3): `obj.TupleHasLength` and `obj.ListHasLength` are macros with
  `test(obj.IsExact, obj.HasLength) decides`, checked in the body, and the
  length stays a guard at run time.
- **The contract table.**  The generator writes a row for every extern with `test(…) decides` and every extern `ensures`: the facts as
  (fact, subjects, type) and the case.  `trace_eval_row` in
  `_testinternalcapi` runs a row's evaluator on borrowed words.
  `test_trace_contracts` runs each row over a corpus (ints at and beyond
  the inline edges, floats with NaN, `-0.0` and infinities, str of each
  kind, bytes, containers and their subclasses, `None`, bools, objects with
  `__eq__` and `__hash__`) and checks, against facts computed in Python:
  - a true result implies every fact;
  - for `decides`, every fact implies a true result;
  - an `ensures` fact holds of the case's payload;
  - borrowed operands keep their counts.

  A mutated declaration fails the check.  Rows that cannot run on a corpus
  are excluded with a stated reason.  A second test runs each candidate
  arm of a generic word against the generic arm on the same operand pairs,
  including operands that miss and cold cases, and compares the result,
  the exception type and the reference counts.
- **Implications are declared** on the fact: `implies(val.Present(v),
  val.IsObject(v) unless inline(T))`.  The one conditional form is
  `unless inline(T)`, which drops the implied fact where the type argument
  `T` is an inline type (`int`, `float`; `BuiltinType.inline`, declared
  once): `obj.IsExact(v, int)` holds of an inline word, which is not an
  object.  The verifier closes each fact set under these implications.
- **The verifier records the facts in force at each point.**  `rop_facts.py`
  holds the declarations; the verifier's walk fills a `GraphFacts` for each
  arm and macro, with one `PointFacts` before every statement and
  terminator, kills included.  The C lowering asks `holds(...)` at its
  current point, so it relies on the facts the verifier proved.  The trace
  compiler reads the same declarations: the generated op table gives each
  row the facts it requires of its operands, the facts its cases ensure of
  its results and the facts a fused case establishes.  One analysis
  answers what is known of a value at a position, so there is no second
  fact engine.  A macro's lowering sees only its own facts, its
  `requires` and its body, never the caller's: the same body lowers the
  same way at every use.
- **A fact's kill set follows from its definition.**  `obj.TypeIs(o, r)`
  dies at writes of `Object.type` or `Type.version`, so a store to
  `List.items` does not kill it.  A field declared `keeps(static)` is
  left out of the kill set where a definition compares it with a static
  type object: `Object.type` is only rewritten by `__class__`
  assignment, and `obj.IsExact(v, list)` compares it with the address of
  `list`.
- **Alias classes are fields.**  `reads(...)` and `writes(...)` name
  fields or whole layouts (`writes(List.*)`).  A bare `reads` or
  `writes` means all fields, which suits coarse externs.
- **Field writes and compares.**  `obj.InitField` also sets a `mutable`
  field of a fresh allocation.  A pointer field compared with `0` is the
  null test; an ordered compare of pointers is refused.  `arith.Lt` is
  signed and `arith.LtU` unsigned.

### 3.3 Allocation

```
%t = obj.Allocate Tuple, 2 : O
obj.InitField %t, Tuple.items[0], %a
obj.InitField %t, Tuple.items[1], %b
%c = frame.Allocate %thread, %n : NewFrame
```

- `obj.Allocate L, %n` allocates; `obj.InitField` sets each `init` field
  exactly once before the object escapes.
- `obj.Allocate` is a use of an allocation-only row that the generator
  synthesises from the layout's `alloc(SYM)` clause.  It has the effect
  `allocates(L)` and the implicit cold failure edge of §2.4.  In a macro
  the edge leaves by `alloc_failed`, and the macro holds no owner across
  it.  A macro that spends an operand allocates before its first take of
  that operand, so the failure leaves the operand in its home.
- `alloc(SYM sets(f, ...))` names the init fields the allocator sets
  itself: Tuple's allocator sets `size`.  A field not named is unset after
  allocation, and setting a named field again is refused.  An allocation
  that escapes with an unset init field is reported.
- `frame.Allocate` places a frame on the thread's arena.  It requires a
  dominating `frame.Space` fact, which makes it infallible.
- The result is an owned value that has not escaped until it is stored
  or published.  Allocation sinking (§6.8) works on `obj.Allocate` and
  `frame.Allocate` with their `obj.InitField`s.

### 3.4 Bounded loops

`cf.Each %k = %lo to %hi { ... }`:
- `%hi` is read before the loop, from an `init` field, a feedback field
  or an immediate.
- The body has no exits and no `runs_python`, `polls` or
  `switches_frame`, and its ownership balances per iteration.
- The C lowering is a loop.  The tracing JIT unrolls it when the bound
  is a constant in the trace, up to 16 iterations, and otherwise calls an
  out-of-line copy.
- Range moves are `own.TakeRange`, not `cf.Each` bodies, so no arm uses
  the loop; it is the form for the helpers that loop (§3.7) when they
  become macros.

**Range move.**  `own.TakeRange %o, L.f[%d], a[%first], %n` moves the
owners of `a[first .. first + n - 1]` into elements `d .. d + n - 1` of the
array field `L.f` of `%o`:
- `a` is an `Args` or `Span<Src>` operand, `%o` proves layout `L`, and
  `L.f` is an array of value words.  `%d`, `%first` and `%n` are integers.
- The move spends `a`, so it appears only in a macro that declares
  `spends(a)`, and a later take, use or move of `a` is refused.
- `%o` is an unescaped allocation whose elements hold nothing yet, and `%n`
  is bounded by the rule of `cf.Each`.  The move's declared effect is a
  write of `Frame.slots` and no other field.
- The C lowering depends on the source's type: for an `Args` operand,
  `_PyRop_TakeRange`, which reads one operand word per four operands; for a
  span, `_PyEval_rop_take_items`, from the span's element `first`.  The
  trace lowering is a loop of `own.Take` and `obj.InitField`, which an
  inlined push expands (§6.6).
- Its users are `frame.PushExact` and `frame.PushBoundExact` (the call
  window into the callee's slots) and `obj.BuildTuple` (the items into the
  tuple).

### 3.5 Speculation

Every speculation is a terminator with labelled successors:

```
cf.Branch %t -> likely ^A(%x), cold ^B
arith.AddChecked %a, %b -> fits ^Fits, cold overflow ^Overflow
obj.ListStep %l, %c -> item ^Item, end ^Exhausted
cf.Check %t
```

- `cf.Branch` tests a `Bool`.  An op or macro declared with cases
  (`cases(fits(s), cold overflow(w))`) is a terminator whose successors
  are its cases; a case's values are the target block's arguments.
- Each successor has the facts its row declares for that case, a
  frequency (`likely`, normal by default, or `cold`) and a target (a
  block, or `miss`).  The row gives each case a default frequency, which
  a use may override.
- `cf.Check %t` is the named form of `cf.Branch %t -> ^next, miss`: it
  continues when `%t` holds and restarts the word in its generic arm
  otherwise.  It earns a name because 230 body statements use it and
  because it lowers to exactly one `trace.Guard`.
- **Resume classes.**  The verifier labels each edge:
  - **restartable**: no action, no outstanding owner and no home changed
    before it;
  - **post-action**: anything else.

  A `miss` edge must be restartable.  A post-action cold edge whose path
  reaches a declared point (a publish or a raise point) with no further
  action can leave compiled code at that point.  The verifier marks the
  others.

| Edge | C lowering (interpreter, stencils) | Trace lowering | Method tier |
|---|---|---|---|
| likely | fall-through | followed | kept |
| normal | branch | the logged edge is followed, the others become `trace.Guard` | both kept |
| cold | `__builtin_expect`, block placed out of line | `trace.Guard`: restartable edges resume before the word, post-action edges at the word's point | a deopt point |
| miss | tail call to the generic arm | `trace.Guard` resuming before the word | a deopt point |

### 3.6 Effects

Effects come from a closed set:
- `reads(F...)` and `writes(F...)`: fields as alias classes;
- `allocates(L)`: implies the failure edge;
- `allocates(absorbed)`: the C body allocates and clears its own
  MemoryError, so the extern has no failure case;
- `raises(E...)`: semantic exceptions only;
- `releases on (x)`: an `own.Close` whose zero path calls a deallocator
  and may drain the finalizer queue;
- `releases(nodrain)`: a release whose evidence states that it drains
  nothing (§2.5);
- `runs_python`: implies all reads, all writes, `allocates` and
  `raises`;
- `polls`;
- `switches_frame`.

Reentry is `runs_python`, `polls` and `switches_frame`, and a release
that may drain the finalizer queue: the verifier applies the reentry
kills after it (§2.5).  `releases(nodrain)` and `allocates` are not
reentry (§2.5, §2.8).

### 3.7 Visible helpers and externs

A helper is a macro unless declared `extern dialect.Name(...)`.  There is
one extern form.  An extern keeps its C body, `c SYMBOL as CONVENTION`
(with `inline` when the generator prints the C as an expression) and its
`evidence(review, contract)`, and every use is an op of the same name:

```
extern dialect.Name(%a: B, %b: B) -> T          // or cases(...)
  effects(...) feedback(...) requires(...) ensures(...)
  [spends(...)] [adapts(...)] [build(free_threaded)]
  [test(...)] {sufficient(...)} [inverse]
  c SYMBOL as CONVENTION [inline] [evidence(...)];
```

The dialect is the layout family the extern reads (§4.1), and the name is
CamelCase.  The trace op is `_PyTRACE_OP_<dialect>_<Name>`.  A use is an op
with cases (§3.5):

```
%z = arith.FloatPower %x, %y -> value ^Pow, cold refused ^Generic
call.Native %thread, %frame, %fn, args -> ok ^Done, cold err ^Failed
frame.MarkDeparture : Unit
```

An extern is opaque by default, or `pure extern` when it is foldable on
constants (PyPy's `@elidable` *(memory)*).  A pure extern with no effects
and no feedback is an expression: it is not a pc escape and is not logged.
Any other extern is a call.  `extern helper` is not a spelling.

**The `pure` rule.**  A `pure extern` declares no `runs_python`, `polls`,
`switches_frame`, `releases`, `writes` or feedback writes.  It may declare
`allocates`, and `reads` of `init` fields only: a bare `reads`, `reads(L.*)`
and a read of any other field are refused (`check_pure_extern`).  So a pure
extern is a function of its operands and of fields that never change after
the object escapes.

The tree has 173 macros and 330 externs, 57 of them pure.

**Two bodies for two builds.**  A macro whose meaning differs by build
states its contract once and has two bodies:

```
macro obj.ListItemDup(%v: B, %i: Size)
  cases(hit(%z: O), cold absent())
  effects(reads(List.size, List.items))
  feedback()
  requires(obj.IsExact(v, list))
gil { ^entry: ... }
free_threaded { ^entry: ... }
```

- The header holds the parameters, cases, effects, feedback, requirements
  and `test`.  Both bodies are verified against it.  A macro with one body
  and not the other is refused.
- The free-threaded body is its own entry in the macro table
  (`obj.ListItemDup.free_threaded`), so every check, normalisation and the
  verifier cover it.  No body calls that entry by name.
- A row that only the free-threaded build uses is declared
  `build(free_threaded)`, and only a `free_threaded` body may use it.  Its
  C is under `#ifdef Py_GIL_DISABLED`, and the reference evaluator's table
  and the trace op table leave it out.
- The C lowering flattens an arm once per build.  An arm whose two
  flattenings differ is printed as `#ifdef Py_GIL_DISABLED`, the
  free-threaded lowering, `#else`, the GIL lowering, `#endif`.
- Templates, the recorder and the reference evaluator read the GIL body.
  `test(...) decides` is a statement about that body.  The free-threaded
  body establishes the same `test` facts on its true edge, and may test
  more.
- The free-threaded build does not compile (`pycore_pyvalue.h` refuses
  `Py_GIL_DISABLED`), so the generator alone checks its bodies (§7).

**Alternatives considered.**  *A branch on a build constant in one body*
keeps both forms in each build's model, and the GIL C would compile
free-threaded primitives that do not exist there
(`_Py_TryIncrefCompareValue`).  *Preprocessor conditionals inside one
flattened graph* break the outlined cold regions, which are cut from the
arm's text by reachability.  *Two macros with a repeated header* states the
contract twice.  *Build-conditional primitives under one body* hide the
free-threaded protocol in C, as externs did.

**The container macros.**  List and tuple items are macros over visible
field operations, so the trace compiler sees their loads, guards and
counts.

| Macro | GIL body | Free-threaded body |
|---|---|---|
| `obj.ExactListIter` | `obj.ExactList`, a type compare | `obj.ExactList`, then `obj.StepsHere`: the list is owned by this thread or shared |
| `obj.ListItemDup` | load `List.items[i]`, `own.Dup`; cold `absent` | a relaxed `List.size` re-check, then `obj.ListItemTryDup`: atomic loads of the items and the item, and the try-incref compare |
| `obj.ListItemRef` | `val.IntIndex`, `arith.FoldFromEnd` over `List.size`, then `obj.ListItemDup` | the same, through `obj.ListItemDup`'s free-threaded body |
| `obj.TupleItems` | `obj.TupleSpan`, the tuple's own items, up to a park; longer: `obj.TupleItemsHeld` | one body: a tuple is immutable |
| `obj.ListItems` | `obj.ListSpan`, the list's own items, up to a park; longer: `obj.ListCopyItems` | `obj.ListCopyItems`, in the list's critical section |

- `obj.ListSpan` and `obj.TupleSpan` are inline externs in both builds.  In a
  trace the span is the items' address, which the publish reads element by
  element.  `obj.StepsHere` and `obj.ListItemTryDup` are
  `build(free_threaded)`.
- `obj.ListCopyItems` copies an exact list's items into a tuple in the
  list's critical section.  Its cases are `ok`, cold `changed` (the length
  is not n) and cold `err` (MemoryError).  It runs no Python.  With the GIL
  nothing runs between the arm's length guard and the copy, so the GIL body
  never takes `changed`.  `py.Unpack.List`'s `changed` edge calls
  `obj.UnpackIterable`, the one edge that runs Python, and a trace exits
  there.
- `obj.EnumerateListStep` runs no Python: an exact enumerate over an exact
  list iterator steps through `enum_next_value`, which allocates, recycles
  its pair and queues the finalizers of what it closes.  It declares
  `reads(List.size, List.items, Tuple.items), writes(Tuple.items),
  allocates, releases(nodrain), raises`.  `py.ForIter.Slot` tries it before
  `obj.SlotStep`, which runs Python: any other iterator, and the end, take
  its `other()` case.  The check is inside the extern, so its effects hold for
  every operand, and its two hot cases write the word's case trail, which
  settles the trace's edge (the inner iterator is an instance property that
  no log records).
- The call arms test `frame.EventsPending` and call `frame.EndPoll` only on its
  cold pending edge, as the Jump arms call `frame.Poll`.

**The inline externs.**  An extern whose C is an expression the
generator prints inline is classified by what its C does:
- most stay externs: the `PyValue_*` tag and conversion rows,
  `arith.AddChecked`, the rows the reference evaluator models, and the
  frame-state tests `frame.HasSelf`, `frame.SelfOperand`,
  `frame.Unobserved`, `frame.InstrumentationCurrent` and
  `frame.ObservingCurrent`.  An extern that takes a `Frame` and has effects would be a pc
  escape, and the thread and code fields these rows read are not declared
  in the layouts.
- some are macros, over `obj.LoadField` or over `arith.Eq` of two members of
  one enum: `obj.TupleItem`, `obj.TextBinaryApplies`, `arith.Polls`,
  `arith.TestIsIdentity`, `arith.TestIsContains`, `arith.ResultIsTruth` and
  `arith.EqualityRelation`.
- among the pure externs are `arith.BoxI64`, `arith.MultiplyWide`, `arith.LshiftWide`,
  `arith.FloatPower`, `val.BranchKeeps`, `frame.ResumePolls` and `frame.GoesBack`.  The
  arithmetic classifiers and selectors are not among them: they are
  macros and externs over declared domains (below).
- the rest are plain externs: the cell rows, and the string and type-slot rows,
  because a field operation cannot express their protocols.

**Honesty scopes.**  In assert builds, a call of an extern runs under a
scope: a thread-local set of events its declared effects forbid, and its
name.  The macro `_PyRop_Extern(forbid, name, call)` enters the scope,
nests, and restores the previous one.  The generator computes the mask
from the effects (`rop_cgen.honesty_forbid`):

| Event | Checked at | Allowed when the extern declares |
|---|---|---|
| runs Python | every evaluator entry; the finalizer drain's entry | `runs_python`, `polls`, or a `releases` that drains |
| allocates | `new_reference` | `allocates` (also `absorbed`), `runs_python`, or any effect that may raise |
| raises | `_PyErr_SetRaisedException` | `raises`, an `Err` case, `allocates`, `runs_python` |

A raise may allocate its exception, so a raising extern may allocate.
`switches_frame` and transfer rows have no scope: the callee leaves the
word.  The finalizer queue's pushes run under their own scope that forbids
Python, so a push that drains is caught under any extern.  Scopes are set
in the interpreter's arms, in the reference evaluator's wrappers and in
trace code; the baseline's stencils are unchecked, because the stencil
reader refuses the scope's relocation.  `PYTHONHONESTY=report:FILE` logs
violations instead of aborting.  An undeclared release is not detected,
because only finalizable objects reach the queue.

`own.RetireFrame` and `call.Classify` allocate and absorb the failure, so
they declare `allocates(absorbed)`.  `call.PushPython` and
`call.PushPythonEx` bind a keyword default, which compares keys, and a key's
`__eq__` can run Python, so both declare `runs_python`.

**Const prototypes.**  A layout parameter of an extern's C prototype is
`const L *` unless the extern's `writes` name a field of `L` (or `L.*`).
The generator prints that type in the `_Static_assert` that checks each
extern's prototype against its C definition, and the trace and evaluator
calls use it.  `Frame` and `Thread` handles are not yet const: about 25
externs take them and would need the same change.

`obj.DictReadableUnlocked` reads the thread id and the shared bit, which no
layout field names, and declares `effects()`; naming those fields waits for
a free-threaded build.

**Exposing arithmetic.**  The rule: expose an operation when the
surrounding computation can profitably simplify its values, checks, memory
accesses or allocation.  Keep complicated machinery behind a call with a
precise contract.  Instruction selection, a CPU instruction or a C call, is
a separate decision.

- **Domains.**  Every integer and float operation declares one domain.  The
  folder, the C lowering and `x64` implement exactly that, and the checker
  refuses every other use.
  - `arith.And`, `Or`, `Xor`: one integer scalar type.
  - `arith.Add`, `Sub`, `Mul`: a 64-bit integer type, wrapping modulo
    2^64.  The C lowering computes a signed type through `uint64_t`.
  - `arith.Shl`: a 64-bit type and a constant count in 0..63.
    `arith.Shr`: `I64` and a constant count in 0..63, an arithmetic shift.
    A variable count is refused, because masking is never Python's
    semantics.
  - `arith.Eq`, `Ne`: the identity of the bits; not `F64`.
    `arith.Lt`, `Le`: signed order; `LtU`: unsigned order.
  - `Scaled51` externs follow Python's int semantics on inline ints.
    A result outside int51 is a cold case.
  - `F64` externs follow IEEE doubles: compares are false when
    unordered, and signed zero is kept.
- **The machine table.**  Ints take and give `Scaled51`.

| Extern | Cases | Lowering |
|---|---|---|
| `arith.SubChecked`, `MulChecked`, `NegChecked` | `fits`, cold `overflow` | machine: `sub`, `imul`, `neg` and `jo` to a guard |
| `arith.Xor` (builtin) | none | machine: `xor` |
| `arith.SubDoubles`, `MulDoubles`, `NegDouble` | none | machine: `subsd`, `mulsd`, a sign-bit `xorpd` |
| `arith.DivDoubles` | `value`, cold `zero` | machine: a zero test, then `divsd` |
| `arith.EqDoubles`, `LtDoubles`, `LeDoubles`, `DoubleNonzero` | none | machine: `ucomisd`, false when unordered |
| `arith.IntToDouble`, `val.FloatOperands` | none | machine |
| `arith.LshiftChecked` | `fits`, cold `overflow`, cold `negative` | machine: `shl` by `cl`, then a shift back to check that no bit was lost |
| `arith.RshiftScaled` | `fits`, cold `negative` | machine: `sar` by `cl`, the count capped at 63 |
| `arith.FloorDivChecked` | `fits`, cold `overflow`, cold `zero` | machine: `idiv`, then the floor |
| `arith.ModScaled` | `fits`, cold `zero` | machine: `idiv`, then the divisor's sign |
| `arith.FoldFromEnd` | none | machine: `add`, `test`, `cmovs` |
| `val.CursorIsVacant` | none | machine: `test` of the word |

  Each row is the instruction sequence of its C definition, and has a
  differential test against it (`test_machine_lowerings`).  Every case that
  the sequence does not follow leaves through the one exit.
- **Derived compares.**  Integer NE, GT and GE are `Ne`, and `Lt` and `Le`
  with the operands swapped.  Double NE is `EqDoubles` negated, true on NaN;
  GT and GE are `LtDoubles` and `LeDoubles` swapped.
- **Admission, once.**  `arith.IntAdmits` is the one statement of which
  operators `Binary` computes on inline ints (a nonzero divisor, a count of
  0 or more), and `arith.FloatAdmits` the one for floats.  `arith.IntBinary`
  asks `IntAdmits` first.  The adaptations ask both to choose a candidate.
  No C classifier remains.
- **One statement per operator.**  `arith.IntBinary` and `arith.FloatBinary`
  match the operator with `cf.Match` (§4.3) and compute in place.  They
  compute and do not box: the arm boxes the cold cases.  A member arm folds
  the match on its constant operator, and the rest arm and the generic arms
  match on the word's immediate.  `arith.CompareInts`, `CompareDoubles`,
  `RelationOf` and `BranchTaken` do the same for compares.  `Truth.Int`
  tests an inline int with `arith.Ne %s, 0`, and `Truth.Float` tests a
  float with `arith.DoubleNonzero`.
- **Externs that stay externs.**  `arith.BoxI64` allocates.
  `arith.MultiplyWide` and `arith.LshiftWide` make the long-int results, cold.
  `arith.FloatPower` calls `pow`.  `val.ExactInt` and `val.IntNonzero` read boxed
  ints.  `obj.EqualStrings` and `arith.UnaryOp` (objects, `+`, `~`) stay opaque.

The survey of A.7 classifies the 300 helper rows it read as follows
(141 macros, 18 of them single loads that become `obj.LoadField`; 159
externs):

| Visible | Rows | Examples |
|---|---|---|
| boolean checks | 59 | `frame.DefaultEvalFrame`, `frame.EventsPending`, `frame.SelfAbsent`, `frame.RecursionBudget`, and 41 that combine a tag test, a type test and a field compare |
| frame | 29 | `frame.PushExact`, `frame.PushBoundExact`, `frame.PushInit`, `frame.RetireEmpty`, `frame.Deliver`, `frame.Space` |
| feedback readers | 11 | `fb.AdmittedShape`, `fb.AdmittedInstanceSlot`, `fb.AdmittedGlobalModule`, `fb.PolyShape` |
| containers | 7 | list and tuple size and item |
| attribute stores | 5 | `obj.StoreInstanceLocked` and the other slot stores |
| adaptation | 5 | `fb.Tick<K>`, `fb.Backoff<K>`, `fb.Install<K>` |
| iteration steps | 3 | `obj.ListStep`, `obj.TupleStep`, `obj.RangeStep` |
| other | 22 | cell reads and writes, exception-state moves |

The survey's externs are the generic object protocol, which runs Python (64), the
adaptation classifiers and monitoring callbacks (38), dict internals
(18), exception machinery (13), generators (9), string building (8),
allocator internals (6) and import (3).

The survey's visible rows touch these layouts (number of rows): Thread 34, Frame
34, feedback entries 27, Function 25, Type 23, Code 15, List 9.  18 need
`cf.Each`, 6 need `obj.Allocate` besides frame pushes, and 30 call
externs.

**Locked macros.**  The `*Locked` rows are macros with a clause
`locked(v) else <case>`, after `test` and before `c`:
- `v` is an object parameter, and the named case exists and has no
  values.
- The expansion takes the critical section of `v` (nothing in the GIL
  build) and leaves it before each exit.  Where the lock is not taken, the
  macro leaves by the `else` case.
- The body, with its expansions, has no `cf.Check` or miss edge, calls
  nothing that runs Python, polls, switches frames, releases, allocates or
  raises, has no `own.Close` and holds no other locked macro.

### 3.8 Points and ownership

- **Points.**  Each normal and raise edge of an arm ends at a declared
  point, named in `py` (`py.Add.Done`): its frame role, pc role,
  exception role, and its kept, spent and defined homes.  There are 206
  points.  They are the shapes of the states in which a JIT can leave
  compiled code.
- **Ownership** is written with `frame.Use` (borrow a home), `own.Take`
  (move the owner out of a home), `own.TakeRange` (move a range of them into
  an allocation, §3.4), `own.Dup`, and
  `frame.Publish {dst = %v} retire [spent x, old dst, ...] at P`, and
  with `borrows` and `spends` on rows.  `frame.Publish` writes homes,
  then closes the retired owners, so the frame is coherent when a close
  reaches zero.  It is one op rather than stores and closes because its
  order is the contract the snapshot and the finalizer drain rely on,
  and because it names the point.
- Every arm body has three implicit values: `%thread`, `%frame`, and
  `%fb`, the word's feedback entry.

### 3.9 The verifier's rules

| Area | Rule |
|---|---|
| Restart | No `miss` after an action, with an owner outstanding, or with a home changed. |
| Ownership | Every owned value is published, spent or retired exactly once on every path.  `own.TakeRange` spends its source and appears only in a macro that declares `spends` of it.  An interior borrow is not used after a write to its field, or after a release that may drain (§2.5).  A home borrow may cross a release and a `runs_python` call, because writers park the old owner (§2.6). |
| Layouts | Every field binds a C member, checked by static assert with its offset taken from C.  `init` fields are set only by `obj.InitField` before the object escapes, or by leaves whose contract names them.  `dealloc leaf` requires no `V` and no `Own` field; `owns(...)` lists exactly the owned fields.  A `Maybe` value is refused where a value is wanted until `val.Present` consumes it.  A `Head` or guarded word is never stored.  A cast needs a non-empty invariant, and `obj.As` to a view layout needs the view's fact. |
| Field access | An `obj.LoadField` or `obj.StoreField` names a field of the layout that the operand's type proves. |
| Facts | A `test(…) decides` macro's body computes its facts' definitions and nothing more.  Kills are derived from the fields in the definition. |
| Allocation | Every `init` field is set exactly once or named by the allocator's `sets(...)`, and every `V` initialiser is owned.  The failure edge's raise point is generated from the ownership state.  `frame.Allocate` needs a dominating `frame.Space`. |
| Speculation | Every edge is labelled restartable or post-action.  A `miss` is restartable. |
| Effects | A macro's effects are the union of its body's.  An extern's are declared and reviewed.  `runs_python` covers reads, writes, allocation and raising.  `releases(nodrain)` is refused beside `runs_python`, on a binding, and on a macro over an `own.Close`. |
| `cf.Each` | The bound is read before the loop; the body has no exits or reentry, and its ownership balances. |
| Form | One op per statement; every op is named with its dialect; every result has a type. |
| Traces | §6.7 adds the log contract and the inlining rule. |

### 3.10 The front end

The language stays a parsed DSL.  A **reference evaluator** in Python
runs `rop_model` graphs directly, with Python models of the primitives
and the externs called into the build through `ctypes`.  It gives every
arm a differential test against the build on generated operands,
whatever the front end.

The reasons:
- **Half the language is declarations**: effects, cases, feedback,
  facts, points and evidence.  They are the op definitions, like MLIR's
  ODS *(memory)*.  Of the 13.3k lines of `.rop`, 6.5k are arm and macro
  bodies.
- **Linear ownership is the core.**  Block arguments and `frame.Publish`
  show ownership where it happens.  Python syntax suggests
  garbage-collected values and implicit joins, which is the wrong model
  for the part reviewers must check.
- **Executability belongs to the model**, through the evaluator, not to
  the front end.

**One flat model.**  The parsed form is the only form every pass reads.
- An operand is an atom: a name, a number, a boolean, a null, a span
  literal or a field reference.  An operation (`rop_model.Call`) is only
  the value of a `let`, `%x = op operands : T`, and never an operand, so a
  nested operation is its own statement.
- No pass folds a single-use temporary back into its consumer; the checker,
  the facts, the lowering and the evaluator read the statements as written.
- The printer prints the model as it is, and
  `parse(print(parse(f))) == parse(f)`.  Comments round-trip with their
  nodes and do not take part in equality.
- The verifier grants a test's facts through the `let` that computes it.

**Alternatives considered.**
- *Restricted Python read with `ast`* (RPython, Numba and Triton style).
  It is best for straight-line logic.  But joins become variables
  assigned in branches, so the owner state at a join is implicit.  61 of
  314 graphs have a block with two or more incoming edges.  It would win
  only if property-based fuzzing of arms in Python became the central
  test strategy.
- *A staged builder in Python* (CSA style): the reviewed artifact becomes
  the program that builds the graph.  V8 moved from CSA to Torque, a
  parsed language, for readability *(memory)*.
- *Nested-expression bodies with a printed SSA view*: calls nest inside
  arguments, and a tool prints one op per line for review.  The text
  reviewers read and the text that lowers would differ, which is the
  confusion between levels that the dialect names exist to remove.
- *V8-style first-class check ops* (`obj.CheckType` as a primitive with
  its own lowering, expanded in a later pass): each check would be stated
  twice, as an op and as its lowering, and CSE would not see its loads
  until the later pass.  A `test` macro gives the named line in dumps
  and the expanded loads to the optimizer.
- Precedents *(memory)*: PyPy's trace operations are the interpreter's
  low-level operations by name (`getfield_gc`, `int_add_ovf`).  MLIR
  names levels by dialect, lowers progressively and keeps provenance in
  `loc`; StableHLO's composite op carries a name and a decomposition, as
  a macro does.  V8 names its simplified operators, but its interpreter
  builtins and its optimizer state each builtin's meaning separately.

### 3.11 Examples

These arms are used again in §4.4 and §6.  Literals (`1`, `None`,
`ATTR_SHAPE`) are immediate operands.

```
arm py.Add.Int inline over(locals: TLL, TTL; rest)
  effects(writes(Frame.slots), allocates, releases on (dst))
  exits(next, miss)
  ensures(next: obj.IsExact(dst, int))
{
^entry:
  %l = frame.Use x : B
  %r = frame.Use y : B
  %both = val.BothInlineInt %l, %r : Bool
  cf.Check %both
  %a = val.IntScaled %l : Scaled51
  %b = val.IntScaled %r : Scaled51
  arith.AddChecked %a, %b -> fits ^Fits, cold overflow ^Overflow
^Fits(%s: Scaled51):
  %z = val.FromIntScaled %s : O
  cf.Goto ^Finish(%z)
^Overflow(%full: I64):
  %big = arith.BoxI64 %full : O          // allocates: implicit failure edge
  cf.Goto ^Finish(%big)
^Finish(%sum: O):
  frame.Publish {dst = %sum} retire [spent y, spent x, old dst] at py.Add.Done
  cf.Exit next
}
```

```
macro fb.AdmittedShape(%f: Fb<Attr>) cases(hit(%r: Recipe<Attr>), absent())
  feedback(read(entry.kind), read(entry.type_version), read(entry.shape), read(entry.offset))
{
^entry:
  %k = fb.Load %f, kind : U8
  %is = arith.Eq %k, ATTR_SHAPE : Bool
  cf.Branch %is -> ^Hit, ^Absent
^Hit:
  %r = fb.Recipe %f : Recipe<Attr>
  cf.Exit hit(%r)
^Absent:
  cf.Exit absent()
}

macro obj.TypeIs(%o: Obj, %r: Recipe<Attr>) -> Bool  test
{
^entry:
  %t = obj.LoadField %o, Object.type : Ptr<Type>
  %v = obj.LoadField %t, Type.version : U32
  %want = fb.Load %r, type_version : U32
  %eq = arith.Eq %v, %want : Bool
  cf.Exit %eq
}

macro obj.ShapeIs(%o: Obj, %r: Recipe<Attr>) -> Bool  requires(obj.TypeIs(o, r))  test
{
^entry:
  %iv = obj.InlineValues %o : Obj<InlineValues>
  %s = obj.LoadField %iv, InlineValues.shape : U8
  %want = fb.Load %r, shape : U8
  %eq = arith.Eq %s, %want : Bool
  cf.Exit %eq
}

arm py.GetAttr.Shape inline over(locals: TL; rest) entry(shape)
  effects(reads(Type.version, InlineValues.shape, InlineValues.values),
          writes(Frame.slots), releases on (dst))
  feedback(read(entry.kind), read(entry.type_version), read(entry.shape), read(entry.offset))
  exits(next, miss)
{
^entry:
  fb.AdmittedShape %fb -> hit ^Check, absent ^Miss
^Check(%r: Recipe<Attr>):
  %v = frame.Use obj : B
  %isobj = val.IsObject %v : Bool
  cf.Check %isobj
  %o = val.AsObject %v : Obj
  %tv = obj.TypeIs %o, %r : Bool
  cf.Check %tv
  %sh = obj.ShapeIs %o, %r : Bool
  cf.Check %sh
  %iv = obj.InlineValues %o : Obj<InlineValues>
  %k = fb.Load %r, offset : Size
  %x = obj.LoadField %iv, InlineValues.values[%k] : B
  %result = own.Dup %x : O
  frame.Publish {dst = %result} retire [spent obj, old dst] at py.GetAttr.Done
  cf.Exit next
^Miss:
  cf.Miss
}
```

```
macro obj.ListStep(%it: Obj<List>, %c: B) cases(item(%v: O, %next: O), end(%v: O))
  effects(reads(List.size, List.items))
  requires(val.IsTaggedIndex(c))
{
^entry:
  %i = val.UntagIndex %c : Size
  %n = obj.LoadField %it, List.size : Size
  %in = arith.LtU %i, %n : Bool
  cf.Branch %in -> ^Item, ^End
^Item:
  %items = obj.LoadField %it, List.items : Ptr<Array<V>>
  %x = obj.LoadField %items, Array.items[%i] : B
  %v = own.Dup %x : O
  %i1 = arith.Add %i, 1 : Size
  %nc = val.TagIndex %i1 : O
  cf.Exit item(%v, %nc)
^End:
  cf.Exit end(None)
}

arm py.ForIter.List inline
  effects(reads(List.size, List.items), writes(Frame.slots), releases on (item))
  exits(next, branch, miss)
{
^entry:
  %r = frame.Use pair.receiver : B
  %ok = obj.IsExact %r, list : Bool
  cf.Check %ok
  %l = obj.As %r, List : Obj<List>
  %c = frame.Use pair.cursor : B
  obj.ListStep %l, %c -> item ^Item, end ^Exhausted
^Item(%iv: O, %nc: O):
  frame.Publish {item = %iv, pair.cursor = %nc} retire [old item, old pair.cursor] at py.ForIter.Stepped
  cf.Exit next
^Exhausted(%ev: O):
  frame.Publish {} retire [spent pair, owned %ev] at py.ForIter.Exhausted
  cf.Exit branch(done)
}
```

```
macro frame.PushExact(%t: Thread, %f: Frame, fn: Src, a: Args, %fb: Fb<Call>)
  -> NewFrame
  effects(reads(Callee.nslots, Callee.first, Callee.operands),
          writes(Thread.datastack_top, Thread.datastack_limit, Frame.slots,
                 Frame.executable, Frame.globals, Frame.builtins))
  feedback(read(entry.callee))
  spends(fn, a)
  requires(obj.IsExact(fn, function), frame.Space(t, fb))
{
^entry:
  %ce = fb.Load %fb, callee : Obj<Callee>
  %n = obj.LoadField %ce, Callee.nslots : U16
  %func = own.Take fn : O
  %c = frame.Allocate %t, %n : NewFrame
  obj.InitField %c, Frame.previous, %f
  obj.InitField %c, Frame.funcobj, %func
  obj.InitField %c, Frame.locals, 0
  obj.InitField %c, Frame.frame_obj, 0
  %first = obj.LoadField %ce, Callee.first : U8
  %count = obj.LoadField %ce, Callee.operands : U16
  own.TakeRange %c, Frame.slots[0], a[%first], %count
  frame.FrameExecInit %c, %ce : Unit
  cf.Exit %c
}

arm py.Call.Exact split
  effects(runs_python, switches_frame)
  feedback(read(entry.func_version), read(entry.callee))
  exits(enter, miss)
{
^entry outline:
  %d = frame.DefaultEvalFrame %thread : Bool
  cf.Check %d
  %fn = frame.Use fn : B
  %ver = obj.FunctionVersion %fn, %fb : Bool
  cf.Check %ver
  %pos = frame.ExactPositional %frame, args, %fb : Bool
  cf.Check %pos
  %sp = frame.Space %thread, %fb : Bool
  cf.Check %sp
  %c = frame.PushExact %thread, %frame, fn, args, %fb : NewFrame
  frame.Enter %c resume py.Call.Returned
}
```

All 25 sites that enter a frame in place (`frame.Enter`) have
`py.Call.Exact`'s form: checks, a `frame.Push*` macro over
`frame.Allocate`, `obj.InitField` and `own.TakeRange`, then `frame.Enter`.
Keyword binding and star unpacking are externs inside the macro.

## 4. The IR

### 4.1 Levels and names

The runtime has five levels of code.  Each level is a set of
**dialects**, and every operation is named with its dialect, in the
document as in tools: `py.GetAttr`, `obj.LoadField`, `trace.Guard`.  A
name never belongs to two levels.

| Level | Dialects | What it is | Run or consumed by | Example |
|---|---|---|---|---|
| Transport | `stack` | upstream stack bytecode with pinned opcode numbers | stored in `co_code` and `.pyc`; read only by the word builder | `stack.LOAD_ATTR` |
| Instructions | `py` | register instructions: families, their arms, their points, and the words of a code object | the interpreter, the observing evaluator (and the recorder in it), the baseline JIT; traces name them only as provenance | family `py.GetAttr`, arm `py.GetAttr.Shape`, point `py.GetAttr.Done` |
| Bodies | `val`, `arith`, `obj`, `own`, `frame`, `fb`, `call`, `cf` | the operations that arm and macro bodies are written in, and that the trace IR is made of | the generator, which prints C for the interpreter and the stencils; the trace compiler and optimizer | `obj.LoadField %iv, InlineValues.values[%k]` |
| Trace only | `trace` | snapshots, guards, loop structure, flushes, residual calls, links and exits | the trace optimizer and backend | `trace.Guard %t #s1` |
| Machine | `x64` | instructions the backend emits | the CPU | `x64.Jo` |

**Text conventions.**
- Dialects are lowercase.  Op names are CamelCase, as family names and
  V8's operators are.  A row written `type_is` in snake case is named
  `obj.TypeIs`; its dialect is the layout family it reads (Thread and
  Frame: `frame`; feedback: `fb`; objects: `obj`; tags only: `val`;
  unboxed numbers: `arith`).
- Values are `%name`, blocks `^Name`, externs `dialect.Name` (each binds one
  C symbol), snapshots `#sN`, words `wN`.
- Every result has a type after a colon, and the type carries
  ownership: `B` (borrowed), `O` (owned), `Obj<L>`, `Scaled51`, `F64`,
  `Bool`, `Size`, `Recipe<Attr>`, `NewFrame`.

**`py.GetAttr` is not `obj.LoadField`.**
- `py.GetAttr` is an instruction family: Python's `o.name`, with the
  language's whole meaning (MRO lookup, descriptors, `__getattr__`),
  a feedback entry and adaptation.  A code object holds words of it.
  Its arms are specializations: `py.GetAttr.Shape` for an instance
  attribute in inline values, `py.GetAttr.Generic` for anything.
- `obj.LoadField` reads one declared field of a layout at a fixed
  offset, given a fact that proves the layout.  It does no lookup,
  cannot raise and never runs Python.  It is one machine load.
- `py.GetAttr.Shape`'s body is about a dozen body operations, one of
  which is `obj.LoadField %iv, InlineValues.values[%k]` (§3.11).
  `py.GetAttr.Generic`'s body is essentially one `obj.ValueGetattr`.
- The same split is V8's `JSLoadNamed` against `LoadField` *(memory)*.
  Here the upper level is the bytecode that every tier runs, and the
  lower level is what its bodies are written in.

### 4.2 Instructions and feedback (`py`)

**Words.**  Code runs as `py` words: each word names a handler (the arm
installed for it) and its operand homes, which are frame slots.
`co_code` and `.pyc` files keep `stack` bytecode.  The word builder
builds `py` words from it per code, and handler ids are internal.

**Feedback.**  Each word that adapts owns a feedback entry with a
declared schema (`Fb<Attr>`, `Fb<Call>`, `Fb<Binary>`, ...):

| V8 feedback *(memory)* | Ours |
|---|---|
| Property IC: up to 4 maps and handlers, then megamorphic | `Fb<Attr>`: one recipe (type version, shape or keys version, offset or index, descriptor, class value), or a polymorphic table of 2-4 rows |
| Binary-op and compare hints | the installed arm (`py.Add.Int`, `py.Add.Float`, `py.Add.Text`, `py.Add.Generic`) and `Fb<Binary>.kind` |
| Call IC: target and count | `Fb<Call>`: the function version and callee facts at exact sites, and at generic sites (`py.Call.Generic`, `py.CallKw.Generic`) the callable's identity or function version with a saturating count |
| Branch feedback | none, in either system |
| Allocation sites | none: there are no elements kinds and no moving collector |

- The specializer's lattice is V8's IC state machine *(memory)*, with
  the state stored as the installed arm: an arm per admitted state, and
  `again` on a change.
- Every read of feedback is a declared `fb.Load` of a field of the
  entry's layout.  So feedback is usable as compile-time input: a JIT
  folds `fb.Load` to a constant, and the guards on the object keep the
  code sound when the entry changes.
- The interpreter and the baseline copies fill the same feedback, so
  there is one profile, as Ignition and Sparkplug share one feedback
  vector *(memory)*.

**Alternatives considered.**  A type set at generic binary-op sites, and
per-shape slot kinds, would help a method tier.  Each costs a store on a
slow path or an attribute store, and traces get the same information
from their path log (§6.2).

### 4.3 The body dialects

Arm bodies, macro bodies, trace templates and traces use one set of body
operations.  Each **primitive** operation has exactly two lowerings:
- a **C lowering**, printed into the arm's C function.  The interpreter
  runs that function, and the baseline stencils are compiled from it.
- a **trace lowering**.  For almost every op it is the identity: the op
  appears in the trace as written, and the backend has one machine
  lowering for it.  The exceptions are the `cf` ops and `frame.Use` and
  `frame.Publish`, whose trace lowerings are stated below.

**Macros** are composite ops defined in `.rop` in some body dialect
(`obj.TypeIs`, `obj.ListStep`, `frame.PushExact`).  Both lowerings expand
them.  **Externs** are named uses (`arith.BoxFloat %z`) in every level, so an
opaque call is visible at its site.

`val`: tag tests and conversions of `PyValue` words.

| Op | C lowering | Trace and machine |
|---|---|---|
| `val.IsObject %v : Bool` | `PyValue_IsPointerSpace` | identity; `test` of the tag bits |
| `val.IsInlineInt`, `val.IsInlineFloat`, `val.IsTaggedIndex`, `val.BothInlineInt` | the `PyValue_Is*` tests | identity; one compare |
| `val.AsObject %v : Obj` (requires `val.IsObject`) | `PyValue_AsKnownObjectBorrow` | identity; nothing |
| `val.IntScaled %v : Scaled51`, `val.FromIntScaled %s : O` | `_PyValue_IntScaled`, `_PyValue_FromIntScaled` | identity; `shl`, and `shr` with `or` |
| `val.AsDouble %v : F64` | `PyValue_NumberAsDouble` | identity; by `%v`'s facts: a decode, a conversion, or both with a branch (§4.6) |
| `val.DoubleWord %z : O` (requires `val.NotNaN(z)`) | `PyValue_FromDoubleNotNaN` | identity; `movq` and an offset |
| `val.FloatWord %d -> fits ^A(%w), cold nan ^B` | `_PyValue_FloatWord` | identity; an add and a compare, the cold edge a guard |
| `val.UntagIndex %c : Size`, `val.TagIndex %i : O` | the index tag macros | identity; `and`, `or` |
| `val.Same %a, %b : Bool` | `PyValue_Is` | identity; `cmp` |

`arith`: unboxed integer and double operations.

| Op | C lowering | Trace and machine |
|---|---|---|
| `arith.AddChecked %a, %b -> fits ^A(%s), cold overflow ^B(%w)`, and `SubChecked`, `MulChecked`, `NegChecked` | `_PyValue_AddCheckedScaled` (`__builtin_add_overflow`) | identity; `add`, `jo` to a guard |
| `arith.Add`, `Sub`, `Mul`, `And`, `Or`, `Xor`, `Shl`, `Shr` | C operators | identity; one instruction |
| `arith.AddF`, `SubF`, `MulF`, `DivF` | C operators on `double` | identity; `addsd` and its kind |
| `arith.SubDoubles`, `MulDoubles`, `DivDoubles`, `NegDouble`, `EqDoubles`, `LtDoubles`, `LeDoubles`, `DoubleNonzero`, `IntToDouble` | C operators on `double` | identity; one instruction or two, with the zero case of `DivDoubles` a guard |
| `arith.LshiftChecked`, `RshiftScaled`, `FloorDivChecked`, `ModScaled` | the checked C expressions of §3.7 | identity; a call of the C lowering |
| `arith.Eq`, `Ne`, `Lt`, `Le`, `LtU`, `CmpF` | C compares; `Lt` and `Le` are signed, `LtU` unsigned | identity; `cmp` or `ucomisd`, fused into the guard or branch |

`obj`: layouts, fields and allocation (§3.1-§3.3).

| Op | C lowering | Trace and machine |
|---|---|---|
| `obj.LoadField %o, L.f[%i] : T` | a member read through the C struct `L` binds | identity; one `mov` |
| `obj.StoreField %o, L.f[%i], %v : O` | a member write; for a `V` field it yields the old owner | identity; `mov`s |
| `obj.As %v, L : Obj<L>` (requires a fact that maps to `L`) | nothing: a typed view | nothing |
| `obj.AddressAt %o, %n : Obj<L>` | `(char *)o + n` | identity; `lea`, or folded into the users' addressing |
| `obj.ManagedDict %o : Obj<Dict>` | `_PyObject_GetManagedDict` | the `ManagedDictPointer` word before the object: `lea` and a load |
| `obj.InlineValues %o : Obj<InlineValues>` (a macro) | `obj.LoadField %o, Object.type`, `obj.LoadField Type.basicsize`, `obj.AddressAt`: what `_PyObject_InlineValues` computes | expanded.  Under `obj.TypeIs(o, v)` both loads fold: a valid version tag names one type, and `Type.basicsize` is an `init` field, so the result is `obj.AddressAt %o, k` with that type's constant `k` |
| `obj.Allocate L, %n : O` | the layout's allocator, with the implicit cold failure edge (§2.4) | identity; an out-of-line call and a null test; removable by sinking |
| `obj.InitField %o, L.f[%i], %v` | a member write before the object escapes | identity; `mov` |
| `obj.Lock %v`, `obj.Unlock %v` (emitted by the expansion of a `locked(v) else <case>` macro, §3.7) | a critical section in the free-threaded build, nothing in the GIL build | not traced (§6.12) |
| macros: `obj.TypeIs`, `obj.ShapeIs`, `obj.IsExact`, `obj.FunctionVersion`, `obj.ListStep`, `obj.TupleStep`, `obj.RangeStep`, ... | expanded | expanded; printed collapsed (§4.4) |

`own`: reference counts.

| Op | C lowering | Trace and machine |
|---|---|---|
| `own.Dup %v : O` | `PyValue_Dup`: increment if counted | identity; a tag test and an increment, removed for uncounted kinds |
| `own.Close %v` | a primitive statement that consumes the owner and declares `releases`: decrement, and at zero the deallocator, with the drain of the finalizer queue (`_PyValue_XCloseDraining`) | identity; decrement, and at zero a cold call to the C deallocator and the finalizer-queue test (§6.5) |
| `own.Take %h : O` | nothing: it moves the owner out of a home | nothing; the slot map records the move |
| `own.Evict %h : O` | moves the owner out of a home, a local too, and leaves the home vacant | the `EVICT` template op: the slot map records the move and the vacant home |
| `own.TakeRange %o, L.f[%d], a[%first], %n` | `_PyRop_TakeRange` for an `Args` operand, `_PyEval_rop_take_items` for a span (§3.4) | a loop of `own.Take` and `obj.InitField`, unrolled for a constant count |

`frame`: homes, publishing, frames.

| Op | C lowering | Trace lowering |
|---|---|---|
| `frame.Use x : B` | a read of the home `x` | the slot map's value for `x`; on the first read, `obj.LoadField %f, Frame.slots[x]` and a kind guard |
| `frame.Publish {dst = %z} retire [spent x, old dst] at P` | the home stores, then the closes in order; a close that reaches zero leaves through `close_dispatch` | slot-map writes marked dirty, then `own.Close` of each retired owner; P is the state a snapshot after the word names |
| `frame.Allocate %t, %n : NewFrame` | a bump of the thread's arena pointer, made infallible by a dominating `frame.Space` check | identity; removable by sinking (virtual frames) |
| `frame.Slot <def>` | the constant slot index of the home `<def>` | the constant |
| `frame.EnterLinks %t, %f, %c, %slot, %next` (a macro, §2.2) | the link stores and the budget debit | expanded |
| `frame.Enter %c resume P` | a tail call to the callee's first word | identity: an inlined entry, or a residual call through the family's generic arm (`call.Native`, §6.6) |
| `frame.Departed %f : DeadFrame` | the same pointer as a `DeadFrame`; `IR_DEPARTED` fires the DTrace return probe and the unit's departure mark | a view: the value is the frame's.  The creation of a `DeadFrame` is the departure mark |
| `frame.Leave` | the return path of `py.Return.*` | identity |
| `frame.Disturbed %f : Bool` | a read of the frame's `disturbed` bit | identity |
| macros: `frame.PushExact` and every `frame.Push*`, `frame.Space`, `frame.ExactPositional`, `frame.DefaultEvalFrame`, `frame.RetireEmpty`, `frame.Deliver`, `frame.Depart` | expanded | expanded |

`fb`: feedback.

| Op | C lowering | Trace lowering |
|---|---|---|
| `fb.Load %fb, field : T` | a read of the entry's field | folded to the constant read at compile time |
| `fb.Recipe %fb : Recipe<K>` | nothing: a typed view of the entry's recipe fields | nothing |
| macros: `fb.AdmittedShape`, `fb.AdmittedInstanceSlot`, `fb.AdmittedGlobalModule`, `fb.PolyShape`, ... | expanded | expanded, then folded |

`call`: opaque calls.

| Op | C lowering | Trace and machine |
|---|---|---|
| `extern dialect.Name %a, ... [-> cases]` | a C call in the extern's convention (`as bool`, `as value_or_null`, ...), its cases decoded from the return | identity; a SysV call.  With `runs_python`, it is wrapped in `trace.Flush` and a `frame.Disturbed` guard (§6.5) |

`cf`: control.  An op with cases, a macro with cases, and `cf.Branch` are
terminators whose successors carry a frequency (`likely`, normal or
`cold`).

| Op | C lowering | Trace lowering |
|---|---|---|
| `cf.Check %t` | `if (!t) goto miss`, marked unlikely | `trace.Guard %t` resuming before the word |
| `cf.Branch %t -> ^A(...), ^B(...)` and case successors on any op | `if` or `switch`, cold blocks out of line | the logged edge is followed; each edge not taken becomes `trace.Guard` (§6.4).  On a primitive the guard is fused: `arith.AddChecked %a, %b #s0` |
| `cf.Match %e -> M1 ^A, cold M2 ^B, ..., other ^C` | an `if` chain, or a `switch` for two or more member tests of one value | the same chain of `arith.Eq` and `cf.Branch`, folded when `%e` is constant |
| `cf.Goto ^B(%x)` | a C `goto`, block arguments as locals | nothing: block arguments are substituted |
| `cf.Each %k = %lo to %hi { ... }` | a C `for` loop | unrolled when the bound is a constant up to 16, else an out-of-line copy called as an extern |
| `cf.Exit next`, `cf.Exit branch(done)` in an arm | a tail call to the next word | the word ends; compilation goes on with the next word's template |
| `cf.Exit hit(%r)` in a macro | leaves through that case to the caller's successor | the same, inside the expansion |
| `cf.Miss` | a tail call to the family's generic arm | none: every edge to it is guarded |
| `cf.Raise P, %e` | sets the exception, then `process_error` | `trace.Exit` at raise point P |

`trace`: operations only traces have.

| Op | Meaning |
|---|---|
| `#s = trace.Snapshot before wN \| at P \| raise P` | the interpreter state an exit restores: frames, dirty homes with owners, releases (§6.5) |
| `trace.Guard %t #s` | leave through snapshot `#s` unless `%t` |
| `trace.Loop`, `trace.Phi` | the loop header and its carried values |
| `trace.PollGuard #s` | the eval-breaker test at backedges and inlined frame starts |
| `trace.Flush #s` | store dirty homes before a call: all frames' and `instr_ptr` before a call into Python, a window's before a `FRAME` call, the innermost frame's before an inlined retirement |
| `trace.CStackOk : Bool` | the C-stack margin test before a residual call (`call.Native`, §6.6) |
| `trace.Link`, `trace.Exit #s` | jump to another trace; leave through the generic exit |

**`cf.Match`.**  `cf.Match %e -> M1 ^A, M2 ^A, M3 ^B, ..., other ^C` is a
terminator on an enum value.
- The checker requires an enum operand, members of that enum, each at
  most once, and `other` unless the list is exhaustive.  A member may be
  marked `cold`.
- The checker lowers it to a chain of `arith.Eq` and `cf.Branch`, so the
  verifier, the C lowering, the templates and the reference evaluator see
  only ops they already know.
- `rop_expand.flatten` folds a branch whose condition compares two enum
  constants, and passes a constant block argument into a block with one
  predecessor.  A match on a constant, or on a macro's constant result
  (`arith.RelationOf TEST_LT`), leaves only its member's statements.
- The C lowering emits a chain of two or more member tests of one value as
  a C `switch`, which the C compiler makes a jump table or a bit test.  An
  `if` chain is threaded into the tests around it and stays a chain of
  compares.

**`inverse(...)`.**  A row of one operand declares the producers whose
results it undoes, after its `test(...)`:
- `inverse(P)`: R(P(v)) is v.
- `inverse(P.case)`: P's case `case` gave the value.
- `inverse(P -> Q)`: R(P(v)) is Q(v).

The checker requires R, P and Q to be rows of one operand without effects,
P's result (or the case's one payload) to be R's operand, and v's type (or
Q's scalar result) to be R's result.  The generator writes the clauses into
`_PyTraceOpInfo.inverses`, and the fold pass applies them (§6.8).  Declared:
- `val.IntScaled inverse(val.FromIntScaled)`;
- `val.AsDouble inverse(val.FloatWord.hit, val.DoubleWord,
  val.FromIntScaled -> arith.IntToDouble)`;
- `val.UntagIndex inverse(val.TagIndex)`.

`val.BoolIsTrue` of `val.TruthObject` is not declared: it is the picked
Bool only when the inversion flag is the constant false, which the clause
cannot state.

**`sufficient(...)`.**  After `test(...)`, a row lists the fact sets that
make it true, one `sufficient(f1, …, fn)` clause per set (§3.2).  The last
set carries `decides`:

```
pure extern val.FloatOperands(%a: B, %b: B) -> Bool
  test(val.IsInlineNumber(a), val.IsInlineNumber(b))
  sufficient(val.IsInlineFloat(a), val.IsInlineNumber(b))
  sufficient(val.IsInlineNumber(a), val.IsInlineFloat(b)) decides
```

`val.FloatOperands` of a `val.FloatWord` result folds to true when the
other operand is an inline number.  The generator writes the sets into the
op table.

**`adapts(...)`.**  A macro or extern that only adapts feedback declares its
role (§6.3):
- `adapts(quiet: <case>)` on an adaptation macro: the case that leaves
  the feedback alone, which must be a case with no payload and not
  `cold`;
- `adapts(counter)` on an extern that touches only a counter (`fb.Tick`,
  `fb.Backoff`).

The checker refuses a declaration the body contradicts, and a macro that
writes feedback in the shape of an adaptation without one.

A body may use every op except the `trace` ops.  A trace contains no
`cf` op, `frame.Use` or `frame.Publish`: they lower as the tables state.
Everything else is shared, by name.

### 4.4 Lowering, provenance and dumps

- **One lowering step each way.**  A body lowers to C by printing each op
  with its C lowering and expanding macros.  A body lowers to trace IR
  by expanding macros and applying each op's trace lowering, which is
  the identity outside `cf`, `frame.Use` and `frame.Publish`.  There is
  no second set of operations to translate into, and no restatement of
  any op's meaning in the optimizer.
- **Provenance.**  Every trace op carries a location: the word it came
  from (`w14 py.GetAttr.Shape`) and the chain of macros it was expanded
  from (`obj.TypeIs`), as MLIR's `loc` does *(memory)*.  Snapshots name
  `py` words and points.  Facts are named by the macro that tests them:
  the fact behind a guard on `obj.TypeIs %o, 1234` is
  `obj.TypeIs(%o, 1234)`.
- **Dumps.**  `-X trace_dump` prints a macro collapsed, as one named line
  with its result, the way V8 prints `CheckMaps` *(memory)*.  A guard
  whose test has no other use prints the test inside the guard:
  `trace.Guard obj.TypeIs(%2, 1234) #s1`.  `-X trace_dump=full` prints
  every expanded op with its provenance.  Optimization works on the
  expansion: a pass that removes every op of a macro removes its line.

**From body to trace: `py.GetAttr.Shape`.**  The word is `w14`, its
feedback recipe is {type version 1234, shape 3, offset 2}, `obj` is read
from the frame for the first time, and the next word logged `dst` as an
inline float.  The trace, collapsed:

```
#s1 = trace.Snapshot before w14 py.GetAttr.Shape
%1  = obj.LoadField %f0, Frame.slots[obj] : B
      trace.Guard val.IsObject(%1) #s1
%2  = val.AsObject %1 : Obj
      trace.Guard obj.TypeIs(%2, 1234) #s1
      trace.Guard obj.ShapeIs(%2, 3) #s1
%3  = obj.AddressAt %2, 16 : Obj<InlineValues>
%4  = obj.LoadField %3, InlineValues.values[2] : B
      trace.Guard val.IsInlineFloat(%4) #s1
      ; home f0.dst = %4, dirty
%5  = obj.LoadField %f0, Frame.slots[dst] : O
      own.Close %5
```

| Body statement (§3.11) | Trace | How |
|---|---|---|
| `fb.AdmittedShape %fb -> hit ^Check, absent ^Miss` | — | expanded; its `fb.Load`s fold to the recipe constants, its `arith.Eq` folds to true, and the branch folds: no guard, because the checks on the object keep the constants sound |
| `%v = frame.Use obj` | `%1 = obj.LoadField %f0, Frame.slots[obj]` | the first read of a home; later reads in the trace reuse `%1` |
| `%isobj = val.IsObject %v` and `cf.Check %isobj` | `trace.Guard val.IsObject(%1) #s1` | identity, then `cf.Check` becomes a guard; restartable, so it resumes before the word |
| `%o = val.AsObject %v` | `%2 = val.AsObject %1` | identity; no machine code |
| `%tv = obj.TypeIs %o, %r` and `cf.Check %tv` | `trace.Guard obj.TypeIs(%2, 1234) #s1` | the macro expands to two `obj.LoadField`s and an `arith.Eq`; its `fb.Load` folds to 1234; printed collapsed |
| `%sh = obj.ShapeIs %o, %r` and `cf.Check %sh` | `trace.Guard obj.ShapeIs(%2, 3) #s1` | the same; its `obj.InlineValues` is shared with the next line by CSE |
| `%iv = obj.InlineValues %o` | `%3 = obj.AddressAt %2, 16` | the macro's loads of `Object.type` and `Type.basicsize` fold under the type guard; 16 is type 1234's `tp_basicsize` for a plain class |
| `%k = fb.Load %r, offset` | — | folded to 2 |
| `%x = obj.LoadField %iv, InlineValues.values[%k]` | `%4 = obj.LoadField %3, InlineValues.values[2]` | identity, with a constant index |
| — | `trace.Guard val.IsInlineFloat(%4) #s1` | added from the log: the consumer's logged kind, guarded at the load.  Nothing visible has happened, so it resumes before the word |
| `%result = own.Dup %x` | — | `own.Dup` of an inline float does nothing: removed by refcount elision |
| `frame.Publish {dst = %result} retire [spent obj, old dst] at py.GetAttr.Done` | the slot-map write, `%5`, `own.Close %5` | the home is written in the slot map only; the old owner of `dst` is loaded (or taken from the slot map) and closed.  `spent obj` closes nothing in the local variant; for a temporary it is `own.Close %1` |
| `cf.Exit next` | — | the word ends; compilation goes on with the next word |
| `^Miss: cf.Miss` | — | unreachable: every edge to it is a guard |

The full dump (`-X trace_dump=full`) of the same lines is in §6.9.

### 4.5 Alignment with LuaJIT and V8

| Ours | LuaJIT IR *(memory)* | V8 simplified operators *(memory)* |
|---|---|---|
| `obj.TypeIs` (`obj.LoadField Object.type`, `obj.LoadField Type.version`, `arith.Eq`, `trace.Guard`) | `FLOAD` of a metatable or type tag, then an `EQ` guard | `CheckMaps` |
| `obj.ShapeIs` (`obj.LoadField InlineValues.shape`, `arith.Eq`, `trace.Guard`) | — (tables have no shapes) | `CheckMaps` (a map covers shape) |
| `obj.LoadField InlineValues.values[k]` | `HREFK` + `HLOAD` (a constant-key hash slot) | `LoadField(FieldAccess)` |
| `obj.StoreField InlineValues.values[k]` | `HREFK` + `HSTORE` | `StoreField` |
| `obj.LoadField List.size`, `List.items`, `Array.items[i]` | `FLOAD IRFL_TAB_ASIZE`, `FLOAD IRFL_TAB_ARRAY`, `AREF` + `ALOAD` | `LoadField(length)`, `LoadField(elements)`, `LoadElement` |
| `obj.StoreField Array.items[i]` | `AREF` + `ASTORE` | `StoreElement` |
| `arith.LtU` + `trace.Guard` in `obj.ListStep` | `ABC` (array bounds check) | `CheckBounds` |
| `obj.Allocate Tuple` + `obj.InitField` | `TNEW`/`TDUP` + stores | `Allocate` + `StoreField` (`AllocateRaw` after lowering) |
| `frame.Allocate` | frame slots above `BASE`, no allocation | — (frames are machine frames; inlining builds FrameState) |
| `val.IsObject`, `val.IsInlineInt` + `trace.Guard` | type-checked `SLOAD`, `ULOAD`; guards on `IRT_*` | `CheckSmi`, `CheckHeapObject` |
| `val.IntScaled`, `arith.AddChecked` + `trace.Guard` | `ADDOV` (overflow-checked add) | `CheckedInt32Add` |
| an extern use | `CALLN`, `CALLL`, `CALLS` | `Call` with `CallDescriptor`; `JSCall` for unknown code |
| residual call (`call.Native` after `trace.CStackOk`) | — (LuaJIT aborts; PyPy's `call_assembler`) | `JSCall` |
| `own.Dup`, `own.Close` | — (GC) | — (GC) |
| `fb.Load` folded + `trace.Guard` | — | a feedback-driven constant with a dependency or check |
| `trace.Snapshot` | `SNAP` | `FrameState` + `Checkpoint` |
| `py.GetAttr`, `py.Add` (words) | bytecodes `TGETS`, `ADDVV` | bytecodes, and `JSLoadNamed`, `JSAdd` in the graph |

V8 lowers its simplified operators again (`LoadField` to a machine
load), and states each builtin twice: once for the interpreter, again as
graph reductions for the optimizer.  LuaJIT's IR, like the body
dialects, is the level the backend consumes, but its interpreter is
hand-written assembly with no shared statement.

### 4.6 Value kinds in compiled code

| Kind | Machine form | Fact |
|---|---|---|
| inline int | GPR, as the word or as `Scaled51` | `val.IsInlineInt` |
| inline float | XMM as a double; boxed back by one subtraction | `val.IsInlineFloat`; a double home is inline float where `val.NotNaN` holds |
| tagged index | GPR as `Size` | `val.IsTaggedIndex` |
| object, exact builtin type T | GPR | `obj.IsExact(T)`, layout `L(T)` |
| object, heap type | GPR | `obj.TypeIs(o, version)` |

**Reps are declared.**  Every trace value has one rep: `WORD`, `PTR`,
`I64`, `SCALED` (an int51 shifted by 13), `SIZE`, `F64` or `BOOL`.  An
op's operand and result reps are the types of its `.rop` signature,
written into the op table.  An instruction's rep is its op's declared
result rep: the followed case's payload, or a field op's field rep.  Ops
of rep `ANY` (the builtins, `own.Dup`, `trace.Phi`) take their operand's
rep, and `trace.Const` states its rep.

**The rep table** (`_PyTraceIR_RepInfo`, `trace_ir.c`) has one row per
unboxed rep: the restore action of a snapshot home, the box that makes
the word, the unbox that reads it, and the word kind:

| Rep | Restore | Box | Unbox | Word kind |
|---|---|---|---|---|
| `SCALED` | `INT` | `val.FromIntScaled` | `val.IntScaled` | inline int |
| `F64` | `DOUBLE` | `val.DoubleWord` (requires `val.NotNaN`) | `val.AsDouble` | inline float |
| `SIZE` | `INDEX` | `val.TagIndex` | `val.UntagIndex` | tagged index |

Each unbox declares `inverse(box)` (§4.3).  `val.DoubleWord` is
`PyValue_FromDoubleNotNaN`, the box of a double that cannot be NaN.  It is
a change of representation, not arithmetic.  `val.FloatWord` stays the
checked conversion of a double that may be NaN.  The exit's `DOUBLE`
restore runs `PyValue_FromDouble`, which cannot fail: a NaN is one of
the two immortal floats (§6.5).  A test
checks each row against the op table: the box's operand and the unbox's
result are the rep, the unbox declares the inverse, and the restore is the
C that the exit runs.  There is no `BOOL` row: the tags log no bool kind (§8.1).

**The verifier checks the reps** (pass 7, and each pass in an assert
build):
- an operand's rep is its op's declared operand rep;
- an instruction's rep is its op's declared result rep (`trace.Const`,
  args and phis excepted);
- a phi's entry and back values have the phi's rep, and a double phi's
  entry and back values are `NotNaN`;
- a snapshot home's restore action is its value's rep's;
- `trace.Flush` stores words only.

Inline numbers need no boxing pass.  A compiled loop keeps ints, doubles
and indexes unboxed, in registers, across the backedge (§6.8), and boxes
only at exits and extern calls.  A double is checked for NaN only where it
becomes a word; an exit never allocates (§6.5).

**`val.AsDouble` is lowered by the facts of its operand** at the point of
use, the facts that `requires(val.IsInlineNumber(v))` names:
- a known inline float is decoded alone: the word less
  `Py_DOUBLE_OFFSET`, moved to XMM, with no branch;
- a known inline int is converted alone (`shl`, `sar`, `cvtsi2sd`);
- any other operand takes the two-way lowering, which tests the tag.

### 4.7 Ownership states in compiled code

| State | Meaning | At an exit that stores it in a home |
|---|---|---|
| owned (`O`) | the code holds one count | stored as is |
| borrowed (`B`), keeper k | uncounted; keeper k (a home, a container slot, an interior field) keeps it alive | `own.Dup`, then store |
| uncounted | inline number, NULL, immortal | stored as is |

Refcount operations are explicit, because the bodies state them.
Elision works on the explicit `own` ops.  The verifier proves every
claim of the uncounted state: at each `own.Dup` and `own.Close`, at each
spend, at snapshot homes and releases, and at a phi's head and back.

A fact outside the fact lattice is proved by its witness (§3.2): the op
table gives each row that requires one its `home` requirements and its
`nwitness` count, and the IR's deps record the witnesses (§6.10).

**Lowering by facts.**  The backend lowers `own.Dup` and `own.Close` by the
facts of their operand at the op:

| Facts of the word | `own.Dup` | `own.Close` |
|---|---|---|
| uncounted: an inline int or float, a tagged index, an immortal | the word, no count | nothing |
| `COUNTED`: an object word with its tag bits clear | `inc` | `dec`, `jz` to a cold path |
| object (`val.IsObject`) | `test` of bit 0, then the `inc` | `test` of bit 0, then the `dec` and `jz` |
| unknown | the generic sequence: a NULL test, the owned-mask test, the `inc` | the same, with `dec` and `jz` |

- An object word may carry the immortal tag (`Py_TAG_REFCNT`), because any
  type may have immortal instances.  So the object row tests bit 0 alone.
- `COUNTED` is a trace fact, not a `.rop` fact.  Its sources are a
  constant object word that owns a count, and `val.FromObject` of the
  result of an op declared `fresh`: a new object is not immortal, so its
  word has no tag.
- The object row relies on the fact implying `val.Present`.  A frame slot
  read at a trace's entry may be NULL, such as an unbound local, so the
  object kind guard guards `val.Present` first and then `val.IsObject`
  (§6.4).

**Alternatives considered.**  *Late refcount insertion* from borrow and
steal declarations, as Cinder's HIR does *(memory)*.  It would discard
ownership the checker has already proved, and derive it again.

## 5. The tiers

### 5.1 The four tiers

| Tier | What it is | Runs |
|---|---|---|
| Interpreter | A tail-calling evaluator compiled from `ceval_evaluator.h`.  Each arm is a function, and dispatch is a tail call through a static table.  Needs `musttail` (GCC 15 or clang). | Unobserved code until the baseline compiles it |
| Observing evaluator | The same header, compiled again with `IR_OBSERVING`.  `DISPATCH()` tests each word for observation (`_PyFrame_Observed`) and for the thread's recording bit, and on either jumps to `observe_word`.  It never hands a frame to compiled code. | Code that a tool observes, and the recording activation (§6.2) |
| Baseline JIT | Copy-and-patch stencils of the interpreter's own arms, one copy per word.  Its warm-up is 32 events. | Warm unobserved code |
| Tracing JIT | Traces compiled from templates of the same arms (§6) | Hot loops |

**The baseline's decline rule.**  In `on` mode the baseline declines a
code whose loop has a straight run of copies longer than the L1i, 32 KB
(`_PyJIT_MAX_RUN_BYTES`), when it would compile.  The code stays in the
interpreter, and a stale unit is retired.
- A run is the hot bytes of the copies, or their stubs, between a branch
  target or the word after a branch and the next branch, inside a backward
  jump's target and the jump (`loop_run_bytes`, two linear passes over the
  stencil table).
- Every iteration that enters a run fetches all of it, so a run past the
  L1i refetches each copy from the L2, and each copy predicts its branches
  on its own.  Such code runs slower compiled than in the interpreter's one
  copy of each arm.  A body of 400 unpacks is one 208 KB run.
- **The limit.**  A loop of many runs, each under 32 KB, that together run
  far past the L1i still compiles.

### 5.2 Hand-offs

Every word boundary is an interpreter state, so a frame moves between
tiers only at words:

| From | To | How |
|---|---|---|
| Interpreter | baseline | `_PyJit_Event` after 32 events; at a backward jump (`py.Jump.Warm`, OSR) or a frame switch, the evaluator tail-calls `exec->jit_entries[word]` |
| Baseline | interpreter | a word without a copy, or an outlined cold region's exit, dispatches in the evaluator |
| Either | observing evaluator | monitoring marks the code observed; the frame switches at the switch word (`_PyEval_SwitchesLoop`), and the monitoring walk rewrites waiting callers' `return_pc` to the switch word |
| Baseline | tracing | the baseline's `py.Jump.Warm` copy counts backedges; at the threshold it calls the trace manager; once a trace exists, the copy's backedge jumps to the trace |
| Tracing | baseline or interpreter | an exit writes the homes and tail-calls `exec->jit_entries[X]` if the code's unit is published, else the evaluator at X |
| Baseline | observing evaluator, recording | the trace manager sets the thread's recording bit and resumes the frame there (§6.2) |

Every tier enters and leaves a frame through the transitions of §2.2: the
generator expands `frame.EnterLinks` before each `frame.Enter` in the
interpreter, the baseline copies and the trace templates alike.  In a
template, `frame.Slot` is a constant and `frame.Departed` a view, and the
creation of a `DeadFrame` is the departure mark.  The C bindings of the
hand-offs are control only.

### 5.3 The tail-call convention

Every tier enters and leaves arms, copies and traces by tail calls with
`(tstate, frame, next_instr, word)` in argument registers.  The
convention `Py_IR_TAIL_CC` has three forms:

| Compiler | `Py_IR_TAIL_CC` | rbx, r12-r15 at a tail-call boundary |
|---|---|---|
| clang | `preserve_none` | scratch |
| GCC on x86-64 | `no_callee_saved_registers` | scratch |
| any other | empty (SysV) | must hold the driver's values |

- **The golden build is the second form.**  gcc 15.2 reports
  `__has_attribute(no_callee_saved_registers)`, and
  `ir_tail_close_dispatch` in the release build writes rbx, r12, r13 and
  r14 without saving them.  Only the driver, `ir_evaluate()`, saves its
  caller's registers, once per activation.
- **rbp** is reserved by every form: it keeps the driver's frame record
  for frame-pointer unwinders.
- **Generated code** (stencils and traces) takes the form from a
  generated build constant.  In the SysV form it saves the callee-saved
  registers it uses at entry and restores them before every outgoing
  tail call, which costs one push and pop per register per entry and
  exit, never per iteration.

## 6. The tracing JIT

### 6.1 Scope and triggers

| Item | Design |
|---|---|
| Root traces | Loops: a trace starts at the target of a hot interruptible backedge (`py.Jump.Warm`) and closes there. |
| Calls | A call into Python code at an exact, bound-method, plan or `__init__` site is inlined with real frames, to depth 8 (§6.6).  Other calls into Python run as residual calls in the test modes; in `on` mode a recording ends at them. |
| Native calls | Extern calls with declared effects. |
| Side traces | From hot exits, linked through the frame homes. |
| Nested loops | An inner loop's exit grows a side trace that links back to the inner trace, forming a trace tree. |
| Not traced | Generator and coroutine frames (a switch into or out of one ends recording, returns the frames below it to their evaluator, and in `on` mode blacklists the loop); exception handlers (a raise leaves through a raise exit); observed code; the free-threaded build. |

- **Thresholds.**
  - `T_loop` = 500 backedges in baseline code, and `T_side` = 20 exits.
    These are parameters to measure, not to tune per benchmark.  LuaJIT
    uses 56 and 10, and PyPy 1039 and 200 *(memory)*.
  - An abort charges the loop a doubled, randomized threshold.  After 4
    aborts the loop is blacklisted, and its backedge copy is patched back
    to a plain jump.
  - A tree that exits too often is retired.  Every exit of a tree
    counts, including both halves of a round trip through a linked side
    trace (the parent's exit and the side trace's end).  Every 1,024
    exits, the manager compares the passes of the root's header with the
    exits: below 8 passes per exit, it unlinks the whole tree and the loop
    counts again at twice its last warm-up.  The second retirement
    blacklists the loop.  The ratio is measured: a linked round trip
    costs about 500 instructions, so a branch taken 1 in 7 breaks even,
    and the rule retires from about 1 in 16.  The root's header counts a
    pass with one instruction per iteration; a peeled root counts its
    peeled pass at its entry and each loop pass at `trace.Loop`.
    - *Alternatives considered.*  Counting only exits that return to the
      baseline, and exempting the loop's end, keeps trees that lose:
      nbody's outer loop over its inner loops (285M instructions per
      loop against the inner traces' 231M) and loops whose minority
      branch runs 1 in 2 (2.1 times the baseline).
- **Modes.**  `PYTHON_TRACE=off|on|always`, honoured only with the
  baseline on.  `always` sets thresholds to 1.  Two stress modes check
  exits: `exits` (every guard fails on a seeded pseudo-random schedule)
  and `deopt` (every snapshot point exits).  Three rules keep tracing from
  costing more than the baseline, and apply in `on` mode only:
  - a recording ends at a call into Python code that the compiler cannot
    inline (§6.6);
  - a generator abort blacklists the loop at its first abort;
  - a thrashing tree is retired.

  Arithmetic compiles in line: a trace holds the visible primitives of
  §3.7, which are machine code or a call of their C lowering, so `on` mode
  installs traces of arithmetic loops.  The test modes trace every call
  and generator and never retire a tree.

### 6.2 Recording: the path log

**Where.**  Recording is a mode of the observing evaluator.
- Its `DISPATCH()` test includes the thread's recording bit.
  `observe_word` calls the recorder, then runs the word as usual.  The
  normal evaluator does not change.
- `_PyEval_SwitchesLoop` keeps the frames of the recording activation
  in the observing evaluator.  A nested activation started from C runs
  normally and is not recorded.
- The observing evaluator binds every hand-off to compiled code
  (`IR_JIT_SWITCH`, `IR_JIT_ENTER`, `IR_JIT_REJOIN`, `IR_JIT_EVENT_AT`)
  to nothing, so the recorded frame and its callees stay in it.
- Its arms come from the same graphs.  Its evaluator-level differences
  (it publishes `instr_ptr` at entry, it does not skip `py.Resume`, and it
  uses observer completions) do not reach a trace, which is compiled
  from templates.
- Cost: one load and OR per word in monitored execution.  Nothing on the
  normal path.

**What.**  The recorder writes one log entry per word:

| Field | Source | Used for |
|---|---|---|
| word index, arm id | `next_instr`, the arm that ran | which template to expand; compilation refuses an entry whose word holds a different arm |
| edge | the next entry's word | branch directions, `obj.ListStep`'s item or end, other cases |
| frame event | the frame pointer against the previous entry's | enter (with the callee's code and function version), return, residual, or none |
| operand facts | for each operand the arm's guards test: the tag class; for an object, `ob_type`, the type version and, where the arm has a shape guard, the shape; for a versioned fact (§3.2), the result of its deciding row, in the entry's `versioned` bits | settling guards; kind guards on loads |
| case trail | written by the arm, in the observing compilation only | extern cases that nothing else recovers |

- **Case trails.**  For an extern with several non-raise cases whose outcome
  leaves no mark on the edge or the facts, the generator emits
  `IR_LOG_CASE(k)` on each case edge.  It expands to nothing in the
  normal evaluator, and to a bit test and a log write in the observing
  one.  A `cf.Branch` on a field of an extern case's payload (a recipe's
  `values_layout`, for example) logs its edge the same way, and a branch
  dominated by a branch on the same condition counts as settled.
- **Misses.**  A specialized arm that misses jumps to its family's generic
  arm (`JUMP_TO_PREDICTED`).  In the observing evaluator only, that jump
  calls `_PyTrace_RecordMiss` while recording: it rewrites the last entry
  to the generic arm, clears the entry's case trail, logs the operand
  facts again and sets the entry's `missed` bit.  So the log names the arm
  that ran.  The normal evaluator pays nothing.  Compilation does not
  refuse a `missed` entry as adapted after the log (§6.3).  In `on` mode,
  a miss at a polymorphic call site ends the recording with cause `call`.
- **Adaptation.**  An adaptation edge writes no case trail: adaptation is
  never compiled (§6.3), and a trail on it would only fill the log.
- **Size.**  The log holds at most 2,000 entries of a few tens of bytes,
  in the thread state.
- **Residual sites.**  At a residual site (§6.6) the recorder logs the
  call, then logs nothing until the callee returns.

**When recording ends.**

| Condition | Outcome |
|---|---|
| The root frame reaches the header again at depth 0 | close: a loop trace |
| The root frame returns or unwinds; a raise; a generator switch; an arm with no template | abort |
| A root recording reaches a word before its loop header: the recording left the loop | abort (cause `leaves`); the manager tries the loop again |
| More than 2,000 entries | abort; the trace manager marks the deepest callee residual if one dominates the log |
| In `on` mode, a frame of Python code is entered | abort (cause `call`) |
| The backend's spill frame would exceed one page (§6.10) | abort (cause `frame`) |
| A monitoring change, a GIL drop request or a signal | abort at the next hook |

A side trace records in the same way from its parent exit's word, with
its slot map seeded from the parent's snapshot, and closes at the
root's header.

**Alternatives considered.**
- *A third compilation of the evaluator for recording*: about 370 KB of
  text (`ceval_normal.o` is 378 KB) and its build time, to save one
  test per word in monitored code.
- *A dispatch table read from the thread state*: a load on every normal
  dispatch.
- *Recording from baseline code*: a second recorder, and units would
  need recompiling to record.

Upstream CPython records the same way, by swapping to a second dispatch
table whose entries record and then run the normal handler (Appendix B).

### 6.3 Compilation from the log

Compilation runs right after recording, synchronously, under the GIL.
It walks the log and expands each word's template with abstract values.
It keeps a slot map per inlined frame, mapping `Frame.slots` to SSA
values with a dirty bit.  The first read of a home is
`obj.LoadField %f, Frame.slots[k]` with a guard on its logged tag class.
The guard for an object checks `val.Present` first.

**Templates.**  The generator prints one read-only template per arm: its
body with visible macros expanded, each op naming its row or field by
id and carrying its provenance (§4.4).
The template evaluator (`trace_eval.c`) runs a template concretely.  It
serves the differential tests (§7) and the continuation exits of §6.5.

**How each case is settled:**

| Row or edge | Settled by |
|---|---|
| tag tests | the logged tag classes |
| type, shape and function-version guards | the logged version and shape, and the feedback recipe |
| feedback readers | the feedback, read as constants |
| bounds tests and branch words | the edge |
| overflow and NaN | the next entry's tag class of the destination |
| extern cases not otherwise recoverable | the case trail |
| `cf.Each` with a constant bound | unrolled, up to 16 |

Every edge not taken becomes a `trace.Guard`.  The generator checks the **log
contract**: every hot terminator with two or more live edges declares the
source that settles its edges (`settle` in the template), and refuses the
arm when it has none:

| Source | The edges are settled by |
|---|---|
| `LIVE` | nothing: one edge is neither cold nor a miss |
| `FOLD` | constants, immediates and feedback |
| `CHECKED` | a check before the terminator that made its condition true |
| `TRAIL` | the case trail the word logged |
| `EXIT` | the arm exits the edges reach, by the following word |
| `FACTS` | a test declared `decides`, of logged operands |

The compiler reads the logged facts only for a `FACTS` edge and the trail
only for a `TRAIL` edge.  Selection by facts is by deciding predicates
only (§3.2):
- a fact the log does not record does not hold, and does not fail;
- a failed necessary fact makes any test row false;
- all facts holding makes a test true only for a `decides` row;
- otherwise the case comes from the log, or the arm is refused.

**The settle rule.**  A branch on an exact-type test of a logged operand
settles by the logged type: the walker guards the type compare and takes
the logged edge.  A logged fact's operand is a family operand or a call
element `args[k]`, which the arms of bound builtins log (the logged type
is the argument's).  This settles the admission tests of a binding's
template (§6.6) and the type tests of `Binary.Text`.

**Cold post-action cases.**  A cold post-action edge needs a path out of
line.  The template check admits one after a row that runs Python and in a
call's cases, because those edges leave the trace through a continuation
(§6.5).  So a call that runs no Python may have a cold post-action case:
`py.ExceptMatch.Match`, `py.ExceptGroupMatch.Split`, `py.ForIter.Gen` and
`py.Send.Gen` are traceable.  Any other row with such an edge refuses the
arm.

**Trace-local specialization.**  When a word holds its family's generic
arm, compilation expands the candidate arm whose guards the logged facts
satisfy, in the admission order the family's adaptation macro states
(`py.Add.Int`, `py.Add.Float`, `py.Add.Text`).  A `missed` log entry
(§6.2) holds the generic arm, so it expands the generic word, or a
candidate the facts admit.
- **Decided admission.**  A candidate is admitted only when every check of
  its entry block calls a `decides` row or macro whose facts are lattice
  facts of logged operands, and each of those facts is positively logged.
  A candidate whose admission is not decided (a test that decides nothing,
  or a fact the log does not record, such as a length) is not admissible by
  facts, and the generic word stays.  A specialized word that missed
  (`facts_admit`) keeps its contradiction rule: the log saw its guard fail.
- **Groups.**  A row with `sufficient(...)` sets (§3.2) admits through
  groups of facts (`_PyTraceTplAdmit.group` and `alt`): group 0 is the
  necessary facts, all of which must hold, and each other group is one
  full alternative, of which one must hold.
- **The read point.**  Admission facts are read after the entry block's
  last guard, so a candidate is admitted by the facts that hold when its
  body runs.
- **The trail rule.**  A candidate that settles an edge from the case
  trail is not selected by facts: the trail belongs to the arm that ran.
  A generic `in` keeps its arm, and the facts do not swap in a
  dict-membership candidate.

Adaptation itself is never compiled.  Its role is declared on the macro
(`adapts(quiet: …)`, `adapts(counter)`, §4.3), and the recorder
(`rop_record`) and the templates (`rop_templates`) read the declaration.
A candidate stands in for the
generic word whenever the word's member and the logged facts admit it,
and it reads no feedback.  So it must be right for every value of each
immediate its adaptation chooses it by: it fixes that immediate by an
`over` member or reads it in its body, and the generator checks this.
The membership arms of `py.TestBranch` are `over(test: CONTAINS)`.

**Replay.**  `-X trace_log` saves logs.  A test compiles a saved log
again, perturbed (edges flipped, kinds changed), against the same
process state.

**Alternatives considered.**
- *Recording and emitting SSA in one pass* (LuaJIT's `lj_record.c`
  *(memory)*): it ties the compiler to live execution, so it cannot be
  tested on saved logs, and it forces abort decisions in the middle of
  recording.  A log also gives a front end that a method tier can share,
  with a control-flow graph in place of the path.
- *Projecting traces from feedback without recording*: upstream
  CPython's tier 2 replaced projection with recording (Appendix B), and
  projection would need branch feedback, a store per branch on the
  normal path.

### 6.4 Guards

There is one guard op, `trace.Guard`.  Its snapshot follows from the
verifier's label on the edge (§3.5).  A primitive with a cold case
carries its guard fused, as LuaJIT's `ADDOV` does *(memory)*:
`%5 = arith.AddChecked %3, %4 #s0` exits through `#s0` on overflow.

| Edge | In the trace | Resumes |
|---|---|---|
| restartable | `trace.Guard` | before the word (V8's eager deopt *(memory)*) |
| post-action, reaching a declared point with no further action | `trace.Guard` | at that point: after the word, or at a raise point with the exception pending (V8's lazy deopt) |
| post-action, otherwise | no guard: the path is compiled out of line and rejoins or exits at its point | — |

**Guard elimination is CSE.**  A guard is a compare over field loads
(`obj.TypeIs` expands to `obj.LoadField` of `Object.type` and of
`Type.version`, then `arith.Eq`).  A later
identical compare, with no write to those fields and no `runs_python` in
between, is the same value, so its guard is removed.  The trace's fact
analysis states facts of values, which no write kills: a tag class, an
exact type, a truth value, an uncounted word.  A fact about the heap is
only a guard that CSE removes while no write to its fields lies between.

| Kind | Example | Fact | Survives an opaque call |
|---|---|---|---|
| tag | `val.BothInlineInt`, `val.IsObject`, `val.IsTaggedIndex` | `val.IsInlineInt`, `val.IsObject`, `val.IsTaggedIndex` | yes |
| exact builtin type | `obj.IsExact(v, list)`, `obj.IsModule` | `obj.IsExact(v, T)`, layout | yes (builtin types refuse `__class__` assignment) |
| type version, shape | `obj.TypeIs`, `obj.ShapeIs` | `obj.TypeIs`, `obj.HasValues` | no |
| function version | `obj.FunctionVersion`, generic-site feedback | `obj.FunctionVersion(fn, v)` | no |
| global and builtin dict keys versions | `fb.AdmittedGlobalModule` and the other global-read macros | keys version | no |
| bounds | `obj.ListStep` | `obj.InBounds` | no |
| integer overflow, float NaN | cold cases | result kind | yes |
| eval breaker (signals, GC, queued finalizers, monitoring, loop switch) | `trace.PollGuard` at backedges and inlined frame starts | — | — |
| instrumentation current, PEP 523 hook, frame space, recursion budget | per inlined call | — | — |
| caller continuation | after an inlined return: the caller's `return_pc` is the expected word | — | — |
| `frame.Disturbed` | after each opaque `runs_python` call | — | — |
| `trace.CStackOk` | before each residual call | — | — |
| finalizer queue empty | fused into the zero path of an `own.Close` | — | — |
| branch direction, logged case | branch words, case trails | the case's facts | per fact |
| required tag class | before a word whose row requires a tag class that the trace has not proven; for example a home group's cursor, which the open makes a tagged index but the log gives no tag | the tag class | yes |
| loop-carried tag class | a `trace.Phi` whose backedge value lacks the entry value's tag class | the tag class, the only fact a phi carries | — |

Heap facts are re-checked after opaque calls.  Watchers that set a
trace's invalidation flag, tested after each opaque call, would keep
them alive across calls (PyPy's `guard_not_invalidated` *(memory)*).
That is an extension (§8.3).

### 6.5 Snapshots and exits

**Snapshots.**

```
#s = trace.Snapshot (before wN py.F.A | at point py.F.P | raise py.F.P, exception pending | inside wN, continuation)
       frames:   [(%frame, lframe, word)]                  -- root first; frame 0 is trace.Frame
       homes:    [(frame, slot) -> %value, restore]        -- dirty or committed
       releases: [%value]                                   -- owners closed after the homes are written
```

- **Frames.**  A snapshot lists its frames from the root to the innermost,
  as `_PyTraceSnapFrame {frame, lframe, word}`.  `frame` is the trace
  value of the frame pointer: the root's is `trace.Frame`, and an inlined
  frame's is the result of the op that pushed it (an op whose declared
  result is a `NewFrame`), defined before the snapshot.  `lframe` is the
  logical frame, the activation the entry names (§6.6).  The innermost
  frame resumes at the snapshot's word.  A caller resumes at its call
  word, which the op table marks by its arm's declared enter exit
  (`enters`).  A frame pointer stays live to every snapshot that names it,
  so allocation keeps it in a register or a spill slot.
- **Restore actions.**  Each home names its frame and slot, and says how an
  exit makes the slot's word from the value:
  - `KEEP`: the home is committed, and no exit stores it.
  - `STORE`: an owned or uncounted word, stored as it is.
  - `DUP`: a borrowed word, counted, then stored.
  - `INT`, `INDEX`, `BOOL`, `DOUBLE`: an unboxed value, built into its
    word: an inline word, or the immortal float of a NaN double.

  The action must agree with the value's rep and ownership, which the
  verifier checks.  A home may hold a value of any rep (§6.8).  A snapshot
  names the unboxed value with its restore action, and never the tag that
  boxed it.
- **Unboxed values own nothing.**  The word an unboxed restore builds is
  inline and uncounted, and it becomes the slot's with no count taken.  A
  `SCALED` value fits an inline int by its domain.  A `SIZE` value lies in
  `val.TagIndex`'s range, -1 to 2^47 - 1.  A double home may be NaN:
  the pass `nan` keeps the check only where a double becomes a word, and
  the exit's `DOUBLE` restore runs `PyValue_FromDouble`, as
  `arith.BoxFloat` does.  It returns one of the two static immortal NaN
  floats, `_PyFloat_NaN[signbit]`, so an exit never allocates and never
  fails.
- Only homes the trace has written are listed.  LuaJIT likewise records
  only modified slots *(memory)*.
  - A home is **dirty** from the trace's write until a `trace.Flush`
    stores it.  The frame's slot still holds the old owner, which the
    trace has closed.  An exit stores a dirty home.
  - A home is **committed** from the flush until the trace writes it
    again.  The frame's slot holds the value, and the slot's count is its
    owner.  An exit does not store a committed home, so a write that a
    frame-locals proxy made during a call survives the exit (§2.6).  The
    verifier keys committed homes by (frame value, slot).  It checks that
    the last `trace.Flush` of that frame before the snapshot stored that
    value in that slot.  A store into a pushed frame's slots commits the
    home in the same way.
- *releases* lists owners the trace holds that the interpreter state
  does not.  They are closed after the homes are written, in
  `frame.Publish` order.
- Snapshots are shared between guards with no home write in between.
- Snapshots are per point, not per word.  For example,
  `frame.Publish {dst = %z} retire [..., old dst]` gives one state before
  the word, with the old value in the home, and another after it, with
  `%z` stored.
- No snapshot sits inside an inlined return: the return acts as a whole.
- A **continuation** snapshot resumes inside a word.  It names the arm's
  template, the block and op to resume at, the case taken and its payload,
  and the template values that the rest of the word reads.  A continuation
  after a call that returned (`RETURNED`) carries a second payload word,
  the call's out slot (`_PyTraceCont.out`, a `trace.Slot` with use role
  `_PyTRACE_USE_OUT`), when the rest of the word reads it.  It is passed
  to `_PyTrace_EvalContinuation` as `payload2` and shown as ` out %N` in
  dumps.  Its exit writes
  the dirty homes, sets the innermost frame's `instr_ptr` to the word, takes
  the `disturbed` bit of every frame, and runs the rest of the word on the
  innermost frame in the template evaluator
  (§6.3), which disposes of every owner the word holds.  It has no
  releases.  A row that runs Python uses it for the edges the trace does
  not follow and for the `disturbed` guard.  A call that runs no Python
  uses it for a cold post-action case, or for any case after the word's
  effects.  When the rest of the word
  leaves by redirect (a call's end poll met a loop switch, which sends the
  frame to the switch word), the exit dispatches the frame at its
  `return_pc`, as the evaluator's redirect does.
- One walker enumerates every reference an instruction holds: its
  operands and keeper, then its snapshot's homes, committed homes,
  releases, payload and captures, each with its role.  Naming, dead code,
  allocation, verification and the passes use it (§6.8).

**Exits.**
- **The path.**  Each guard jumps to a small stub, which loads its exit
  number and jumps to one generic handler.  The handler saves the GPRs
  and XMMs to an `ExitState`, then calls `_PyTrace_Exit(tstate, frame,
  trace, exit, state)`.  That function works in five steps:
  1. It reads each frame pointer from the exit map: frame 0 is the trace's
     frame, and the others come from their registers or spill slots.
  2. It writes each dirty home into its frame's slot from its register or
     spill slot, by the home's restore action (`home_word`).  It never closes the slot's
     old content: the trace closed a dirty home's old owner, and a pushed
     frame's slot holds NULL or an owner the trace moved out.
  3. It sets only the innermost frame's `instr_ptr` and the thread's
     current frame.  The callers' `instr_ptr`, `return_slot` and
     `return_pc` are their call words', which the trace stored when it
     pushed each frame (eager links).
  4. It closes the releases and drains the finalizer queue.
  5. It bumps the exit's counter and returns the target.
- **The target** is `exec->jit_entries[X]` if the code's unit is
  published, else the evaluator's dispatch.  The stub restores the stack
  pointer, and the callee-saved registers where the convention needs it,
  then tail-calls the target.
- **Raise exits** return `_PyEval_JitProcessError` with the exception
  already set.
- Exits in a trace never build a frame, because inlined frames are real.
  Hot exits grow side traces rather than faster exits, as in LuaJIT's
  `lj_snap_restore` *(memory)*.  An exit inside an inlined frame grows no
  side trace yet; the manager counts it as `side_inlined`.

**Calls.**  What a call does to the trace's state is its **re-entry
class** (`_PyTraceOpInfo.reentry`), which the generator writes from the
extern's declared effects, the highest class that applies.  The log
compiler materializes by the class alone: `emit_call` before the call and
`after_call` after it, on the edge the trace follows.

| Class | Declared by | Before the call | After the call | Dies |
|---|---|---|---|---|
| `NONE` | `effects()`, `reads`, `writes`, `allocates`, `raises`, `releases(nodrain)` | nothing | nothing; the case guard is the outcome test | the facts and forwarded loads of its declared `writes` |
| `FRAME` | an `Args` operand, without `runs_python` | a window flush: the dirty homes of the call word's window | nothing | its declared `writes` |
| `DRAINS` | `releases` without `nodrain` (C only) | nothing | the queue test | its declared `writes` and `Thread.eval_breaker` |
| `PYTHON` | `runs_python`, `polls`, `switches_frame` | `trace.Flush` of every frame | the queue test, then a `frame.Disturbed` guard per frame | every heap fact, `Head` values, interior borrows |

Every `releases` writes `Thread.eval_breaker`.  The queue test is a load
and branch of the eval-breaker bit; on failure the trace exits through a
continuation snapshot, whose exit drains.

- **The window flush.**  The call's callable and operands sit in a window
  of the innermost frame's slots.  `trace.Flush` with a window lists every
  home in its snapshot, stores only the homes in the window, and leaves
  `instr_ptr` alone.  The homes it stores are committed; the others stay
  dirty.  A `FRAME` call accepts a window flush or a full one, and the verifier
  refuses the call if its snapshot names a dirty home of the window.
- **The full flush.**  `trace.Flush` of every frame stores each frame's
  dirty homes with their owners, through each frame's value, and sets the
  innermost frame's `instr_ptr`.  A flush stores words only (`STORE`,
  `DUP` or `KEEP`): the compiler first boxes each dirty unboxed home with
  its rep's box, as explicit IR that folds and shares, and the home takes
  the word.  The verifier refuses a flush that stores anything else.  A
  borrowed word that the facts prove uncounted, such as an inline int a
  guard established, is stored as it is, since its count is nobody's.
  Readers of a waiting frame (`f_locals`, tracebacks, `inspect`, the
  monitoring walk) see coherent homes.  The verifier requires it before a
  `DRAINS` or `PYTHON` call, with nothing written in between.
- **After a call into Python.**  The trace tests the queue, as the arm
  does, then guards `frame.Disturbed` false for each frame whose homes it
  keeps.  On failure, the trace exits through a continuation snapshot,
  which finishes the word in the template evaluator and clears the bit.
  The interpreter then rereads the homes.
- **Polls.**  No call is followed by a poll.  A call arm's end poll
  follows only calls that run Python in every arm.  The trace polls at the
  backedge (`trace.PollGuard`) and at an inlined callee's start.

| Across an opaque call | |
|---|---|
| frame homes and their forwarding | survive: they change only by a parked write, which sets `disturbed` (§2.6) |
| value facts | survive |
| heap facts | die |
| feedback constants | survive, guarded by their facts |

**Releases.**  An `own.Close` is a decrement.  At zero it makes a cold call to
the C deallocator, then tests the finalizer queue.  If something was
queued, the trace exits at the word's point, where the interpreter
drains in `close_dispatch` (§2.5).
- No `trace.Flush` is needed: a deallocator neither reads homes nor runs
  Python, even without memory (§2.5), so testing the queue after the
  deallocation is enough.
- Heap facts survive a release.

### 6.6 Calls

**Inlining.**  A call whose callee the log entered is compiled in line,
with real frames, as LuaJIT keeps callee slots in its own stack.
- **Sites.**  Five arms inline (`_PyTrace_InlinesCall`):
  - `py.Call.Exact` and `py.Call.BoundExact`: the push macro
    (`frame.Allocate`, `obj.InitField`s, `own.TakeRange`) is expanded
    in the trace;
  - `py.Call.PyGeneral` and `py.CallKw.Plan`: the binder `call.PushPlan` runs
    as an extern that returns the bound frame.  Its result is a `NewFrame`,
    and its failure edge leaves by a continuation;
  - `py.Call.Init`: `call.PushInit` pushes two frames, the cleanup shim
    (`_Py_InitCleanup`), which holds the instance, and the initializer.

  The other `frame.Enter` sites (`py.CallEx`, `py.GetAttr.Property`,
  `py.GetItem.Getitem`, `py.ForIter.Generic` and the rest) run
  residually.
- **Bound builtins.**  `len`, `isinstance`, `abs` and two-argument `min`
  and `max` are bound to bodies written in `.rop`.  A site that calls one
  runs `py.Call.Bound1` or `py.Call.Bound2`, and the trace expands the
  binding's template in place of the call: a type guard, a load or a
  compare, with no call.  The recorder logs the arguments as call elements
  (§6.3).  The design is in [externs and the call
  backend](externs-and-call-backend.md) §6.
- **The callee guard.**  The log's callee must be the function named by
  the site's feedback entry; otherwise the call runs residually.  The trace
  guards that function's version at the push.  An `__init__` call also
  guards `Frame.executable` at the initializer's first word, because the
  class's version does not cover a replaced `__code__`.
- **Levels.**  `frame.EnterLinks` (§2.2) stores the links eagerly, and the
  caller's `instr_ptr` is published before the enter, as at a flush.
  `frame.Enter` switches the compiler to the callee's level, which has its
  own home map.  The pushed arguments are dirty homes of the callee.  A
  binder-pushed frame (the `__init__` shim, a keyword plan) has only its
  parameters and free variables in memory, and every other slot is NULL.
  Each slot in memory is loaded at its first read.  Snapshots inside the
  callee list every frame (§6.5).
- **The recursion guard.**  A trace cannot raise inside a frame it is
  entering, so it guards `0 < remaining` before the call word and exits
  there when the budget is spent.  The load folds with the transition's
  load for an exact call, and reloads after a binder.  For `__init__`, the
  binder takes the shim's unit and `frame.EnterLinks` takes the
  initializer's.
- **Logical frames.**  The compiler appends a logical frame at each enter
  (two for `__init__`) to `_PyTraceIR.lframes`:

  ```
  _PyTraceLFrame { code, caller, kind, budget, exc, return_slot,
                   call_word, ret_word, nlocals }
  ```

  - `kind` is `ROOT`, `CALL` or `SHIM` (`__init__`'s cleanup frame, which
    waits at its first word and holds the instance);
  - `budget` is the recursion units the frame holds: 0 for the root, 1 for
    a callee;
  - `exc` says that the frame shares the thread's exception state;
  - `return_slot`, `call_word` and `ret_word` are its continuation: the
    caller's home the result goes to, the call word where the caller waits,
    and where it goes on;
  - `nlocals` counts the observable locals that `f_locals` and tracebacks
    see.

  A snapshot frame names its logical frame (§6.5).  The verifier checks the
  chain: each snapshot frame's logical caller is the previous snapshot
  frame's, and a caller waits at its callee's `call_word`.  It finds
  `__init__`'s shim by `kind`.  A virtual frame later sets the snapshot
  frame's `frame` to no value and adds a materialization, and logical
  frames and snapshots keep their shape (§8.3).
- **Returns.**  An inlined return is `py.Return.Empty`, the arm for a
  frame whose scratch is vacant.  It tests `frame.Unobserved`, flushes
  the callee's homes, and retires the frame with `own.RetireFrameEmpty`
  (`releases(nodrain)`), which closes its slots and pops it.  The result
  goes to the caller's destination home, and the compiler returns to the
  caller's level.  The retirement queues the frame's finalizers.  After
  the deliver, a `frame.FinalizersPending` guard tests the queue and
  exits at the caller's next word, where the interpreter drains.  The
  general retirement (`py.Return.Ordinary`, live scratch) is refused.
  Retirement is decided by declared properties, not by an extern's name.  A
  row with a `DeadFrame` operand (`dead_frame` in the op table, generated
  from the declared operand type):
  - is refused at level 0, a return from the root;
  - is refused unless its class is `NONE`: a retirement that runs Python,
    switches frames or drains inside the return would need a snapshot
    there.  A `releases(nodrain)` row queues, and the guard after the
    deliver tests the queue;
  - otherwise flushes, emits the row and pops the level.

  The verifier and pass 7 count the frame's committed homes as spent there,
  refuse a dirty owner home of it, and refuse any later op or snapshot
  that names it.  The creation of a `DeadFrame` (`frame.Departed`) is the
  departure mark.  `frame_rule`, `enter_callee` and `retire_level` name no
  extern and no thread field, and a test checks it.
- **Not inlined:**
  - a recursive call, or one past depth 8;
  - generator and coroutine callees, and observed code (`py.ForIter.Gen`,
    `py.Send.*`, `py.Call.Generator`, `py.*.Observed`);
  - in `on` mode, a callee with the residual mark, which the manager sets
    when a callee dominates an over-long log.

  A test mode runs such a call residually; `on` mode ends the recording.
- **Invalidation.**  A trace holds its inlined codes, is unlinked when one
  of them becomes observed, and is reclaimed only when no running frame
  is in its words.

**Flush points.**  `trace.Flush` runs only where something reads the
frame:
- before a row of class `PYTHON`: a full flush;
- before a row of class `FRAME`, which reads its operands from the frame
  (`frame_args` rows such as `call.IsBuiltinFast` and `frame.SelfOperand`):
  a window flush;
- before an inlined frame's retirement: a frame flush, of the innermost
  frame's homes only (window 2).

Heap facts die only by declared writes.  A call that runs no Python and
reads no frame operands flushes nothing, and a call that runs Python
flushes and kills facts only on that edge.

**Residual calls.**
- A `py.Call` or `py.CallKw` word whose callee the log entered or ran
  residually, or whose arm has no template, compiles to the block of the
  family's generic arm that calls a native callable
  (`call.Native`).  A `trace.CStackOk` guard comes first.  The
  callee's log entries are skipped, and the trace goes on at the caller's
  word after the call.
- The native call goes through the ordinary vectorcall path, so a Python
  callee runs in a nested activation, in its own unit or the evaluator,
  with its own loop traces.  This is PyPy's `call_assembler` *(memory)*.
- The recorder logs a callee as residual, without its entries, when its
  code is already on the recording stack (recursion), when it lies past
  depth 8, or when the log's code table is full.
- A row that runs Python follows §6.5: `trace.Flush` stores the dirty
  homes first, which become committed; the queue test
  and the `frame.Disturbed` guard follow the call.  A continuation
  snapshot finishes the word in the template evaluator on every edge the
  trace does not follow.  A call that fails retires its sources there.
- When the remaining C stack is below a margin, `trace.CStackOk` fails,
  the trace exits before the word, and the interpreter makes the call in
  place without C recursion.
- A residual call into Python costs more than the interpreter's in-place
  call, because it starts a nested activation of the evaluator (Appendix
  A.3).  A loop whose calls are residual runs more instructions than
  the baseline.  So `on` mode records through a call into Python only
  when the call can be inlined: an inlining arm, one level (two for
  `__init__`), within depth 8, not recursive, no residual mark, and room
  in the log's code table.  Any other call into Python ends the recording
  (abort cause `call`).  Calls to C callees compile.  The test modes
  (`always`, `exits`, `deopt`) record every call and run what they cannot
  inline residually.  When a compile is refused at a call, they retry up to
  4 times with that call residual (`refused_call`).

**Opaque calls.**  Native callables and generic protocols are externs,
and the Python they run is not recorded.  This includes user operators
reached through type slots: `a - b` on two `Vector`s runs
`py.Binary.Generic`, whose extern calls `__sub__` in a nested activation.
Operator arms that enter frames in place would fall under the inlining
rule (§8.3).

**Alternatives considered.**
- *Aborting on recursion and generic calls*: on the 29 kernels, 0.12 of
  samples sit under generic entries and 0.06 under recursion below a hot
  loop (Appendix A.3).
- *Function-entry traces* for loop-less code: only 0.07 of samples are
  outside hot loops, almost all in coroutines and C code.

### 6.7 Effects for the optimizer

| Effect | May reorder | May remove | Resume point | Kills |
|---|---|---|---|---|
| pure | after the guards whose facts it requires | if unused | — | — |
| `obj.LoadField F` | across anything that neither writes F nor runs Python | if unused; CSE | — | — |
| `obj.StoreField F` | not across loads or stores of F, `runs_python`, or snapshots that name F | no | — | facts over F; forwarded loads of F |
| `obj.Allocate L`, `frame.Allocate` | like a pure op until it escapes | if it never escapes (sinking, §6.8) | — | — |
| `own.Close` | within the word's `frame.Publish` | if its `own.Dup` pair cancels | the word's point, only if a finalizer was queued | nothing |
| an extern of class `PYTHON`, such as a residual call (`call.Native` after `trace.CStackOk`) | never | no | the word's point | heap facts; homes survive |
| `trace.PollGuard` | — | — | before the word | — |

**`writes_through`.**  A row's declared writes reach any object unless the
row writes through one operand.  The generator sets `writes_through` to
that operand when the row has one `NewFrame` parameter and its declared
`inits` cover every field the row writes (`frame.FrameExecInit`).  Its
writes then reach only that new frame, so the analyses (WRITES and the
alias rule) find the object through the operand's root, and a load of
another object survives the row.  The generator sets it from the
declarations and never infers it.

The generator checks, for traces:
- every arm has a template or a declared reason why not;
- the log contract (§6.3) holds;
- every extern has a fold function and a lowering or an out-of-line
  instance;
- every `frame.Enter` site matches the inlining rule, or is declared not
  inlinable;
- every post-action edge is labelled.

### 6.8 Passes

| # | Pass | Notes |
|---|---|---|
| 1 | Log to SSA, with folding | LuaJIT-style folding and CSE as it emits, through rules keyed by row id (`fold`, `cse`).  The `inverse` rule answers a row that undoes its operand's producer, from the row's declared `inverse(...)` clauses (§4.3): with the producer's operand, or with the clause's `Q` of it.  So `x = x * a + b` has no tag or untag between the two words |
| 2 | Slot forwarding | the log compiler's home map: an `obj.LoadField` of a home only for the first read; an `obj.StoreField` of a home only at `trace.Flush` and exits |
| 3 | Load CSE and guard elimination | rules at emission (`load_cse`, `guards`); a guard goes when the trace repeats it or its facts prove it.  CSE keys operands by their word roots (below) |
| 4 | Store-to-load forwarding | a rule at emission (`forward`): a load after a store to the same field and object, with no `runs_python` in between, takes the stored value.  A fresh object (from `obj.Allocate`) never aliases an object the trace held before it was made |
| 5 | Refcount elision | whole-trace (`refcount`): no op on uncounted values; `own.Dup`/`own.Close` pairs cancel when the source stays alive in between (below) |
| 6 | Dead code elimination | whole-trace (`dce`): keeps guards, effects, and snapshot references.  A tag that only snapshots used has no uses, because snapshots name the unboxed value, so it goes with no further rule |
| 7 | IR verifier | ownership at every snapshot; facts behind removed guards still live; the witnesses of every row's requirements (`_PyTraceDep`, §3.2); reps (§4.6); no interior borrow used after a write to its field; the old-value keeper of every store; `DUP` homes as holds |
| 8 | Register allocation | forward linear scan; snapshot references keep values live; the `trace.Phi`s at `trace.Loop` set the backedge moves |
| 9 | Code generation | §6.10 |

Snapshot sharing (`share`, optional) merges the snapshots of guards with
no home write between them.  Compaction (mandatory) renumbers the trace
after the edits.  Both run between passes 6 and 7, and so does the pass
`nan` (below), which runs after dead code elimination.

**Identity through `own.Dup`.**  A word and its `own.Dup` are one value with
two owners.  The IR keeps the Dup as an instruction with its own ownership
state, which pass 7 checks, and every analysis that asks which value reads
the word root (ROOTS' `word`):
- **FACTS**: a fact of a Dup is a fact of its root.
- **CSE** hashes and compares a pure instruction's operands by their word
  roots.  So `val.AsObject %dup` is the earlier `val.AsObject %src`, the
  loads of the object's fields are the same accesses, the type compare is
  the same Bool and its guard is proven.
- **WRITES** and the alias rule take an object's root through the word
  root, so a store through the Dup is a store to the source's object.

A CSE'd instruction names the root, not the Dup.  The two are the same
bits, and the Dup's owner is live wherever the Dup is used.  Pass 7's
borrow rule reads interior borrows through `val.FromObject`, which CSE does
not change.

**Alternatives considered.**  *A value-and-reference split*, a reference
token beside each value with every operand choosing one, doubles the values
that the allocator and snapshots see, and restates in the IR what ROOTS
answers in O(1).

**Refcount elision (pass 5).**  A pass erases an `own.Dup` or `own.Close`
of a value that is uncounted where it runs.  The pair `d = own.Dup s ...
own.Close d` cancels, both going and `d` becoming `s`, when:
- `d`'s one consumer is that Close, nothing names `d` after it, and no
  continuation before it disposes of `d`;
- the pair lies on one side of the loop header;
- `s` stays alive from the Dup to the Close:
  - a **borrowed** `s` holds while its keeper chain does: each link is a
    load of a field that no write between may reach (WRITES, by field and
    by object root), ending at the frame, an argument, an uncounted value
    or an owner not taken in between;
  - an **owned** `s` holds while no instruction takes it between the pair,
    no retirement or binder between may close or move it from a frame's
    slot, and no flush has stored `d`.  A snapshot home of `d` becomes a
    `DUP` home of `s`: an exit stores `s`'s one count once;
- no `trace.Flush` stores `d` as a home, whatever `s` is: a flush stores
  words only, and the counted home that `s` would take there is not one.
  The pair stays.

`own.Close` declares no writes, only `releases`: a finalizer is queued and
runs at a drain, which is a call that declares its effects.  So a close
between the pair does not stop it.  An item loaded from a container
(`obj.LoadField L.items[i]`, borrowed, its keeper the container) and
duplicated is the same pair: when the trace neither writes the container's
items field nor takes its owner before the item's last use, the Dup and its
Close cancel.

**Old values (pass 7).**  A store's keeper claim is proved: the keeper is
an earlier load of the same access that takes no count, and WRITES finds no
write between it and the store that may reach the access.  Otherwise the
verifier refuses the trace.  Pass 7 counts a `DUP` home as a hold, and
rejects an unbalanced result: a Dup removed without its Close, or a pair on
an owned source whose Dup is a home in a snapshot between.

**Representation selection.**  Unboxed values live in the compiler's home
map and across the backedge.  The first walk records, for each home the
loop writes, the rep of its value at the iteration's end.
- **Phis.**  In the second walk, a loop-carried home gets a phi of rep R
  when its logged tag at the first read is R's word kind (§4.6) and the
  first walk ended with an R value in it.  The compiler loads the slot,
  guards its kind and unboxes once.  In a loop that is not peeled the phi
  takes that value.  In a peeled loop (below) the phi's entry value is the
  home's value at the peeled iteration's end, in the phi's rep and with its
  kind guarded, as the backedge converts a back value.  At the backedge, a back value of rep R is used as it is, and a
  word back value has its kind guarded and is unboxed.  Any other home
  keeps a word phi, and a word phi whose back value is unboxed gets that
  value boxed at the backedge.  An unboxed phi owns nothing, and a double
  phi is `NotNaN` at every snapshot in the loop.
- **Homes.**  `set_home` stores the unboxed value of a box:
  `FromIntScaled(s)` gives `s`; `FloatWord(z).hit` and `DoubleWord(z)` give
  `z`; `TagIndex(i)` gives `i`.  A read of an unboxed home (`read_slot`)
  returns the rep's box as pure IR: it folds, and CSE shares it within the
  iteration.  The consumer's unbox folds through `inverse` (§4.3) to the
  value, and a box that no one uses is dead.  So `x = x * a + b` leaves
  `IntScaled`, `FromIntScaled`, `AsDouble` and `FloatWord`'s word out of
  the loop body.  `-X trace_dump` shows the phi as `Scaled` or `F64`.
- **Snapshots and flushes** hold the unboxed value (§6.5).
- **Same-tests reduction.**  A deciding test of two operands that
  declares the same facts of each, when the facts hold of one operand,
  becomes the test of the other alone.  So `val.BothInlineInt %w, %x` with
  `%w` known an inline int is the test of `%x`, and a box read only for
  the test is dead.
- **`sufficient(...)` folds.**  A row with sufficient sets (§4.3) folds to
  true when one set holds of the operands' facts, and to false when every
  set has a failing fact and the sets decide.  `val.FloatOperands` of a
  `val.FloatWord` result folds this way.
- **Per-operand admission.**  The log compiler admits a guarded test row
  that declares `sufficient(...)` sets (`admit_operands`).  When the
  logged operands satisfy a set, each operand that lacks the set's fact
  gets the kind guard of its logged tag, if that tag's fact is named for
  the operand by the sets and implies the set's fact.  Of the sets that
  the log satisfies it takes the one that needs the fewest guards.  The set
  then holds by facts, so the joint guard folds away and the joint test is
  dead: `val.FloatOperands` of two inline floats becomes two float guards.
  - It runs before the word's effects, at the joint guard's point and with
    its snapshot.  After the effects the joint test stays.
  - An operand logged as an inline int keeps the joint test, which admits
    an int or a float.  No set names `val.IsInlineInt`, and an int-logged
    operand is often a float on later runs.  When a later run passes an
    int where the log had a float, the float guard exits before the word,
    and the exit can grow a side trace.
  - One word's float guard (`val.BothInlineFloat %v, %v`) lowers to one
    range compare, `v - OFFSET < INT_BASE - OFFSET`, and the guard takes
    its flags.

**NaN at the boundary (pass `nan`, mask bit 256).**  A double needs
`val.NotNaN` only where it becomes a word.  The pass runs after dead code
elimination and is linear.  It erases each `val.FloatWord` whose word
nothing uses and whose double has no use that needs `NotNaN`.  Those uses
are:
- an operand of an op that `requires(val.NotNaN)` (`val.DoubleWord`: a
  box, a flush's box, a word argument);
- the entry or back value of a `not_nan` phi.

A snapshot home needs none: the exit restores a NaN as an immortal float
(§6.5), and a side trace's entry kind for a double home is inline float
only where `NotNaN` holds.  Double arithmetic, compares and truth tests
compute on a NaN as the interpreter's float arms do.  So `a * b + c`, whose result is boxed,
keeps one check, on the result's `val.FloatWord`.  Two sweeps mark and
erase.  The pass reads `requires` from the op table.

**Alternatives considered.**
- *A check at the producer whenever a snapshot holds the double* keeps a
  check on every link of a chain, since the check's own snapshot holds the
  intermediate.
- *One immortal NaN* loses the NaN's sign.  Two keep it.
- *Checking at the box*, with `val.DoubleWord` as a checked op, costs the
  same on a straight line and needs a new box form.

**Loop peeling (pass `peel`, mask bit 512).**  A loop compiles as an
entry, the peeled iteration, trace.Loop with its phis, and the loop.  The
log compiler's second walk goes over the log twice, once before
`trace.Loop` and once after it, through one emitter.  Without the bit, in
a side trace, or when the first walk's iteration exceeds
`_PyTRACE_PEEL_MAX_INS` (4000 instructions), the loop is not peeled: its
`trace.Loop` and phis follow the loads.
- **The peeled copy** starts from the entry state: the same loads, kind
  guards and unboxes.  A home that the iteration writes is dirty from the
  start with its entry load, which took the slot's count, as in a side
  trace's start.  It ends with the carry, each loop-carried home's end
  value converted to the phi's rep, and the poll of the backedge word.
- **The loop copy** starts from the loop-head state: a loop-carried home
  holds its phi and is dirty, a home the loop only reads holds its entry
  value, and a temporary the iteration clears holds NULL.  The copies
  share logical frames.
- **The emitter carries its tables across `trace.Loop`**: the CSE table,
  the loads table, FACTS, ROOTS and WRITES.  A rule that answers with a
  value from before `trace.Loop` gives it to the loop.  That is sound for
  every iteration only if the value is **invariant**.
- **Invariance** is decided once at `trace.Loop`, by one forward walk over
  the instructions before it:
  - entry values, constants, `trace.Thread` and `trace.Frame` are
    invariant;
  - a pure op is invariant when the word roots of its operands are;
  - a load that takes no owner is invariant when its operands are, and
    WRITES finds no write in the peeled copy that may reach its access.
    The loop's writes are the peeled copy's, so a `runs_python` call, which
    writes every field, kills every load;
  - nothing else is: calls, allocations, `own.*`, stored values.
- **Admission.**  A rule's answer from before `trace.Loop` that is not
  invariant is refused, and the loop emits its own instruction, which then
  serves the rest of the loop.  A guard over invariant loads is invariant
  by CSE: its compare is the same instruction as the peeled copy's.  So
  type, version, dict-keys, `IsExact` and kind guards of invariant values
  leave the loop.  A load that a write in the loop may
  reach stays.  Forwarding from a store does not cross `trace.Loop`.
- **The post-check.**  After the loop copy the compiler asks WRITES, for
  each peeled load the loop took, whether a write in the loop may reach it.
  A loop write's object can be a phi where the peeled one was an entry
  value.  If a write may reach it, the compiler refuses the trace and names
  the load.  This is not expected to fire.
- **Cost.**  Peeling doubles the emitted iteration: 1.8 times the code per
  root trace over the 29 kernels, and a short loop pays the peeled
  iteration at each entry.  Each step is linear in the iteration, and the
  invariance walk adds one WRITES query per load.
- *Alternatives considered.*  LuaJIT's copy-substitution over IR needs a
  substitution of every snapshot, continuation and frame, and bypasses the
  log compiler's decisions.  Moving instructions out of the loop needs a
  second ownership and snapshot story.  Phis on non-home values are the
  next step (§8.3).

**The registry.**  A rule and a whole-trace pass are rows of one registry.
- Each optional pass has a bit in a mask.  Mask 0 switches off every
  optional pass and leaves the mandatory lowering, compaction and the
  verifier.
- The driver runs the passes in order.  After each it commits the pass's
  edits, counts its work, dumps the trace under `-X trace_dump=passes`,
  and, in a build with assertions, runs the verifier and pass 7 and
  refuses the trace naming the pass that broke it.
- A pass reaches instructions through one stepping function and one
  walker, and asks analyses (roots, facts, uses, writes) that answer in
  O(1) or O(log n).  So each pass is linear or n log n in the trace and
  its snapshots by construction.  A test counts each pass's work on five
  shapes at three sizes and fails if a 4x step grows it more than 6x; the
  register allocator is in it.
- One fact analysis serves the compiler, the rules, the passes and the
  backend (§3.2).  Its facts are of values and never die.

**The trace IR in memory.**
- **Instructions.**  An instruction is 24 bytes:
  - an op;
  - a rep and an ownership state;
  - its operands, as 16-bit references into an operand pool;
  - a snapshot;
  - a keeper;
  - a field;
  - one immediate.

  A trace is a line with at most one loop, so trace order is dominance
  order.
- **Named views and builders.**  Every op's operands and immediate are
  named, from its `.rop` signature or its `TRACE_OPS` row.  Readers take a
  generated view (`_PyTraceV_<op>_of(ir, k)`: `v.a`, `v.b`, a constant's
  `value`, a field op's `at`), which an assert build checks is that op.
  Hand emissions use a generated builder with named parameters.  Only the
  walker, the rewriter, compaction and dumps treat every op alike, through
  the generic `_PyTraceIR_Operands`.
- **The compile zone.**  A compilation's memory comes from one zone: the
  trace's arrays, every analysis and pass, the rewriter's tables, and the
  verifier's and the backend's scratch.  The zone is a chunked bump
  allocator held by the thread's recorder and reset after the trace is
  installed, as V8's Zone; no pass frees anything.  The compiled trace,
  its exits with their frames, homes, releases and continuations, and its
  inlined codes are one block, sized before code generation.

`InternalDocs/trace_passes.md` states the registry, the masks, the cost
rule and the steps for adding a pass.

Extensions on the same IR (§8.3):
- **Allocation sinking**: an `obj.Allocate` and its stores that never
  escape are removed.  Snapshots carry the fields, and exits materialize
  the object with the same `obj.Allocate`.  Applied to `frame.Allocate`,
  this gives virtual frames.
- **Register-passing side-trace links.**

### 6.9 Traces of the examples

Notation is that of §4.1: `%f0` is the root frame, `#sN` a snapshot,
and `; home f0.x = %v, dirty` a slot-map entry, which is compile-time
state rather than an op.  Dumps are collapsed (§4.4) except the one
marked full.  The arms are those of §3.11.

**`py.Add.Int`.**  The log says `x`, `y` and the old `dst` are inline ints.

```
#s0 = trace.Snapshot before w12 py.Add.Int
%1  = obj.LoadField %f0, Frame.slots[x] : B
      trace.Guard val.IsInlineInt(%1) #s0
%2  = obj.LoadField %f0, Frame.slots[y] : B
      trace.Guard val.IsInlineInt(%2) #s0       ; val.BothInlineInt then folds to true: no guard
%3  = val.IntScaled %1 : Scaled51
%4  = val.IntScaled %2 : Scaled51
%5  = arith.AddChecked %3, %4 #s0 : Scaled51   ; the cold overflow case is the fused guard
%6  = val.FromIntScaled %5 : O
      ; home f0.dst = %6, dirty                  ; stored only at a trace.Flush or an exit
                                                ; own.Close of the old dst: an inline int, removed
```

The machine code is `shl`, `shl`, `add`, `jo`, `shr` and `or`, with no
memory access.  A sum consumed by the next numeric word stays in scaled
form.

**`py.GetAttr.Shape`, full.**  The collapsed form and the line-by-line
lowering are in §4.4.  With `-X trace_dump=full`, each op shows its
provenance:

```
#s1 = trace.Snapshot before w14 py.GetAttr.Shape
%1  = obj.LoadField %f0, Frame.slots[obj] : B             ; w14 frame.Use
%2  = val.IsObject %1 : Bool                               ; w14
      trace.Guard %2 #s1                                   ; w14 cf.Check
%3  = val.AsObject %1 : Obj                                ; w14
%4  = obj.LoadField %3, Object.type : Ptr<Type>            ; w14 obj.TypeIs
%5  = obj.LoadField %4, Type.version : U32                 ; w14 obj.TypeIs
%6  = arith.Eq %5, 1234 : Bool                             ; w14 obj.TypeIs
      trace.Guard %6 #s1                                   ; w14 cf.Check
%7  = obj.AddressAt %3, 16 : Obj<InlineValues>             ; w14 obj.ShapeIs > obj.InlineValues
%8  = obj.LoadField %7, InlineValues.shape : U8            ; w14 obj.ShapeIs
%9  = arith.Eq %8, 3 : Bool                                ; w14 obj.ShapeIs
      trace.Guard %9 #s1                                   ; w14 cf.Check
%10 = obj.LoadField %7, InlineValues.values[2] : B         ; w14; an interior borrow of %3
%11 = val.IsInlineFloat %10 : Bool                         ; w15's logged kind
      trace.Guard %11 #s1
      ; home f0.dst = %10, dirty                           ; w14 frame.Publish
```

The kind guard at the load turns the `own.Dup` and the consumer's later
`own.Close` into nothing (TraceMonkey's type-specialized loads
*(memory)*).  It resumes before the word, because nothing visible has
happened.

**`py.Call.Exact`, inlined** (spectral_norm's `eval_A(i, j)`; the frame
event gives function version 77):

```
%10 = obj.LoadField %f0, Frame.slots[fn] : B
      trace.Guard frame.DefaultEvalFrame(%thread) #s3
      trace.Guard obj.FunctionVersion(%10, 77) #s3
      trace.Guard frame.Space(%thread, 0x60) #s3      ; frame.ExactPositional folds: 2 args per feedback
%15 = frame.PushExact %thread, %f0, fn, args : NewFrame
      frame.Enter %15
      trace.PollGuard #s4                            ; #s4: before the callee's py.Resume
      ... eval_A's body ...
%20 = ...                                            ; the return value, an inline float
      frame.Leave                                    ; the own.Close of the inline-int locals removed
%21 = obj.LoadField %f0, Frame.return_pc : Ptr
      trace.Guard arith.Eq(%21, w31) #s5             ; the caller's continuation
      ; home f0.dst = %20, dirty
```

Collapsed, `frame.PushExact` is one line.  Its expansion is one
`frame.Allocate`, the `obj.InitField`s of the header, and an `own.Take`
and `obj.InitField` for each of the two slots, `own.TakeRange` being
unrolled for the constant argument count.

**`py.ForIter.List`.**  The log shows the item edge.  A macro with cases
prints expanded, because each of its edges becomes a separate guard.

```
%1  = obj.LoadField %f0, Frame.slots[pair.receiver] : B
      trace.Guard obj.IsExact(%1, list) #s6            ; before the loop
%2  = obj.LoadField %f0, Frame.slots[pair.cursor] : B
      trace.Guard val.IsTaggedIndex(%2) #s6
      trace.Loop
%3  = trace.Phi %2, %10
%4  = val.UntagIndex %3 : Size
%5  = obj.LoadField %1, List.size : Size
      trace.Guard arith.LtU(%4, %5) #s6               ; the end edge resumes py.ForIter.List in baseline code
%6  = obj.LoadField %1, List.items : Ptr<Array<V>>
%7  = obj.LoadField %6, Array.items[%4] : B
%8  = own.Dup %7 : O
      ; home f0.item = %8, dirty; own.Close of the old item
%9  = arith.Add %4, 1 : Size
%10 = val.TagIndex %9 : O
      ; home f0.pair.cursor = %10, dirty
      ... body ...
```

**Object-model operations at work: `self.x += 1`.**

```python
for i in range(n):
    self.x += 1
```

The words are `py.ForIter.Range`, `py.GetAttr.Shape`, `py.Add.Int`, and
`py.AttrWrite.Shape`, whose store macro makes the same two checks.  One
iteration as emitted, before optimization:

```
      trace.Guard obj.TypeIs(%self, V) #sa             ; py.GetAttr.Shape
      trace.Guard obj.ShapeIs(%self, S) #sa
%iv = obj.AddressAt %self, k : Obj<InlineValues>       ; k: the type's tp_basicsize
%x  = obj.LoadField %iv, InlineValues.values[i] : B
      trace.Guard val.IsInlineInt(%x) #sa
%xs = val.IntScaled %x : Scaled51                      ; py.Add.Int
%ys = arith.AddChecked %xs, 1 #sb : Scaled51
%y  = val.FromIntScaled %ys : O
      trace.Guard obj.TypeIs(%self, V) #sc             ; py.AttrWrite.Shape
      trace.Guard obj.ShapeIs(%self, S) #sc
%iv2 = obj.AddressAt %self, k : Obj<InlineValues>
%old = obj.StoreField %iv2, InlineValues.values[i], %y : O
      own.Close %old
```

| Pass | Effect | Why it is sound |
|---|---|---|
| CSE and guard elimination | the store's `obj.TypeIs` and `obj.ShapeIs` expand to the same loads and compares as the load's, and `%iv2` is `%iv`, so its guards go | the only write in between, `obj.StoreField` of `InlineValues.values[i]`, kills facts over that field only |
| Refcount elision | `own.Close %old` goes | `%old` is `%x`, an inline int |
| Peeling and invariant code motion (§6.8) | the type and shape checks leave the loop | `self` is invariant, and nothing in the loop writes `Object.type`, `Type.version` or `InlineValues.shape` |
| Store-to-load forwarding across the backedge (next step, §8.3) | the next iteration's `%x` is `%y`, a `trace.Phi` on a value that is no home | no other write to the field and no `runs_python` in the loop |

After CSE the loop body is: one type-version check, one shape check, the
slot load with its kind test, the checked add, the store, and the range
step.  With peeling it is the checked add, the store, and the range step.
The store stays, because other code can see the object.

**Object-model operations at work: raytrace's Vector temporaries.**
`reflectThrough` runs `d = normal.scale(self.dot(normal))`, then
`d.scale(2)`.  Both are method calls, so they are inlined, and so is the
`Vector(...)` construction (`py.Call.Init` with `__init__`):

```
%v  = obj.Allocate Vector, 0 : O                        ; py.Call.Init
%vi = obj.AddressAt %v, 16 : Obj<InlineValues>          ; Vector's tp_basicsize
      obj.StoreField %vi, InlineValues.values[0], %kx   ; __init__, and [1] %ky, [2] %kz
%dx = obj.LoadField %vi, InlineValues.values[0] : B     ; in d.scale(2)
...
%w  = obj.Allocate Vector, 0 : O                        ; and its three stores of 2*%kx, 2*%ky, 2*%kz
      own.Close %v                                      ; d dies at return
```

| Pass | Effect |
|---|---|
| Guard elimination | `d`'s `obj.TypeIs` goes: `obj.Allocate` gives it the constant class.  Its `obj.ShapeIs` goes when the slot-adding store in `__init__` is a visible macro, since the trace then knows the shape it leaves. |
| Store-to-load forwarding | `d.x`, `d.y` and `d.z` are the values just stored, so the loads go |
| Refcount | `own.Close %v` reaches zero on its cold path: a C deallocation, no Python |
| Allocation sinking (extension) | `%v` never escapes, so its `obj.Allocate`, its three stores and its `own.Close` are removed.  A snapshot that needs `d` carries {Vector, %kx, %ky, %kz}, and the exit handler materializes it. |

Temporaries made inside `Vector.__sub__` and `__add__` stay inside
opaque operator calls, until the operator arms enter frames in place
(§8.3).

### 6.10 Backend

- **Files.**  The backend is split at the target boundary.
  `pycore_trace_target.h` is the interface.  `trace_backend.c` holds the
  buffer, labels, fixups, unwind rows, exit sites, phi moves, the call
  sequence, the lowering and exit loops and `_PyTrace_Compile`.
  `trace_alloc.c` holds liveness, the scan and parallel moves.
  `trace_abi.c` holds the ABI classifier.  `trace_x64.c` holds the
  register file, the SysV and tail tables, the constraint table, the
  encoder, instruction selection, the prologue, exit stub and handler, and
  `Patch`.  Pools, preserved sets and argument registers come from the
  target's tables, and the neutral files name no register
  ([externs and the call backend](externs-and-call-backend.md)).
- **Emitter.**  A direct x86-64 emitter, with forward linear-scan
  allocation over the SSA order.  An interval ends at the last use or the
  last snapshot reference.  Doubles go to XMM registers and the rest to
  GPRs, except `rbp`.
  - A spilled interval goes into a bucket by the position where it ends,
    and expires once, there.  Its slot returns to a free list and a later
    interval reuses it.  A slot holds one interval at a time, and an
    exit reads a value from its slot while the interval, extended by the
    snapshots that name it, lasts.  The allocator is linear by
    construction.
  - The spill frame, with the saved registers, is bounded to one page
    (4,096 bytes).  A trace that needs more is refused, and its recording
    aborts with cause `frame`.
- **Lowerings.**  The op table marks 79 ops for lowering to `x64`
  code: the `val` ops, the `arith` ops (the machine-lowered externs
  of §3.7), `obj.LoadField`,
  `obj.StoreField`, `obj.InitField`, `obj.AddressAt`, `own.Dup`,
  `own.Close`, `frame.MarkDeparture` and the `trace` ops.  279 other rows
  are called out of line, each under its extern's own C symbol and
  signature.  13 rows have no lowering, and the compiler refuses a loop
  that needs one: rows that take a value span, which the compiler does not
  gather, transfer rows, and rows with a parameter that has no C type.

  Each machine lowering is tested against the op's C lowering on
  generated values.
  - `val.DoubleWord` is a `movq` and an offset.
  - `val.FloatWord` is the NaN guard, so it stays a root.  When its word
    is unused it gets no register and emits only `ucomisd; jp`.
- **Contract data.**  The op table gives each row `home` (the requirements
  pass 7 proves of a frame slot's value) and `nwitness` (its witnessed
  requirements).  The IR holds `_PyTraceDep {at, by, want}` records beside
  `elided`, which the rewriter remaps like it, and pass 7 proves them
  (§3.2).
- **Call layouts.**  The generator writes each called row's C signature
  into the op table as a `_PyTraceCSig`: up to 8 arguments, each an
  integer (with width and sign), a pointer, a double or an aggregate by
  value (its size and which eightbytes hold only doubles), and a result of
  0 to 3 words.  `_PyTraceAbi_Classify` (`trace_abi.c`) turns a signature
  and the target's ABI tables into a `_PyTraceCallLayout` by the SysV
  rules:
  - an integer or pointer takes the next integer argument register, a
    double the next XMM register, and either goes to the next 8-byte slot
    of the outgoing area when its class has none left;
  - an aggregate of at most 16 bytes takes registers, one part per
    eightbyte by class, when both classes have the registers it needs;
    otherwise the whole aggregate goes to the outgoing area, and later
    scalars may still use registers;
  - an aggregate over 16 bytes goes to the outgoing area;
  - a result of one or two parts returns in the result registers of its
    classes; a result of three words is written to memory through a hidden
    pointer in the first integer argument register.

  Each part is a register or a slot of the outgoing area
  (`_PyTRACE_LOC_ARG`).  The layout gives the stack bytes, rounded to the
  stack alignment.
- **One call sequence.**  `_PyTraceCodegen_Call` is the one place that
  emits a call: the rows, the unfollowed case's `_PyTrace_DropPayload`, the
  exit handler's `_PyTrace_Exit`, the cold close's `_PyTrace_Dealloc` and
  the `Py_REF_DEBUG` ref helpers.  It takes a signature and one source per
  argument (a value's location, an immediate, a stack word or a stack
  address) and works in order:
  1. classify the call;
  2. store the stack arguments, copying an aggregate's words from its
     address, and stage the register eightbytes of aggregates after them,
     so no register source is lost;
  3. move the register arguments that come from values, as one parallel
     move;
  4. load the register arguments that read no register (immediates, stack
     words and addresses, staged eightbytes);
  5. call.

  The outgoing area is the bottom of the trace's frame, sized by one
  linear pre-pass over the called ops.  The frame above it holds the
  tstate, frame and exit number, the spill slots, the **result area**, the
  struct slots and the exit state.  The target's `Call` emits a direct
  rel32 call.  Code memory is placed within rel32 reach of libpython's
  text, where every call target is; placement refuses a trace whose call
  does not reach (`place()`).  There is no PLT path.
- **Direct calls and their outcomes.**  A called row passes its operands
  in the extern's own C types: a scalar or word in its class, a recipe as
  an aggregate by value, in memory.  The out parameter comes last: the
  op's IR out slot when the trace reads that memory later, otherwise the
  result area.  A memory result takes the result area's address as the
  hidden argument.  The result area is a region of the frame that the
  backend owns.  Words 0 to 2 receive an out parameter or a memory
  result; word 0 also keeps a slot row's out-slot address across the call;
  words 3 and 4 save the honesty scope in assert builds, which the call
  sequence stores inline through `r11`.

  What a call leaves is a set of numbered parts: R0 and R1 (the result
  registers), M0 to M2 (the result area's words) and SLOT (the IR out
  slot's address).  Each case's outcome is data in the op table
  (`_PyTraceCOutcome`): up to two tests of parts, each at the C width and
  sign (true, false, null, nonnull, zero, the sign tests, or the part
  equals the case's index), and a payload part.  The generator writes them
  from the convention.  A narrow result is tested at its width and
  extended once where it is kept.  A `case_payload` convention has the C
  function return `{int64_t index; T payload;}`, as `arith.FloatPower`
  does.  One decoder, `_PyTrace_CallOutcome`, serves the unfollowed
  owner's drop, a continuation exit after a call and the evaluation
  adapters.  The backend emits only the tests of the followed case.

  The folder and the evaluation mode, which run a row from C, call it
  through the row's **evaluation adapter** `_PyTraceEval_N`, named by the
  op table's `eval` field.  An adapter takes the operand words, converts
  each to the extern's parameter type (an integer by cast, a pointer
  through `uintptr_t`, a double from its bits, a struct as the slot's
  address, an out slot as the last operand), calls the extern and writes
  the parts.  So no C code calls a function through an incompatible
  function type.  The 10 rows with more than six integer arguments are
  callable, and no loop compiles with one yet (#802):
  `own.RetireSources` has no lowering and refuses the supers' paths; the
  `f(*a)` recorder aborts at `py.CallEx.Py`; and `len(*t)` refuses on
  `py.CallEx.NonPy`'s unsettled `^Prepared` edge.
- **Register manager.**  Allocation reads a constraint table, a row per
  machine op in `trace_x64.c` (a missing row refuses the trace):
  - the operands' need: in a register, or any location;
  - whether the result may take operand 0's register when it ends there;
  - flags: the op writes the phis' registers (`trace.Loop`), or calls C
    in this build (`own.Dup` and `own.Close` under `Py_REF_DEBUG`);
  - the fixed registers it clobbers per class.

  An assert build checks each lowering: every register the encoder wrote
  must be scratch, a declared clobber, the result, the phis' or, for a
  call, caller-saved.
  - **Constants.**  A `trace.Const` has no interval, register or slot.
    Its location is an index into the trace's constant table.  A GPR use
    is an immediate where the lowering takes one, else a load.  An FPR use
    is a `movsd` from a RIP-relative pool after the exits.  Exits read the
    table through `trace->consts`.
  - **Values that cross calls.**  A value that crosses a call takes a free
    callee-saved register if there is one.  Otherwise it is split: its
    slot is stored once, at its definition, and a register holds it over
    each call-free segment of its uses (a **hold**), loaded from the slot
    before its first use there.  A hold never evicts another interval and
    never crosses a call, a loop header or a backedge.  Call arguments,
    phi arguments and snapshot references read the slot, so an exit sees
    the current value in its slot.
  - **Fixed registers.**  Prefix counts of the clobbers of `rax`, `rcx`
    and `rdx` decide where a value may live.  `idiv` and variable shifts
    then use those registers directly, with no `push` or `xchg`.
  - **Hints.**  Three hints guide the scan, never evicting: a call's
    result takes its result register, a value that ends as call argument
    i takes argument i's register, and a result with no snapshot may take
    operand 0's register.
  - **Cost.**  Liveness, the hold pre-pass, the prefix counts and the
    hints are each one linear walk, and a position's work is bounded by
    the register count and the holds that start there.
  - Known gap: a use that reads the slot in place, then a use that needs
    a register, reload one split value twice (nbody has one).
- **Unwind rows** name callee-saved registers by hardware number, which
  equals the DWARF column for rbx and r12-r15 only.  The register file
  gives the DWARF column of each register, and every stack adjustment has
  a row.
- **Entry and exit.**  A trace is entered by a tail call from a baseline
  backedge copy.  Its prologue reserves a spill area, recorded in its
  FDE.  It leaves only through exit stubs, links and side traces, each
  restoring the stack pointer and tail-calling (§5.3).
- **Shared with the baseline**: code memory (`jit_memory.c`), unwind
  registration (`_PyJitUnwind_Register`) and the perf map, so gdb,
  faulthandler and perf see traces as they see units.

**Alternatives considered.**
- *Copy-and-patch micro-stencils*: stencils fix operands in memory or in
  fixed registers, so values cannot stay in registers across operations.
  Upstream's tier-2 JIT has this shape.
- *LLVM*: build dependency and compile latency.
- *Whole-arm stencils in traces*: that is the baseline again, with
  exits.
- *Backward allocation as LuaJIT does* *(memory)*: better code for less
  work, but harder to debug.  It is the next step if the forward
  allocator's code is poor.

### 6.11 Side traces, linking and invalidation

- **Side traces.**
  - Each exit counts down from `T_side`.  Raise exits, end exits and
    every exit of a trace at depth 8 are never armed.  At zero, the
    handler writes the homes and starts a recording that sets the
    recording bit and resumes at the exit's word in the observing
    evaluator.
  - The compiled side trace becomes the parent exit's link.  The stub is
    not patched.
  - The link goes through memory: the exit handler writes the homes, then
    `link_step` returns the side trace as the target, and the side trace
    begins with loads.  It keeps every entry guard, because it folds none
    of the parent's facts.  A compiled transfer from the exit to the side
    trace would replace `link_step` (§8.1).
  - Limits: 100 side traces per root, depth 8; an exit whose side trace
    aborts 4 times is blacklisted.
  - In a peeled root (§6.8) each copy has its own snapshots, so an exit of
    either copy resumes at the same baseline word with its own homes and
    grows a side trace.  The side trace links to the root's start, so a
    linked return runs the entry and the peeled iteration before the loop.
- **Nested loops.**  An inner loop's exit at its end grows a side trace
  that runs the rest of the outer iteration and links back to the inner
  trace, forming a trace tree.  For nbody's inner loops of 10 and 5
  trips, this keeps the outer loop in compiled code.
- **References.**  A trace holds strong references only to the code
  objects it inlines.  Functions, types and instances are guarded, never
  held.
- **Invalidation.**  Every guard is a check, so a running trace cannot
  become unsound.  A trace is unlinked when:
  - its root code dies;
  - a code it inlines becomes observed;
  - its unit is superseded (the new unit's backedge copy is patched
    again);
  - it exits too often.

  Its memory is reclaimed by the baseline's departure-window protocol: no
  thread may be inside it.  The manager drains its dead list where a root
  or side recording starts, as well as where a thread leaves its
  outermost activation, which a main thread never does.  A dead trace
  survives the drain while any thread's frame chain holds its root or
  inlined words, or while a thread is in a departure window.

### 6.12 Integration

- **Entry** is only from baseline code, through the patched backedge
  copy of `py.Jump.Warm`; a loop running in the interpreter reaches its unit
  by OSR first.  The counter is a hole in the copy, bound to a
  per-backedge word in the unit.  The `.rop` text of `py.Jump.Warm` is
  unchanged; the stencil binds its warm-up row differently, as it does
  for `IR_JIT_EVENT_AT`.
- **Exits** read their target at exit time, so a trace depends on no
  particular unit, and resumes at the word whatever arm it then holds.
- **Observation.**
  - Observed code is never recorded and never runs a trace.
  - When monitoring turns on, the eval breaker is set, and a running
    trace exits at its next poll guard, where the interpreter switches
    evaluators.
  - An inlined return guards its caller's continuation, so a caller
    whose `return_pc` the monitoring walk rewrote exits there.
- **Generators.**  A loop inside a generator's own code is traceable if
  it does not yield; generator frames live outside the arena.
- **Exceptions.**  A `try` whose body does not raise is traced; handlers
  are not.
- **Free threading.**  Tracing is compiled out under `Py_GIL_DISABLED`.
  The arguments of §6.5 (homes change only through parked writes; heap
  facts die at calls) assume another thread runs only when this one
  drops the GIL inside a call.  The templates keep every arm's
  `locked(...)` macros, because they are the arms.

## 7. Validation

| Check | What it catches | When |
|---|---|---|
| Reference evaluator against the build (`rop_eval.py`, `rop_differential.py`, `test_rop_eval`): every arm on generated operands (every tag class, objects of each layout) | an arm or macro that disagrees with its C | every DSL change |
| Template evaluation mode against the interpreter arm, every traceable arm: the trace lowering of each body against its C lowering | a template that disagrees with its arm | every generator change |
| Each op's `x64` lowering against its C lowering on generated values | a wrong machine lowering | every backend change |
| Log replay with perturbation (edges flipped, kinds changed) | compiler errors on paths not seen | every compiler change |
| Differential runs: kernels and the smoke set with `PYTHON_TRACE=off` and `always` | wrong traces | every tracing change |
| `PYTHON_TRACE=exits` (seeded random guard failures) and `deopt` (exit at every snapshot point) | wrong snapshots and owners at exits | every tracing change |
| Exit fuzzing: generated loop bodies with types switching mid-loop, lists mutated by callees, `__del__` and weakref callbacks, `f_locals` writes from Python and from C, deep recursion through residual sites, `sys.settrace` turned on mid-loop | parking, finalizer-queue and invalidation errors | every tracing change |
| Finalizer timing: the upstream tests that read a finalizer's effect in the next statement, run with `PYTHON_TRACE=always` | a tier draining later than the interpreter | finalizer and tracing changes |
| Heap-fact audit (assert builds): after each `own.Close`'s zero path, recheck the live heap facts a trace relies on | a deallocator that changes reachable state | tracing changes |
| Injected allocation failure (`set_nomemory` tests) under every tier | a wrong generated raise point | allocation and tier changes |
| Refleak runs (`-R 3:3`) of the trace tests and loop-heavy modules | ownership errors at exits | tracing changes |
| Full suites, release and `--with-assertions` builds, with `PYTHON_TRACE=on` and `always` and the baseline `on` | everything | at each join |

The smoke set gates each unit, and the full suites gate each join, with
the regrtest timeouts of the standing rules.  Timing is recorded, not
gated.

**Free-threaded protocols are checked by the generator only.**  The tree
states the free-threaded rules for list items, cells, the `disturbed`
byte, parked owners, `locked(...)` macros and the call-target `seen`
counter.  They are ports from upstream (`_PyList_GetItemRef`,
`_PyCell_GetStackRef`, `_Py_TryIncrefCompareStackRef`: try-increfs, and
relaxed or release stores as in `_STORE_SUBSCR_LIST_INT`), written by
reading.  No free-threaded build compiles or runs them.
- The `free_threaded` bodies of two-body macros (§3.7) and the
  `build(free_threaded)` rows are checked by the generator: both bodies
  parse, verify against the one header, reach every declared case between
  them, and flatten and lower per build.  Only the GIL build compiles
  them.
- The other rules stay unchecked at run time.

## 8. Next steps

The tracing JIT's steps come first, because they close the gap on loops
that call.  The remaining helpers follow, and the extensions come last.
Sizes are guesses: S is about 2-4 agent-hours, M 4-8, L 8-16.  Each item
leaves the interpreter and the baseline passing.

### 8.1 Tracing JIT

The recorder, the trace manager, the backend, compilation from the log,
the optimizer with its pass framework, one fact authority, side traces,
residual calls, inlining, visible arithmetic, representation selection
for ints, doubles and indexes, and the checked contracts (§3.2) are in
place.  The next steps follow.

| # | Item | Goal | Size | Depends on | Unblocks |
|---|---|---|---|---|---|
| 1 | **Remaining representations** | A `BOOL` rep: the log records a bool kind, and its box takes two operands.  An `I64` to `SCALED` row, so that `range`'s index stays unboxed (§4.6). | S-M (Opus) | — | loop-carried bools and range indexes stay in registers |
| 2 | **The remaining refusals** | The loops the compiler refuses, by cause: `Binary.Generic` with object operands (no candidate admits); case trails for the branches that no log fact, edge or contract settles (`val.Present`, `val.OwnerPresent`, `ManagedDict == 0` in `py.AttrWrite.Instance`), bounded so that the log stays short; a row that logs `GetItemCached` by a deciding row, so that `GetItemFrameReady` admits; a list-subclass index candidate (`GetItem.Getitem` in deltablue's `projection_test`); a `Type.version` guard in place of re-running the versioned leaves of §3.2; value spans; loops inside inlined callees. | M (Opus) | — | the call-carrying loops still refused (deltablue, richards, logging) |
| 3 | **More frame entries** | The other `frame.Enter` sites inline (`py.GetAttr.Property`, `py.GetItem.Getitem`, `py.ForIter.Generic`, `py.CallEx`), the general retirement (`py.Return.Ordinary`) is compiled, and exits inside inlined frames grow side traces. | M-L (Opus) | 2 for `GetItem.Getitem` | calls through properties, `__getitem__` and iterators |
| 4 | **Compiled side-trace transfer** | A compiled transfer from a parent exit to its side trace replaces `link_step` and the trip through memory.  A linked transition costs about as many instructions as an exit to the baseline copy. | M (Opus) | — | gains on branchy loops |
| 5 | **Keyword-call names** | The names of a `py.CallKw` site become a constant of the word, so a trace sees them.  The generator places a trailing constant, and the readers of the call word's length follow.  Plan sites inline without it, since `call.PushPlan` binds the names. | M (Sonnet) | — | keyword calls at non-plan sites |
| 6 | **Pass 7's slow path** | The verifier's fallback over held owners and homes is quadratic.  It becomes an analysis query. | S (Opus) | — | the cost rule holds for every path |
| 7 | **Rules generated from the `.rop`** | The classes of pure and test rows that the rules read come from the facts declared in `.rop`, in place of hand-written classes over the op table. | M (Sonnet, Opus review) | — | new rows get rules without edits |
| 8 | **Heap dead-store elimination and narrowing** | Elimination of stores that no exit, call or finalizer can observe, which §6.7 keeps; then range analysis and overflow-check removal.  Each is a pass in the registry (§6.8). | M each (Opus) | — | gains on integer and object-writing loops |
| 9 | **Closing at another loop's trace** | A recording that reaches the header of another loop with a trace closes with a link to it.  A side recording from the exit of a module-level loop ends where its code leaves the loop's region, not at the length cap. | S-M (Sonnet) | — | traces that cross loops; no long recordings after a loop ends |
| 10 | **Externs and the call backend** | Bindings for builtins, the one `extern` form, the effect-driven re-entry classes, direct typed calls, the split backend and the register manager are built.  Open: the ten rows over six integer arguments compile in no loop (#802: `own.RetireSources` has no lowering, the `py.CallEx.Py` recorder aborts, `py.CallEx.NonPy`'s `^Prepared` edge is unsettled); `Frame` and `Thread` handles are not const in prototypes; honesty scopes do not check the baseline's stencils; one split value is reloaded twice when a slot-reading use precedes a register use (nbody); `call.CalleeBound` is a call, to be machine-lowered or hoisted; `builtins.IsInstanceOf` does not fold with known types; the interpreter calls a binding's adapter indirectly (richards +0.6%, deltablue +1.5% instructions).  Design: [externs and the call backend](externs-and-call-backend.md). | L | — | cheap native calls; `len`, `isinstance`, `abs`, `min`, `max` in traces; later `math` and extension modules |
| 11 | **The NaN edge in place** | `arith.BoxFloat` cannot fail, so the cold NaN edge of a float result compiles in place of an exit: the result is the immortal float, and the trace goes on. | S (Sonnet) | — | no exit on a NaN result |
| 12 | **`val.DoubleWord` as the full conversion** | `val.DoubleWord` takes any double, a NaN included, and lowers to the two-way box; `val.FloatWord` and the pass `nan` (§6.8) fold into it. | S-M (Opus) | 11 | one box form for doubles |

### 8.2 Remaining helpers

About 45 helpers still run as C externs, because they wait for constructs
that the DSL lacks.  Each becomes a macro over layouts when its construct
lands, with its C removed and the dynamic-instruction delta recorded.
They leave the C one by one as their constructs land.

### 8.3 Extensions after the first tracing JIT

In order of expected value; each one is a separate unit on the same IR.
1. **Operator arms that enter frames in place**, so the inlining rule
   covers `__add__` and its kind.  0.24 of raytrace's samples are in
   operator dunders.
2. **Phis on values that are no home.**  Store-to-load forwarding across
   the backedge (§6.9) needs a map from peeled values to their loop
   copies, and phi facts beyond the tag class.  Peeling's invariant code
   motion is in place without it.
3. **Hoisting the NaN-checked `val.FloatWord`** of an invariant double out
   of the loop, and **sharing twin exits**, the guards of the peeled and
   the loop copy that resume at one word with the same homes.
4. **Cheaper peeling for short loops**, which pay the peeled iteration at
   each entry (go: 1.007 of the unpeeled loop's instructions).
5. **Watchers** (dict, type, function) with a per-trace invalidation
   flag, so heap facts survive calls.
6. **Allocation sinking**, and with it virtual frames.
7. **Register-passing side-trace links.**
8. **Bounded unrolling of recursion and of short inner loops**, if
   measured worthwhile.
9. **Tracing generator transfers**, and function-entry traces if loop-less
   hot code is measured.

## 9. Expected effects and risks

### 9.1 Expected effect of the tracing JIT on its interpreter

These are estimates from Appendix A, not measurements.  Their error is
large.

| Kernel | Expected time | Why | With the extensions |
|---|---|---|---|
| nbody | 0.3-0.6 | float arithmetic on inline words in registers; inner loops in a trace tree | peeling, register links |
| spectral_norm | 0.4-0.7 | one inlined exact call per iteration, inline numbers | virtual frames |
| fannkuch | 0.7-0.9 | list loops; slicing stays extern calls | invariant `List.*` loads hoisted |
| float | 0.7-0.9 | all three loops trace with `py.Call.Init` inlined; `sin`, `cos` and `sqrt` are extern calls | allocation sinking of the Points |
| richards | 0.75-0.95 | 4 Python starts and 10 branches per iteration; homes survive its calls | watchers, peeling |
| deltablue | 0.85-1.0 | short loop bodies with calls | virtual frames |
| go | 0.85-1.0 | branchy (16% of branch events at biased sites); recursion and generic entries traced through residual calls and inlining | register links, peeling |
| raytrace, chaos | 0.95-1.05 | method-call temporaries visible but allocated; operator dunders opaque (raytrace 0.24 of samples, chaos 0.05) | operator arms in place, then allocation sinking: the main gain |
| deepcopy variants | 0.9-1.0 | generic entries inlined; time mostly in dict and copy externs | — |
| xml_etree_generate, xml_etree_process | 0.95-1.05 | the serializer's loop traced; its recursion residual | recursion unrolling |
| json, logging, pickle, xml parse and iterparse | 0.95-1.0 | the traced loops call C for most of the work | — |
| generators, coroutines, nqueens, comprehensions | 1.0 (nqueens and comprehensions to 0.9 on their other loops) | generator frames are not traced | generator transfers |

The runtime-model items cost the normal path little:
- **Parking** costs nothing on the normal path.
- **Removing the anchors** saves up to about 2% on call-heavy kernels
  (Appendix A.4).
- **The finalizer queue** adds one load and branch per `runs_python`
  extern call: about 0.06-0.17% of instructions on richards, go and chaos,
  offset where the same arms lose their `frame.RedirectStatus` check.

### 9.2 Risks

| Risk | Evidence | Mitigation |
|---|---|---|
| Exits dominate on branchy loops | richards 37% and go 16% of branch events at biased sites | side traces; exit-rate blacklisting bounds the loss |
| The log cannot settle a case | the generator check reports it per arm | case trails, or `cold` |
| Ownership errors at exits | the snapshot rules of §6.5 | the IR verifier, the `exits` and `deopt` modes, refleak runs |
| Residual calls cost more than measured, or recurse deep on the C stack | about 430 extra instructions measured | the C-stack guard; inlining (§6.6) |
| Real-frame inlining costs too much on call-heavy loops | an interpreted call and return costs about 249 instructions | measure the inlined call; virtual frames |

### 9.3 What to measure first

1. Traceable hot loops in the 29 kernels: closes, aborts by cause, log
   lengths, inline depths and residual sites, from the recording hook
   before any compiling.  Appendix A.3 is the upper bound.
2. Guard failures per iteration, by replaying logs in a guard-only check
   mode.
3. The monitored-speed cost of the recording bit.
4. The cost of the cold deallocation path on raytrace and chaos.
5. The cost of an inlined real-frame call against 249 instructions, and
   of a residual call against 430 extra.
6. Cold against warm time for every kernel at each join.

## Appendix A. Evidence

Measurements are on the release build of `pyjit/golden` (gcc 15.2),
single process under `nice`.  Scripts were scratch; each method is stated
so it can be repeated.

### A.1 Loops, branches and calls per iteration

Method: `sys.monitoring` callbacks (JUMP, BRANCH_LEFT/RIGHT, PY_START,
CALL, PY_YIELD) over one `run(loops)` after one warm run.  "Biased" is the
share of branch events at sites that go one way at least 95% of the time.

| Kernel | Backedges | Loops with 90% of them | Branches / iter | Biased | Python starts / iter | Calls / iter | Hottest loop: iterations, body (stack instrs) |
|---|---|---|---|---|---|---|---|
| nbody | 320k | 2 | 1.1 | 0.06 | 0 | 0 | 200k, 118 (inner, 10 trips) |
| spectral_norm | 681k | 2 | 1.0 | 1.00 | 1.00 | 1.01 | 338k, 12 |
| float | 300k | 3 | 2.0 | 1.00 | 1.00 | 2.00 | 100k, 8 |
| richards | 116k | 2 | 10.0 | 0.37 | 4.14 | 4.71 | 66k, 42 |
| raytrace | 368k | 6 | 3.4 | 0.47 | 7.80 | 7.63 | 122k, 11 |
| chaos | 151k | 4 | 3.0 | 0.52 | 1.59 | 2.65 | 60k, 49 |
| go | 456k | 20 | 5.7 | 0.16 | 2.02 | 2.60 | 95k, 60 |
| deltablue | 167k | 6 | 3.6 | 0.80 | 3.08 | 3.57 | 122k, 7 |
| generators | 1.57M | 2 | 0.2 | 0.33 | 0.06 | 0 | 754k, 4 (one yield per iteration) |

### A.2 Object deaths per iteration

Method: gdb breakpoints on `_Py_Dealloc`, `_PyFloat_ExactDealloc` and
`_PyLong_ExactDealloc`, counting the dying object's type and caller over a
small workload after three warm runs; backedges counted by
`sys.monitoring` in an identical run.  A *top-level* death is caused
directly by an arm or row; cascades inside another deallocator are not
counted.  "May reenter" means `_PyObject_DestroyMayReenter()` is true.

| Kernel (workload) | Backedges | Top-level deaths | per iter | May reenter, per iter | Main types |
|---|---|---|---|---|---|
| raytrace (20x20) | 14,283 | 20,238 | 1.42 | 1.42 | Vector 13,638 (12,840 at `py.Return.Empty`), Ray 3,738 |
| chaos (500 iters) | 15,409 | 22,264 | 1.44 | 1.44 | range and range_iterator 13,004, GVector 5,001 |
| go (10 games) | 25,092 | 7,494 | 0.30 | 0.018 | int 7,032 |
| deltablue (n=100) | 16,681 | 559 | 0.034 | 0.034 | OrderedCollection 526 |
| richards (1 run) | 116,271 | 2,344 | 0.020 | 0.020 | range_iterator 2,328 |
| spectral_norm (1 product) | 34,060 | ~530 | 0.016 | 0.016 | enumerate, tuple |
| float (5,000 points) | 14,999 | 6 | 0.0004 | 0.0004 | the Points die in one `list_dealloc` at the end |
| nbody (1,000 steps) | 16,000 | 2 | ~0 | ~0 | floats are inline words |

No class in these kernels defines `__del__` or creates weak references,
so a trace's `own.Close` never finds the queue non-empty on them (§2.5).

### A.3 Time relative to hot loops, and residual-call cost

Method: a SIGPROF sampler at 1 ms in-process over five `run(loops)` calls
per kernel after a warm call.  A loop is hot with 50 or more backedges in
the warm call.  Each sample walks out from the innermost Python frame to
the first frame in a hot loop, classifying each boundary by the caller's
instruction at `f_lasti`, outermost first; inline depth is capped at 8.
Signals run only at polls, and C time is charged to the next Python frame
that polls.

Columns: *covered*, in a hot loop or under one through plain calls;
*generic entry*, `CALL_KW`, `CALL_FUNCTION_EX`, or a property,
`__getattr__` or `__getitem__` frame; *recursion*, a callee already
between the loop frame and itself; *operator dunder*, `__add__` and its
kind in a nested activation; *repeated*, any code twice on the stack.

| Kernel | Samples | Covered | Recursion | Generic entry | Operator dunder | Generator | No hot loop | Repeated |
|---|---|---|---|---|---|---|---|---|
| go | 598 | 0.85 | 0.09 | 0.07 | 0 | 0 | 0 | 0.15 |
| float | 232 | 0.97 | 0 | 0 | 0 | 0 | 0.03 | 0 |
| raytrace | 1340 | 0.69 | 0.03 | 0.04 | 0.24 | 0 | 0 | 0.26 |
| deltablue | 512 | 0.99 | 0 | 0 | 0 | 0 | 0.01 | 0 |
| chaos | 529 | 0.95 | 0 | 0 | 0.05 | 0 | 0.01 | 0 |
| nqueens | 515 | 0.64 | 0 | 0 | 0 | 0.36 | 0 | 0 |
| generators | 276 | 0.43 | 0 | 0 | 0 | 0.57 | 0 | 0.57 |
| comprehensions | 607 | 0.88 | 0 | 0 | 0 | 0.12 | 0 | 0 |
| coroutines | 490 | 0 | 0 | 0 | 0 | 0 | 1.00 | 1.00 |
| deepcopy | 532 | 0.84 | 0.02 | 0.14 | 0 | 0 | 0 | 0.65 |
| deepcopy_reduce | 429 | 0.44 | 0 | 0.56 | 0 | 0 | 0 | 0.40 |
| deepcopy_memo | 776 | 1.00 | 0 | 0 | 0 | 0 | 0 | 0.96 |
| json_dumps | 536 | 0.23 | 0 | 0.77 | 0 | 0 | 0 | 0 |
| json_loads | 547 | 0.16 | 0 | 0.84 | 0 | 0 | 0 | 0 |
| regex_compile | 972 | 0.78 | 0.04 | 0.06 | 0.04 | 0.06 | 0 | 0.38 |
| logging_format | 489 | 0.46 | 0 | 0.53 | 0 | 0 | 0 | 0 |
| logging_simple | 365 | 0.44 | 0 | 0.55 | 0 | 0 | 0.01 | 0 |
| xml_etree_generate | 588 | 0.35 | 0.63 | 0 | 0 | 0 | 0.02 | 0.66 |
| xml_etree_iterparse | 514 | 0.92 | 0 | 0 | 0 | 0 | 0.08 | 0 |
| xml_etree_parse | 448 | 0.04 | 0.17 | 0 | 0 | 0 | 0.80 | 0.17 |
| xml_etree_process | 446 | 0.34 | 0.65 | 0 | 0 | 0 | 0.01 | 0.79 |
| **mean of 29** | | **0.70** | **0.06** | **0.12** | **0.01** | **0.04** | **0.07** | **0.21** |

Not listed, all 1.00 covered and nothing else: richards, nbody, spectral_norm, fannkuch, unpack_sequence, pickle, unpickle, logging_silent.

Generic entries (0.12) are covered by the one inlining rule; recursion
below a hot loop (0.06, mostly ElementTree's serializer) by residual
calls.  Recursion above the loop frame needs nothing: deepcopy_memo is
0.96 repeated and fully covered.  "No hot loop" (0.07) is coroutines and
C parser time, so function-entry traces wait.

**Residual-call cost.**  `perf stat -e instructions:u` per loop
iteration, differenced over 1M and 3M iterations, JIT in its default
mode: a direct Python call costs 379 instructions; `operator.call` to
builtin `abs`, 412; `operator.call` to a Python function, which starts a
nested activation, 844.  A residual call therefore costs about 430
instructions more than an in-place call.

### A.4 Frame-locals writers and anchor cost

Method: `rg` of `Lib/`, `Objects/`, `Python/` and `Modules/` for every
write path into the frame-locals proxy, classified by the target frame's
state.

| Writer | Sites | Tests | Upstream tests among them |
|---|---|---|---|
| the frame writes its own `f_locals` | 28 | 14 | 13 in `test_frame` (PEP 667 proxy tests) |
| a callee writes a waiting caller | 44 | 35 | `test_frame::test_overwrite_locals`, `test_racing_cell_set`, `test_subscript_augassign_keeps_the_read_across_a_call`; the rest are this project's anchor tests |
| a tracer or debugger writes the traced frame | 17, plus pdb | 15, plus 6 `test_pdb` | pdb `!x = 1`, `__return__`, `__exception__`; 1 in `test_sys_settrace` |
| a suspended generator | 3 | 3 | all upstream |
| a finished frame | 7 | 3 | 1 upstream |

**Anchor cost.**  Method: static instruction counts from `objdump` of
`ir_tail_Add_Generic`; dynamic executions from gdb hit counts on the
anchoring arms (`loops=1`, JIT off); totals from `perf stat -e
instructions:u` less startup.  An anchored local object operand costs
about 19 instructions on the hot path, so the shares are upper bounds.
raytrace is estimated from `perf record` samples.

| Kernel | Instructions | Anchoring arm executions | Anchored operands | Anchor instructions | Share |
|---|---|---|---|---|---|
| richards | 462M | 377k (`py.BranchTruth.Generic` 315k) | 432k | 8.2M | 1.8% |
| raytrace | 3.04G | ~1.4M | ~2.8M | ~55M | ~1.8% (±50%) |
| chaos | 815M | 251k | 406k | 7.7M | 0.95% |
| go | 1271M | 387k | 594k | 11.3M | 0.89% |
| deltablue | 109M | 11k | 15k | 0.3M | 0.27% |
| float | 651M | 3k | 4k | 0.08M | 0.01% |

### A.5 Finalization test survey

Method: an AST scan of `Lib/test` for classes with `__del__` and for
weakref callbacks; tests that call `gc.collect()` or run a subprocess
set aside (107 of 173); the other 66 read by hand and classified by
where the release happens (§2.5).  No prototype queue was built, so the
outcome per test is reasoned, not run.  The queue unit's first act is a
full suite run with the queue.

### A.6 Allocation-failure counts

Method: every raise exit (`cf.Raise`) in `Python/register_ops/*.rop` traced
back through its block to the row whose error edge feeds it.  An edge is
allocation-only when that row's only failure is allocation (`arith.BoxI64`,
`obj.BuildTuple`, ...); a raise point is allocation-only when every edge
into it is; an arm when every raise edge it has is.  `arith.ConcatText`
counts as allocation-only although its allocation is size-dependent.
Poll errors (`frame.EndPoll` 19 edges, `frame.Poll` 6) are signals, so semantic.
Injected-failure tests: `rg -l 'set_nomemory|inject_memory_error'
Lib/test` finds 28 tests in 23 files.

### A.7 Helper classification

Method: every helper row read with its C body, one or two
levels of callees.  A helper is visible when its body is loads, tests and
stores over runtime-owned layouts with at most a bounded loop; it stays an
extern when it enters hash tables, string building, generic protocols, or
more than about 60 lines.  The boundary rows are judgement calls; the
totals (141 visible, 159 externs) are good to about ±10.

## Appendix B. Prior art

| System | What it does | What this design takes or avoids |
|---|---|---|
| LuaJIT | One IR level whose memory operations know the object model (`FLOAD` field ids, `HREFK`/`HLOAD`, `ALOAD`/`ASTORE`, `TNEW`/`TDUP` with stores); alias analysis on field ids; slot snapshots of modified slots; a generic exit handler; side traces and trace trees; hot counters, penalties, blacklisting; on-the-fly folding; copy-substitution peeling; allocation sinking | One IR level with field ids as alias classes; allocation as an operation with initialising stores; snapshots of dirty homes; the exit handler; side traces, trees and blacklisting; peeling and sinking as extensions |
| PyPy and RPython | The meta-tracer runs jitcodes, the interpreter's own flow graphs, with concrete values.  Visible unless marked (`@dont_look_inside`, `@elidable`, `@unroll_safe`); `promote`; quasi-immutables with `guard_not_invalidated`; `call_assembler`; `guard_not_forced`; virtuals and virtualizables | Recording over the interpreter's own semantics; trace ops that are the body ops by name (PyPy's resops are the interpreter's low-level operations, `getfield_gc`, `int_add_ovf`); visible-by-default helpers with declared leaves; `cf.Each`; residual calls as `call_assembler`; the `frame.Disturbed` guard for part of `guard_not_forced`'s role; watchers and virtual frames as extensions |
| V8 (Ignition, Sparkplug, Maglev, TurboFan, CSA, Torque) | Bytecode plus a feedback vector shared by the interpreter and baseline; simplified operators (`CheckMaps`, `LoadField`, `Allocate`) lowered later; FrameState for deopts, eager before an operation and lazy after a call; code dependencies.  Torque, a parsed and checked language, replaced most of the CSA builder.  `JSCallReducer` restates hot builtins, a second statement of semantics | Feedback as compile-time input kept sound by guards; field guards and loads; snapshots as FrameState; a parsed DSL over a staged builder; builtins visible from their one statement, so nothing is restated.  Not taken: two IR levels, and fatal out-of-memory (§2.4) |
| MLIR and StableHLO | Dialects name each level; lowering is progressive, one dialect into the next; every op carries a `loc`; ODS declares ops; StableHLO's composite op carries a name and a decomposition | Dialect names on every op; provenance on trace ops; declaration headers as op definitions; macros as named composites, printed collapsed |
| TraceMonkey | Type-specialized traces with guards at loads; trace trees; blacklisting | Kind guards at loads; trees for nested loops |
| HotSpot | Uncommon traps leave optimized code for the interpreter at a bytecode with a rebuilt frame | The model for restartable guards |
| Truffle and Graal | Partial evaluation of AST interpreters; `@CompilationFinal`; `transferToInterpreterAndInvalidate()`; explicit branch profiles | `cf.Miss` and `cold` edges are the declared form of a transfer and a profile.  Whole-interpreter partial evaluation is not needed: arms are small |
| JSC (offlineasm, DFG, B3) | The LLInt in a portable assembler DSL; DFG nodes declared with result types and clobber sets by abstract heap | Clobber sets by field, our alias classes |
| HHVM HHIR | One typed IR declared in a table, with effects, raise and reenter flags, and explicit refcounts | Declared effects per operation, explicit refcounts |
| Cinder | HIR with refcount insertion from borrow and steal declarations | Considered for refcounts and not taken (§4.7) |
| CPython tier 2 | Micro-op traces with side and warm exits; global and type watchers; a hand-written abstract interpreter (`optimizer_bytecodes.c`) restating each micro-op; a copy-and-patch backend keeping values in memory | Watchers as an extension.  The abstract interpreter is the warning that motivates one declared statement of facts and effects |
| CPython gh-139109 | Trace recording replaces projection (`4fa80ce74c6`) through dual dispatch, measured at +1.1% geomean with Richards 2x faster and the worst kernels 10-15% slower; value recording (`141fd8b8943`) | The recording bit in the observing evaluator; logged operand facts |

Entries marked *(memory)* in this document, and the descriptions above,
come from memory of those systems rather than their sources.  Parameter
values and file names may be off; no decision depends on them.
