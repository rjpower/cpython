# PyJIT runtime and JIT design

This page describes the runtime's design: its value and frame model, the
DSL that states every operation once, the IR that the interpreter and
both JITs share, the tiers, and the tracing JIT.  Section 8 lists the
work that remains, in order.  Evidence and prior art are in the
appendices.

Source read: the rir90 tree at `1b22f7f63c7` (`pyjit/golden`).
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

  Helpers are visible macros unless declared opaque leaves.  So a type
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
- **The tracing JIT** records a hot loop as a path log in the observing
  evaluator.  It compiles the trace afterwards from the IR words,
  templates, per-word feedback and the log, to x86-64 through SSA over
  field operations.  Exits restore the frame slots from snapshots.
  - Every site that enters a Python frame in place is inlined by one
    rule.
  - Recursion and over-deep calls become residual calls in a nested
    activation.
- **Next** (§8): refactor the DSL onto those primitives, then the
  runtime-model changes.  Four tracing units can start at once; the rest
  wait for layouts and allocation in the DSL.

## 1. Principles

| Principle | Meaning |
|---|---|
| One statement of semantics | Each operation is written once, in a family.  Every tier derives from it, and no optimizer restates an operation's meaning by hand. |
| Declared contracts | Every arm, macro, leaf and stub declares its effects, ownership, guards, facts, feedback and resume points.  The generator verifies the declarations and never infers them.  A fact derived from a declared layout and checked is a declaration. |
| Visible by default | A helper is a macro over primitives, visible to every tier, unless it is declared an opaque `leaf` with a reviewed C body and contract (PyPy's rule *(memory)*). |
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
| inline float | IEEE bits + 2^49; NaN is boxed | no |
| tagged index | `0x0001` in the top bits | no |
| immortal object | pointer with bit 0 set | no |
| object | pointer, bits 1..0 = 00 | yes |

Inline numbers carry no reference count and need no allocation.  Integer
overflow and NaN results leave the inline range and are boxed, which is
an allocation (§2.4).

### 2.2 Frames and the uniform stack

- **One layout.**  A frame (`_PyInterpreterFrame`) holds a header, then
  its slots in this order: locals, cells, free variables, constant
  homes, temporaries.  This is the only frame layout.  The interpreter,
  the baseline copies and traces read and write the same slots, and
  `instr_ptr` and `return_pc` are the same fields in every tier.
- **The arena.**  Thread frames live in the thread's arena.  An exact
  call overlaps the caller's argument temporaries with the callee's first
  locals, so a callee's slots are higher slots of the same arena, as
  LuaJIT's callee `BASE` sits above its caller's *(memory)*.
- **Frames are allocations.**  A frame is an `alloc Frame in arena`
  (§3.3), and the dominating `frame_space` guard makes it infallible.
- **Generator frames** live in the generator object, not the arena.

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
- `alloc`, and every leaf declared `allocates`, carries an **implicit
  cold failure edge**.  The generator derives the edge's raise point
  from the ownership state at the allocation site:
  - nothing is published;
  - the word's operands stay in their homes;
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
| inline integer and float arithmetic, compares, branches | never; overflow and NaN take a cold edge to boxing |
| allocation (boxing, tuples, cells, frames on a failed `frame_space` guard) | `MemoryError` only, through the implicit edge |
| leaves with semantic errors (`int_binary`'s division, dict lookup of an unhashable key) | the declared exceptions |
| calls into unknown code (`runs_python`) | anything |

`Add.Int` therefore declares `effects(writes(Frame.slots), allocates,
releases on (dst))`.  Its overflow path calls `box_i64`, whose failure
edge and raise point the generator supplies.

**How much this removes from the sources.**  Of 242 raise edges (each
raise exit traced back to the row whose error edge feeds it):
- 15 exist only because of allocation failure (`box_i64`, `box_float`,
  `float_result`, `int_binary`, `build_tuple`, `build_list`,
  `make_cell`, `function_make`, `new_kwargs`, `new_generator`,
  `slice_from_parts`, `list_append`, `concat_text`);
- 6 of the 103 declared raise points exist only for allocation
  (`Add.BoxFailed`, `Binary.BoxFailed`, `CellMake.Failed`,
  `Function.Failed`, `MaterializeKwargs.Failed`, `BuildSlice.Failed`);
- 14 of the 173 arms with a raise exit raise only because they allocate
  (`Add.Int`, `Add.Float`, `Add.Text`, `Binary.Int`, `Binary.Float`,
  `Binary.Text`, `Build.Tuple`, `Build.List`, `CellMake.Wrap`,
  `Function.Make`, `BuildSlice.Generic`, `AddElement.Append`,
  `MaterializeKwargs.Pending`, `Call.Generator`).

Frame pushes that grow the arena and builders that hash (`build_set`,
`build_map`) mix allocation failure with semantic errors.  They keep
their declared error edges, and their allocation edge becomes implicit.
The method is in Appendix A.6.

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
  - the `PyErr_FormatUnraisable` calls in `unicode_dealloc`, curses and
    sqlite statements;
  - `_tkinter`'s warning;
  - the dict, function, code and type watchers that run Python.

  Watchers written in C that run no Python keep running inline.

**Ordering.**
- Entries run in FIFO order, which is the order in which counts reached
  zero.
- An object's *finalize* entry precedes its *callback* entries.  When
  the finalizer resurrects the object, its weak references are not
  cleared and no callback runs.  Otherwise the dealloc that follows
  clears them and queues the callbacks.
- A drain runs entries until the queue is empty, including entries that
  the drain itself adds.

**Drain points.**

| Point | Tier | When | Normal-path cost |
|---|---|---|---|
| The zero path of an inline close | interpreter, baseline | an arm's retire reached zero; the arm leaves through `close_dispatch` after publish, which drains | none: `close_dispatch` runs only when a close reached zero |
| `process_error` | all | every raise, after the frame is published | none on the normal path |
| The end of a `runs_python` leaf | all | the leaf drains before it returns to its arm | one load and one branch inside each such leaf |
| Polls | all | pushing an entry sets an eval-breaker bit; the next backedge or function start drains | none: polls already test the eval breaker |
| `gc.collect()`, `PyThreadState_Clear`, interpreter finalization | all | explicit | none |
| A trace's CLOSE | tracing | the zero path calls the C deallocator, then tests the queue; if something was queued, the trace exits at the word's point, and the interpreter drains in `close_dispatch` | none: only on the zero path |

The drain at the word keeps finalizer timing where tests read it:
`del x; assert flag`, frame-depth checks inside `__del__`, and argument
lifetime tests.  Polls alone are too late for those.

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

**What the verifier assumes.**
- A release is not reentry: `releases` is outside the reentry set.
- A borrow of a home may cross a release.
- Heap facts survive a release, because a deallocator writes only
  unreachable objects and weakref objects, whose fields no fact names.
- `retire_frame_empty` closes locals in any order, with no need to clear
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
  - 28 release inside a C call (drained at the end of the
    `runs_python` leaf);
  - 4 need the drain at thread or interpreter clear;
  - about 15 are false positives.

  Appendix A.5 has the method.

**Alternatives considered.**
- *Drain at polls only*: too late for the 28 tests that read a
  finalizer's effect right after a C call, and for frame-depth checks.
- *Running finalizers inline, with a reentry check after each release in
  the JIT*: every release becomes a potential reentry point, which
  forbids borrows across closes and costs a check in compiled code.

### 2.6 Frame locals

**The rule: a write to a waiting frame's locals parks the old owner.**
- Writes through `frame.f_locals` (PEP 667's proxy,
  `framelocalsproxy_setitem` in `Objects/frameobject.c`, reached from
  `update`, `setdefault`, `pop` and `|=`) always come from C code.  So
  their target frame is waiting on a call, suspended, or finished.
- **A waiting frame**: the write stores the new value, moves the old
  owner onto the frame object's *parked* list, and sets the frame's
  `disturbed` bit.  Parked owners are closed when the frame retires.  A
  frame with a frame object already takes the out-of-line retire, so this
  costs nothing on the normal path.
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
refused with "can't jump during a call", as upstream does.  So a waiting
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
queue (§2.5).

## 3. The DSL

The families are written in `.rop`, a parsed language.  A family holds:
- declarations: layouts, rows, points and feedback schemas;
- **arms**: one per specialization of a word;
- **macros**: visible helpers;
- **leaves**: opaque helpers with C bodies.

Arms and macros are typed block graphs with single assignment
(`rop_model.Graph`).  The checker (`rop_check.py`, `rop_verify.py`)
proves ownership, facts, restart safety and effects.  The back ends
print the interpreter's arms, the stencils, the trace templates and the
reference evaluator's input from the same graphs.

### 3.1 Layouts

```
layout Object c PyObject {
  type: Ptr<Type> mutable c ob_type;            // __class__ assignment writes it
}
layout Type : Object c PyTypeObject {
  version: U32 mutable c tp_version_tag;        // written only by PyType_Modified (a leaf)
  flags: U64 mutable c tp_flags;
}
layout List : Object c PyListObject dealloc owns(items) {
  size: Size mutable c ob_base.ob_size;
  items: Ptr<Array<V>> mutable c ob_item;
}
layout Tuple : Object c PyTupleObject dealloc owns(items) {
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
  - its kind: `V` (an owned value word), `B` (borrowed), `Ptr<L>`,
    `Own<Ptr<L>>`, or a scalar;
  - its mutability: `init` (written only while the object is
    unpublished), `mutable`, or `atomic` (written by other threads);
  - its C member.
- **Feedback entries and recipes** are layouts in the same form.
- **Strings, sets and the dict's hash-table internals** stay behind
  leaves.

### 3.2 Field operations, facts and alias classes

- **Operations.**  `load(o, L.f)`, `load(o, L.f[i])`, `store(o, L.f, v)`,
  `store(o, L.f[i], v)`, and `fb_load(f, field)` for feedback.
  - `Obj<L>` comes only from `as<L>(v)`, which requires a fact that maps
    to `L`: `exact<list>` gives `List`, and `type_version(o, r)` with a
    values recipe gives `InlineValues` through `inline_values(o, r)`.
  - Reference counts are not fields.  Only `dup` and `close` touch them.
- **Facts are named predicates over fields**, defined once in the
  catalog:

  | Fact | Definition |
  |---|---|
  | `type_version(o, r)` | `load(load(o, Object.type), Type.version) == r.type_version` |
  | `has_values(o)` | `load(inline_values(o), InlineValues.valid) != 0` (a shape match implies it) |
  | `in_bounds(i, o)` | `i <u load(o, L.size)` for `L` in List, Tuple |
  | `exact<T>(v)` | `is_object(v) && load(as_object(v), Object.type) == &T` |

  A row that declares `test(F)` is checked against F's definition: a
  macro's body must compute it, and a leaf's review evidence must name
  it.
- **A fact's kill set follows from its definition.**  `type_version(o,
  r)` dies at writes of `Object.type` or `Type.version`, so a store to
  `List.items` does not kill it.
- **Alias classes are fields.**  `reads(...)` and `writes(...)` name
  fields or whole layouts (`writes(List.*)`).  A bare `reads` or
  `writes` means all fields, which suits coarse leaves.

### 3.3 Allocation

```
let t:O = alloc Tuple(size: 2) { items[0] = a; items[1] = b; };
let c:NewFrame = alloc Frame in arena(thread, n) { ... };
```

- `alloc L(...) { field = value; ... }` allocates and initialises every
  `init` field.
- It has the effect `allocates(L)` and the implicit cold failure edge of
  §2.4.  `in arena(t, n)` places a frame on the thread's value stack,
  where a dominating `frame_space` guard makes it infallible.
- The result is an owned value that has not escaped until it is stored
  or published.  Allocation sinking (§6.8) works on `alloc` plus its
  stores.

### 3.4 Bounded loops

`each k in lo .. hi { body }`:
- `hi` is read before the loop, from an `init` field, a feedback field
  or an immediate.
- The body has no exits and no `runs_python`, `polls` or
  `switches_frame`, and its ownership balances per iteration.
- The C back end prints a loop.  The tracing JIT unrolls it when the
  bound is a constant in the trace, up to 16 iterations, and otherwise
  calls an out-of-line copy.
- Argument moves, polymorphic tables and spans of homes use it.

### 3.5 The speculation construct

One construct expresses every speculation:

```
branch row(args) {
  case_1 [likely|cold] -> Target(...);     // a block of the arm
  case_2 miss;                             // restart the word in its generic arm
}
```

- Each case edge has the facts its row declares (`test`, `ensures`), a
  frequency (`likely`, normal by default, or `cold`) and a target (a
  block, or `miss`).
- A row's declaration gives each case a default frequency, which a use
  may override.
- `guard p(args) else miss;` is sugar for
  `branch p(args) { true -> next; false miss; }`, and `call r(...) {
  ... }` with cases is the same node.
- **Resume classes.**  The verifier labels each edge:
  - **restartable**: no action, no outstanding owner and no home changed
    before it;
  - **post-action**: anything else.

  A `miss` edge must be restartable.  A post-action cold edge whose path
  reaches a declared point (a publish or a raise point) with no further
  action can leave compiled code at that point.  The verifier marks the
  others.

| Edge | Interpreter and stencils | Trace | Method tier |
|---|---|---|---|
| likely | fall-through | followed | kept |
| normal | branch | the logged edge is followed, the others are guards | both kept |
| cold | `__builtin_expect`, block placed out of line | a guard: restartable edges resume before the word, post-action edges at the word's point | a deopt point |
| miss | tail call to the generic arm | a guard resuming before the word | a deopt point |

### 3.6 Effects

Effects come from a closed set:
- `reads(F...)` and `writes(F...)`: fields as alias classes;
- `allocates(L)`: implies the failure edge;
- `raises(E...)`: semantic exceptions only;
- `releases on (x)`: a close whose zero path calls a deallocator;
- `runs_python`: implies all reads, all writes, `allocates` and
  `raises`;
- `polls`;
- `switches_frame`.

Reentry is `runs_python`, `polls` and `switches_frame`.  `releases` and
`allocates` are not reentry (§2.5, §2.8).

### 3.7 Visible helpers and opaque leaves

A helper is a macro unless declared `leaf`.  A leaf keeps its C body,
`c SYMBOL as CONVENTION` and its `evidence(review, contract)`.  It is
opaque by default, or `pure` when it is foldable on constants (PyPy's
`@elidable` *(memory)*).

Of the 300 helper rows, 141 are visible macros (18 of them single loads
that become primitives), and 159 are leaves:

| Visible | Rows | Examples |
|---|---|---|
| boolean guards | 59 | `default_eval_frame`, `events_pending`, `self_absent`, `recursion_budget`, and 41 that combine a tag test, a type test and a field compare |
| frame | 29 | `push_exact`, `push_bound_exact`, `push_init`, `retire_frame_empty`, `deliver`, `frame_space` |
| feedback readers | 11 | `admitted_shape`, `admitted_instance_slot`, `admitted_global_module`, `poly_shape` |
| containers | 7 | list and tuple size and item |
| attribute stores | 5 | `store_instance_locked` and the other slot stores |
| adaptation | 5 | `tick<K>`, `backoff<K>`, `install<K>` |
| iteration steps | 3 | `list_step`, `tuple_step`, `range_step` |
| other | 22 | cell reads and writes, exception-state moves |

The leaves are the generic object protocol, which runs Python (64), the
adaptation classifiers and monitoring callbacks (38), dict internals
(18), exception machinery (13), generators (9), string building (8),
allocator internals (6) and import (3).

The visible rows touch these layouts (number of rows): Thread 34, Frame
34, feedback entries 27, Function 25, Type 23, Code 15, List 9.  18 need
`each`, 6 need `alloc` besides frame pushes, and 30 call leaves.

The `*_locked` rows use `locked(o) { ... }`, which prints a critical
section in the free-threaded build and nothing in the GIL build.

### 3.8 Points and ownership

- **Points.**  Each normal and raise edge of an arm ends at a declared
  `point`: its frame role, pc role, exception role, and its kept, spent
  and defined homes.  There are 206 points.  They are the shapes of the
  states in which a JIT can leave compiled code.
- **Ownership** is written with `use` (borrow a source), `dup`, `take`,
  `acquire`, `publish [dst = v] retire [spent(x), old(dst), ...] at
  Point`, and `borrows`/`spends` on rows.  `publish` writes homes, then
  `retire` closes owners, so the frame is coherent when a close reaches
  zero.

### 3.9 The verifier's rules

| Area | Rule |
|---|---|
| Restart | No `miss` after an action, with an owner outstanding, or with a home changed. |
| Ownership | Every owned value is published, spent or retired exactly once on every path.  An interior borrow is not used after a write to its field.  A home borrow may cross a release and a `runs_python` call, because writers park the old owner (§2.6). |
| Layouts | Every field binds a C member, checked by static assert with its offset taken from C.  `init` fields are stored only inside `alloc` or by leaves whose contract names them.  `dealloc leaf` requires no `V` and no `Own` field; `owns(...)` lists exactly the owned fields. |
| Field access | A `load` or `store` names a field of the layout that the operand's type proves. |
| Facts | A `test(F)` matches F's definition.  Kills are derived from the fields in the definition. |
| Allocation | Every `init` field is set exactly once, and every `V` initialiser is owned.  The failure edge's raise point is generated from the ownership state. |
| Speculation | Every edge is labelled restartable or post-action.  A `miss` is restartable. |
| Effects | A macro's effects are the union of its body's.  A leaf's are declared and reviewed.  `runs_python` covers reads, writes, allocation and raising. |
| `each` | The bound is read before the loop; the body has no exits or reentry, and its ownership balances. |
| Traces | §6.7 adds the log contract and the inlining rule. |

### 3.10 The front end

The language stays a parsed DSL, extended with layouts, field
operations, `alloc`, `each` and the speculation construct.  A **reference
evaluator** in Python runs `rop_model` graphs directly, with Python
models of the primitives and the leaves called into the build through
`ctypes`.  It gives every arm a differential test against the build on
generated operands, whatever the front end.

The reasons:
- **Half the language is declarations**: effects, cases, feedback,
  facts, points and evidence.  Of the 13.3k lines of `.rop`, 6.5k are
  arm and macro bodies.
- **Linear ownership is the core.**  Block parameters and
  `publish ... retire` show ownership where it happens.  Python syntax
  suggests garbage-collected values and implicit joins, which is the
  wrong model for the part reviewers must check.
- **Executability belongs to the model**, through the evaluator, not to
  the front end.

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

### 3.11 Examples

These four arms are used again in §6.

```
arm Add.Int inline over(locals: TLL, TTL; rest)
  effects(writes(Frame.slots), allocates, releases on (dst))
  exits(next, miss)
  ensures(next.exact<int>(dst))
{
  entry():
    let l:B = use(x);
    let r:B = use(y);
    guard both_inline_int(l, r) else miss;
    let a:Scaled51 = int_scaled(l);
    let b:Scaled51 = int_scaled(r);
    call add_checked_scaled(a, b) { fits -> Fits(); cold overflow -> Overflow(); }
  Fits(s:Scaled51):
    goto Finish(from_int_scaled(s));
  Overflow(full:I64):
    goto Finish(box_i64(full));                  // allocates: implicit failure edge
  Finish(z:O):
    publish [dst = z] retire [spent(y), spent(x), old(dst)] at Add.Done;
    exit next();
}
```

```
macro admitted_shape(f:Fb<Attr>) cases(hit(r:Recipe<Attr>), absent())
  feedback(read(entry.kind), read(entry.type_version), read(entry.shape), read(entry.offset))
{
  entry():
    branch eq(fb_load(f, kind), ATTR_SHAPE) { true -> Hit(); false -> Absent(); }
  Hit():    exit hit(recipe(f, type_version, shape, offset));
  Absent(): exit absent();
}

macro type_is(o:Obj, r:Recipe<Attr>) -> Bool  test(type_version(o, r))
{ entry(): exit eq(load(load(o, Object.type), Type.version), r.type_version); }

macro shape_is(o:Obj, r:Recipe<Attr>) -> Bool  requires(type_version(o, r))  test(has_values(o))
{ entry(): exit eq(load(inline_values(o, r), InlineValues.shape), r.shape); }

arm GetAttr.Shape inline over(locals: TL; rest) entry(shape)
  effects(reads(Type.version, InlineValues.shape, InlineValues.values),
          writes(Frame.slots), releases on (dst))
  feedback(read(entry.kind), read(entry.type_version), read(entry.shape), read(entry.offset))
  exits(next, miss)
{
  entry():
    call admitted_shape(fb) { hit -> Check(); absent -> Miss(); }
  Check(r:Recipe<Attr>):
    let v:B = use(obj);
    guard is_object(v) else miss;
    let o:Obj = as_object(v);
    guard type_is(o, r) else miss;
    guard shape_is(o, r) else miss;
    let iv:Obj<InlineValues> = inline_values(o, r);
    let result:O = dup(load(iv, InlineValues.values[r.offset]));
    publish [dst = result] retire [spent(obj), old(dst)] at GetAttr.Done;
    exit next();
  Miss():
    exit miss();
}
```

```
macro list_step(it:Obj<List>, c:B) cases(item(v:O, next:O), end(v:O))
  effects(reads(List.size, List.items))
  requires(tagged_index(c))
{
  entry():
    let i:Size = untag_index(c);
    branch below(i, load(it, List.size)) { true -> Item(); false -> End(); }
  Item():
    let v:O = dup(published_item(load(it, List.items[i])));
    exit item(v, tag_index(add(i, 1)));
  End():
    exit end(none());
}

arm ForIter.List inline
  effects(reads(List.size, List.items), writes(Frame.slots), releases on (item))
  exits(next, branch, miss)
{
  entry():
    let r:B = use(pair.receiver);
    guard exact_list_iter(r) else miss;
    call list_step(as<List>(r), use(pair.cursor)) { item -> Item(); end -> Exhausted(); }
  Item(iv:O, nc:O):
    publish [item = iv, pair.cursor = nc] retire [old(item), old(pair.cursor)] at ForIter.Stepped;
    exit next();
  Exhausted(ev:O):
    publish [] retire [spent(pair), owned(ev)] at ForIter.Exhausted;
    exit branch(done);
}
```

```
macro push_exact(t:Thread, f:Frame, fn:Src, a:Args, fb:Fb<Call>) -> NewFrame
  effects(reads(Thread.datastack_top), writes(Thread.datastack_top), allocates(Frame))
  feedback(read(entry.callee))
  spends(fn, a)
  requires(exact<function>(fn))
{
  entry():
    let ce:Callee = fb_load(fb, callee);
    let func:O = take(fn);
    let fo:Obj<Function> = as<Function>(func);
    let c:NewFrame = alloc Frame in arena(t, ce.nslots) {
      executable = dup(ce.code);  previous = f;  funcobj = func;
      globals = load(fo, Function.globals);  builtins = load(fo, Function.builtins);
      locals = null;  frame_obj = null;
      instr_ptr = ce.entry;  ir_words = ce.words;  return_pc = ce.entry;
      return_slot = 0;  owner = FRAME_OWNED_BY_THREAD;  flags = 0;
    };
    each k in 0 .. ce.operands {
      store(c, Frame.slots[k], take(operand(a, ce.first + k)));
    }
    branch ce.closure { true -> Free(); false -> Done(); }
  Free():
    let cl:Obj<Tuple> = load(fo, Function.closure);
    each k in 0 .. ce.nfree {
      store(c, Frame.slots[ce.free_base + k], dup(load(cl, Tuple.items[k])));
    }
    goto Done();
  Done():
    exit c;
}

arm Call.Exact split
  effects(runs_python, switches_frame)
  feedback(read(entry.func_version), read(entry.callee))
  exits(enter, miss)
{
  entry() outline:
    guard default_eval_frame(thread) else miss;
    guard function_version(use(fn), fb) else miss;
    guard exact_positional(frame, args, fb) else miss;
    guard frame_space(thread, fb) else miss;
    let c:NewFrame = push_exact(thread, frame, fn, args, fb);
    exit enter(c) resume Call.Returned;
}
```

All 25 sites that enter a frame in place (`exit enter(`) have
`Call.Exact`'s form: guards, a `push_*` macro over `alloc Frame` and
`each`, then `exit enter`.  Keyword binding and star unpacking are leaf
calls inside the macro.

## 4. The IR

### 4.1 Register words and feedback

**Words.**  Code runs as register words: each word names a handler (the
arm installed for it) and its operand homes, which are frame slots.
`co_code` and `.pyc` files keep upstream's stack bytecode with pinned
opcode numbers.  The register words are built from it per code, and
handler ids are internal.

**Feedback.**  Each word that adapts owns a feedback entry with a
declared schema (`Fb<Attr>`, `Fb<Call>`, `Fb<Binary>`, ...):

| V8 feedback *(memory)* | Ours |
|---|---|
| Property IC: up to 4 maps and handlers, then megamorphic | `Fb<Attr>`: one recipe (type version, shape or keys version, offset or index, descriptor, class value), or a polymorphic table of 2-4 rows |
| Binary-op and compare hints | the installed arm (`Add.Int`, `Add.Float`, `Add.Text`, generic) and `Fb<Binary>.kind` |
| Call IC: target and count | `Fb<Call>`: the function version and callee facts at exact sites, and at generic sites (`Call.Generic`, `CallKw.Generic`) the callable's identity or function version with a saturating count |
| Branch feedback | none, in either system |
| Allocation sites | none: there are no elements kinds and no moving collector |

- The specializer's lattice is V8's IC state machine *(memory)*, with
  the state stored as the installed arm: an arm per admitted state, and
  `again` on a change.
- Every read of feedback is declared (`feedback(read(entry.f))`), and
  every entry has a layout.  So feedback is usable as compile-time input:
  a JIT reads it as constants, and the guards on the object keep the code
  sound when it changes.
- The interpreter and the baseline copies fill the same feedback, so
  there is one profile, as Ignition and Sparkplug share one feedback
  vector *(memory)*.

**Alternatives considered.**  A type set at generic binary-op sites, and
per-shape slot kinds, would help a method tier.  Each costs a store on a
slow path or an attribute store, and traces get the same information
from their path log (§6.2).

### 4.2 The operation set

Arms, macros, stencils, trace templates and traces all use one level of
operations.  Memory operations know the object model through field ids.

| Class | DSL | Trace IR |
|---|---|---|
| Constants | literals, constant homes, `fb_load` | int, double, value word, static or immortal object, code, feedback fields |
| Field load and store | `load(o, L.f[i])`, `store(o, L.f[i], v)` | `LOADF field obj [index]`, `STOREF field obj [index] v`.  A field id carries layout, offset, kind, mutability and alias class.  Frame homes are `Frame.slots[k]`. |
| Allocation | `alloc L { ... }`, `alloc Frame in arena` | `ALLOC layout [arena n]` followed by `STOREF` initialisers |
| Primitives | primitive rows: tag tests, untag and tag (`int_scaled`, `from_int_scaled`, `number_as_double`, `float_word`), checked integer and double arithmetic, compares, address computations (`inline_values`) | the same, each with a fold function and a machine lowering or an out-of-line copy |
| Leaf calls | `call leaf(...)` | `CALL leaf(args)` with declared effects, ownership, facts and cases |
| Speculation | `branch` with labelled edges (§3.5) | `GUARD cond -> snapshot` |
| Ownership | `dup`, `take`, `publish ... retire` | `DUP`, `CLOSE` |
| Frames | `exit enter(c)`, `Return.*` | `ENTER frame`, `LEAVE` |
| Calls into Python | `runs_python` leaves | `FLUSH snapshot`, `CALL`, the `disturbed` guard, `CALL _PyTrace_CallResidual` |
| Control | blocks, `goto`, exits | `LOOP`, `PHI`, `POLL_GUARD`, `LINK`, `EXIT` |

**Generic attribute access** is one opaque leaf with `runs_python`,
V8's `LoadNamedGeneric` *(memory)*.

**Alternatives considered.**  *Two levels*, with a `GETATTR` operation
lowered later into checks and loads, as V8 lowers `JSLoadNamed` to
simplified operators.  The lowering would be a second statement of what
the macros already state.

### 4.3 Alignment with LuaJIT and V8

| Ours | LuaJIT IR *(memory)* | V8 simplified operators *(memory)* |
|---|---|---|
| `LOADF Object.type`, then `LOADF Type.version`, an `eq` and a `GUARD` (`type_is`) | `FLOAD` of `IRFL_TAB_META` or a type tag, then an `EQ` guard | `CheckMaps` |
| `LOADF InlineValues.shape`, `eq`, `GUARD` (`shape_is`) | — (tables have no shapes) | `CheckMaps` (a map covers shape) |
| `LOADF InlineValues.values[k]` | `HREFK` + `HLOAD` (a constant-key hash slot) | `LoadField(FieldAccess)` |
| `STOREF InlineValues.values[k]` | `HREFK` + `HSTORE` | `StoreField` |
| `LOADF List.size`, `LOADF List.items`, `LOADF Array.items[i]` | `FLOAD IRFL_TAB_ASIZE`, `FLOAD IRFL_TAB_ARRAY`, `AREF` + `ALOAD` | `LoadField(length)`, `LoadField(elements)`, `LoadElement` |
| `STOREF Array.items[i]` | `AREF` + `ASTORE` | `StoreElement` |
| `GUARD below(i, size)` | `ABC` (array bounds check) | `CheckBounds` |
| `ALLOC Tuple` + `STOREF` | `TNEW`/`TDUP` + stores | `Allocate` + `StoreField` (`AllocateRaw` after lowering) |
| `ALLOC Frame in arena` | frame slots above `BASE`, no allocation | — (frames are machine frames; inlining builds FrameState) |
| tag tests (`is_object`, `inline_int`) | type-checked `SLOAD`, `ULOAD`; guards on `IRT_*` | `CheckSmi`, `CheckHeapObject` |
| `int_scaled`, `add_checked_scaled` + `GUARD` | `ADDOV` (overflow-checked add) | `CheckedInt32Add` |
| `CALL leaf` | `CALLN`, `CALLL`, `CALLS` | `Call` with `CallDescriptor`; `JSCall` for unknown code |
| `CALL _PyTrace_CallResidual` | — (LuaJIT aborts; PyPy's `call_assembler`) | `JSCall` |
| `DUP`, `CLOSE` | — (GC) | — (GC) |
| `fb_load` constant + `GUARD` | — | feedback-driven constant with a dependency or check |
| snapshot | `SNAP` | `FrameState` + `Checkpoint` |

The two columns differ in level: V8's simplified operators are lowered
again (`LoadField` to a machine load), while LuaJIT's IR, like ours, is
the level the backend consumes.

### 4.4 Value kinds in compiled code

| Kind | Machine form | Fact |
|---|---|---|
| inline int | GPR, as the word or as `Scaled51` | `inline_int` |
| inline float | XMM as a double; boxed back by one subtraction | `inline_float` |
| tagged index | GPR as `i64` | `tagged_index` |
| object, exact builtin type T | GPR | `exact<T>`, layout `L(T)` |
| object, heap type | GPR | `type_version(o, r)` |

Inline numbers need no boxing pass.  A compiled loop keeps doubles in
XMM registers and converts only at exits and leaf calls, where the
conversion cannot fail.

### 4.5 Ownership states in compiled code

| State | Meaning | At an exit that stores it in a home |
|---|---|---|
| owned | the code holds one count | stored as is |
| borrowed(k) | uncounted; keeper k (a home, a container slot, an interior field) keeps it alive | DUP, then store |
| uncounted | inline number, NULL, immortal | stored as is |

Refcount operations are explicit, because the families state them.
Elision works on the explicit operations.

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

### 5.2 Hand-offs

Every word boundary is an interpreter state, so a frame moves between
tiers only at words:

| From | To | How |
|---|---|---|
| Interpreter | baseline | `_PyJit_Event` after 32 events; at a backward jump (`Jump.Warm`, OSR) or a frame switch, the evaluator tail-calls `exec->jit_entries[word]` |
| Baseline | interpreter | a word without a copy, or an outlined cold region's exit, dispatches in the evaluator |
| Either | observing evaluator | monitoring marks the code observed; the frame switches at the switch word (`_PyEval_SwitchesLoop`), and the monitoring walk rewrites waiting callers' `return_pc` to the switch word |
| Baseline | tracing | the baseline's `Jump.Warm` copy counts backedges; at the threshold it calls the trace manager; once a trace exists, the copy's backedge jumps to the trace |
| Tracing | baseline or interpreter | an exit writes the homes and tail-calls `exec->jit_entries[X]` if the code's unit is published, else the evaluator at X |
| Baseline | observing evaluator, recording | the trace manager sets the thread's recording bit and resumes the frame there (§6.2) |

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
| Root traces | Loops: a trace starts at the target of a hot interruptible backedge (`Jump.Warm`) and closes there. |
| Calls | Every site that enters a Python frame in place is inlined with real frames, to depth 8.  Recursion, deeper calls and callees whose inlining aborted become residual calls (§6.6). |
| Native calls | Leaf calls with declared effects. |
| Side traces | From hot exits, linked through the frame homes. |
| Nested loops | An inner loop's exit grows a side trace that links back to the inner trace, forming a trace tree. |
| Not traced | Generator and coroutine frames (a switch into or out of one ends recording); exception handlers (a raise leaves through a raise exit); observed code; the free-threaded build. |

- **Thresholds.**
  - `T_loop` = 500 backedges in baseline code, and `T_side` = 20 exits.
    These are parameters to measure, not to tune per benchmark.  LuaJIT
    uses 56 and 10, and PyPy 1039 and 200 *(memory)*.
  - An abort charges the loop a doubled, randomized threshold.  After 4
    aborts the loop is blacklisted, and its backedge copy is patched back
    to a plain jump.
  - A trace whose exits per entry exceed a bound, and that cannot grow a
    side trace, is retired.
- **Modes.**  `PYTHON_TRACE=off|on|always`, honoured only with the
  baseline on.  `always` sets thresholds to 1.  Two stress modes check
  exits: `exits` (every guard fails on a seeded pseudo-random schedule)
  and `deopt` (every snapshot point exits).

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
  (it publishes `instr_ptr` at entry, it does not skip `Resume`, and it
  uses observer completions) do not reach a trace, which is compiled
  from templates.
- Cost: one load and OR per word in monitored execution.  Nothing on the
  normal path.

**What.**  The recorder writes one log entry per word:

| Field | Source | Used for |
|---|---|---|
| word index, arm id | `next_instr`, the installed handler | which template to expand; compilation refuses an entry whose word holds a different arm |
| edge | the next entry's word | branch directions, `list_step`'s item or end, other cases |
| frame event | the frame pointer against the previous entry's | enter (with the callee's code and function version), return, residual, or none |
| operand facts | for each operand the arm's guards test: the tag class; for an object, `ob_type`, the type version and, where the arm has a shape guard, the shape | settling guards; kind guards on loads |
| case trail | written by the arm, in the observing compilation only | leaf cases that nothing else recovers |

- **Case trails.**  For a leaf with several non-raise cases whose outcome
  leaves no mark on the edge or the facts, the generator emits
  `IR_LOG_CASE(k)` on each case edge.  It expands to nothing in the
  normal evaluator, and to a bit test and a log write in the observing
  one.
- **Size.**  The log holds at most 2,000 entries of a few tens of bytes,
  in the thread state.
- **Residual sites.**  At a residual site (§6.6) the recorder logs the
  call, then logs nothing until the callee returns.

**When recording ends.**

| Condition | Outcome |
|---|---|
| The root frame reaches the header again at depth 0 | close: a loop trace |
| The header of another loop with a trace, at depth 0 | close with a link to that trace |
| The root frame returns or unwinds; a raise; a generator switch; an arm with no template | abort |
| More than 2,000 entries | abort; the trace manager marks the deepest callee residual if one dominates the log |
| A monitoring change, a GIL drop request or a signal | abort at the next hook |

A side trace records in the same way from its parent exit's word, with
its slot map seeded from the parent's snapshot, and links at a loop
header with a trace.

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
values with a dirty bit.  The first read of a home is a
`LOADF Frame.slots[k]` with a guard on its logged tag class.

**Templates.**  The generator prints one read-only template per arm,
with visible macros expanded.  A template holds primitives, field
operations, `alloc`, leaf calls, branches with labelled edges,
`publish ... retire`, and exits, each naming its row or field by id.
The same walker has an evaluation mode, which runs a template
concretely for differential tests (§7).

**How each case is settled:**

| Row or edge | Settled by |
|---|---|
| tag tests | the logged tag classes |
| type, shape and function-version guards | the logged version and shape, and the feedback recipe |
| feedback readers | the feedback, read as constants |
| bounds tests and branch words | the edge |
| overflow and NaN | the next entry's tag class of the destination |
| leaf cases not otherwise recoverable | the case trail |
| `each` with a constant bound | unrolled, up to 16 |

Every edge not taken becomes a `GUARD`.  The generator checks the **log
contract**: every case edge in a traceable arm is recoverable from
{logged facts, edge, feedback}, or carries a case trail, or is `cold`.

**Trace-local specialization.**  When a word holds its family's generic
arm, compilation expands the candidate arm whose guards the logged facts
satisfy, in the admission order the family's adaptation macro states
(`Add.Int`, `Add.Float`, `Add.Text`).  This applies to families whose
admission tests are tag tests: numeric, comparison, truth and branch.
Adaptation itself is never compiled.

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

There is one `GUARD` kind.  Its snapshot follows from the verifier's
label on the edge (§3.5):

| Edge | In the trace | Resumes |
|---|---|---|
| restartable | `GUARD` | before the word (V8's eager deopt *(memory)*) |
| post-action, reaching a declared point with no further action | `GUARD` | at that point: after the word, or at a raise point with the exception pending (V8's lazy deopt) |
| post-action, otherwise | no guard: the path is compiled out of line and rejoins or exits at its point | — |

**Guard elimination is CSE.**  A guard is a compare over field loads
(`type_is` is `LOADF Object.type`, `LOADF Type.version`, `eq`).  A later
identical compare, with no write to those fields and no `runs_python` in
between, is the same value, so its guard is removed.  Facts are killed by
writes to the fields in their definitions.

| Kind | Example | Fact | Survives an opaque call |
|---|---|---|---|
| tag | `both_inline_int`, `is_object`, `cursor_is_index` | `inline_int`, `object`, `tagged_index` | yes |
| exact builtin type | `exact_list_iter`, `is_module` | `exact<T>`, layout | yes (builtin types refuse `__class__` assignment) |
| type version, shape | `type_is`, `shape_is` | `type_version`, `has_values` | no |
| function version | `function_version`, generic-site feedback | `exact<function>` and version | no |
| global and builtin dict keys versions | the global-read macros | keys version | no |
| bounds | `list_step` | `in_bounds` | no |
| integer overflow, float NaN | cold cases | result kind | yes |
| eval breaker (signals, GC, queued finalizers, monitoring, loop switch) | `POLL_GUARD` at backedges and inlined frame starts | — | — |
| instrumentation current, PEP 523 hook, frame space, recursion budget | per inlined call | — | — |
| caller continuation | after an inlined return: the caller's `return_pc` is the expected word | — | — |
| frame disturbed | after each opaque `runs_python` call | — | — |
| C stack margin | before each residual call | — | — |
| finalizer queue empty | on the zero path of a CLOSE | — | — |
| branch direction, logged case | branch words, case trails | the case's facts | per fact |
| loop-carried kind | a phi whose backedge value lacks the entry guard's fact | the kind | — |

Heap facts are re-checked after opaque calls.  Watchers that set a
trace's invalidation flag, tested after each opaque call, would keep
them alive across calls (PyPy's `guard_not_invalidated` *(memory)*).
That is an extension (§8).

### 6.5 Snapshots and exits

**Snapshots.**

```
snapshot := resume (before word X | at word X's point | at raise point w, exception pending)
            frames:   [(depth, code, word)]
            homes:    [(depth, slot) -> ref, ownership]          -- dirty homes only
            releases: [ref]                                      -- owners closed after the homes are written
```

- Only dirty homes are listed: those written in the trace since the last
  flush.  LuaJIT likewise records only modified slots *(memory)*.
- *releases* lists owners the trace holds that the interpreter state
  does not.  They are closed after the homes are written, in the
  `publish ... retire` order.
- Snapshots are shared between guards with no home write in between.
- Snapshots are per point, not per word.  For example, `publish [dst =
  z] retire [..., old(dst)]` gives one state before the word, with
  `old(dst)` in the home, and another after it, with `z` stored.
- No snapshot sits inside an inlined return: the return acts as a whole.

**Exits.**
- **The path.**  Each guard jumps to a small stub, which loads its exit
  number and jumps to one generic handler.  The handler saves the GPRs
  and XMMs to an `ExitState`, then calls `_PyTrace_Exit(tstate, frame,
  trace, exit, state)`.  That function writes each dirty home from its
  register or spill slot (boxing inline numbers and DUPing borrowed
  values), sets `instr_ptr` and the current frame, closes the releases,
  bumps the exit's counter, and returns the target.
- **The target** is `exec->jit_entries[X]` if the code's unit is
  published, else the evaluator's dispatch.  The stub restores the stack
  pointer, and the callee-saved registers where the convention needs it,
  then tail-calls the target.
- **Raise exits** return `_PyEval_JitProcessError` with the exception
  already set.
- Exits in a trace never build a frame, because inlined frames are real.
  Hot exits grow side traces rather than faster exits, as in LuaJIT's
  `lj_snap_restore` *(memory)*.

**Calls into Python.**  Before an opaque `runs_python` call:
1. `FLUSH`: store the dirty homes with their owners and set
   `instr_ptr`.  Readers of a waiting frame (`f_locals`, tracebacks,
   `inspect`, the monitoring walk) see coherent homes.
2. `CALL leaf`: the leaf drains the finalizer queue before it returns.
3. `GUARD not disturbed`, for each frame whose homes the trace keeps:
   the root and the inlined frames.  On failure, the trace takes a
   post-action exit at the word's point.  It writes only the call's
   result, clears the bits, and the interpreter rereads the homes.

| Across an opaque call | |
|---|---|
| frame homes and their forwarding | survive: they change only by a parked write, which sets `disturbed` (§2.6) |
| value facts | survive |
| heap facts | die |
| feedback constants | survive, guarded by their facts |

**Releases.**  A CLOSE is a decrement.  At zero it makes a cold call to
the C deallocator, then tests the finalizer queue.  If something was
queued, the trace exits at the word's point, where the interpreter
drains in `close_dispatch` (§2.5).
- No FLUSH is needed: a deallocator neither reads homes nor runs Python.
- Heap facts survive a release.

### 6.6 Calls

**Inlining: one rule for every frame entry.**
- The 25 `exit enter(` sites cover the `Call`, `CallKw` and `CallEx`
  families, `GetAttr.Property`, `GetattributeOverridden` and `Generic`,
  `GetItem.Getitem` and `Generic`, `ForIter.Generic`, and others.  Each
  is guards, a `push_*` macro (`alloc Frame` with stores, plus binding
  leaves where needed), then `exit enter`.
- Compilation expands the macro, emits `ENTER`, and goes on with the
  callee's log entries.
- The callee is fixed by a function-version guard.  The version comes
  from feedback at exact and generic sites, or from the log's frame
  event.
- `Return.*` is visible: the callee's locals are closed, the caller's
  destination slot is stored, then `LEAVE`, then a guard on the caller's
  continuation.
- The depth limit is 8.  Generator and observed arms (`ForIter.Gen`,
  `Send.*`, `Call.Generator`, `*.Observed`) are not inlined.

**Residual calls.**
- A call that enters Python but is not inlined calls the leaf
  `_PyTrace_CallResidual(fn, args)`.  It goes through the ordinary
  vectorcall path, so the callee runs in a nested activation, in its own
  unit or the evaluator, with its own loop traces.  This is PyPy's
  `call_assembler` *(memory)*.
- It is used for:
  - recursion (a callee whose code is already on the inline stack);
  - calls past depth 8;
  - callees with a per-code *residual* bit, which the trace manager sets
    after two aborts inside that callee.
- It is a `runs_python` leaf call (FLUSH, call, `disturbed` guard), with
  a C-stack guard before it.  When the remaining C stack is below a
  margin, the trace exits before the word, and the interpreter makes the
  call in place without C recursion.
- A residual call costs about 430 instructions more than an in-place
  call (Appendix A.3).

**Opaque calls.**  Native callables and generic protocols are leaf calls,
and the Python they run is not recorded.  This includes user operators
reached through type slots: `a - b` on two `Vector`s runs
`Binary.Generic`, whose leaf calls `__sub__` in a nested activation.
Operator arms that enter frames in place would fall under the inlining
rule (§8).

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
| `LOADF F` | across anything that neither writes F nor runs Python | if unused; CSE | — | — |
| `STOREF F` | not across loads or stores of F, `runs_python`, or snapshots that name F | no | — | facts over F; forwarded loads of F |
| `ALLOC L` | like a pure op until it escapes | if it never escapes (sinking, §6.8) | — | — |
| `CLOSE` | within the word's publish | if its DUP pair cancels | the word's point, only if a finalizer was queued | nothing |
| `runs_python` | never | no | the word's point | heap facts; homes survive |
| polls | — | — | before the word: the poll guard exits | — |

The generator checks, for traces:
- every arm has a template or a declared reason why not;
- the log contract (§6.3) holds;
- every primitive has a fold function and a lowering or an out-of-line
  copy;
- every `exit enter(` site matches the inlining rule, or is declared not
  inlinable;
- every post-action edge is labelled.

### 6.8 Passes

| # | Pass | Notes |
|---|---|---|
| 1 | Log to SSA, with folding | LuaJIT-style folding and CSE as it emits, through a fold engine keyed by row id |
| 2 | Slot forwarding | a `LOADF` of a home only for the first read; a `STOREF` of a home only at `FLUSH` and exits |
| 3 | Load CSE and guard elimination | keyed on field ids |
| 4 | Store-to-load forwarding | a load after a store to the same field and object, with no `runs_python` in between, takes the stored value; objects from different `ALLOC`s never alias |
| 5 | Refcount elision | no op on uncounted values; DUP/CLOSE pairs whose keeper is not written in between are cancelled |
| 6 | Dead code elimination | keeps guards, effects, and snapshot references |
| 7 | IR verifier | ownership at every snapshot; facts behind removed guards still live; no interior borrow used after a write to its field |
| 8 | Register allocation | forward linear scan; snapshot references keep values live; the phis at `LOOP` set the backedge moves |
| 9 | Code generation | §6.10 |

Extensions on the same IR (§8):
- **Loop peeling with invariant code motion**, by LuaJIT's
  copy-substitution: emit the body twice and CSE the second copy against
  the first.
- **Allocation sinking**: an `ALLOC` and its stores that never escape are
  removed.  Snapshots carry the fields, and exits materialize the object
  with the same `alloc`.  Applied to `ALLOC Frame`, this gives virtual
  frames.
- **Register-passing side-trace links.**
### 6.9 Traces of the examples

Notation: `%n` are SSA values, `[s k]` are snapshots, `f0` is the root
frame.  The arms are those of §3.11.

**`Add.Int`.**  The log says `x`, `y` and the old `dst` are inline ints.

```
%1 = LOADF Frame.slots[x] f0
     GUARD inline_int(%1)       [s0: before the word]
%2 = LOADF Frame.slots[y] f0
     GUARD inline_int(%2)       [s0]          ; both_inline_int is implied: no guard
%3 = int_scaled %1 ; %4 = int_scaled %2
%5 = add_checked_scaled.fits %3, %4 [s0]      ; jo
%6 = from_int_scaled %5
     slot f0.dst := %6 (dirty)                ; no store until a FLUSH or exit
                                              ; CLOSE old(dst): uncounted, removed
```

The machine code is `shl`, `shl`, `add`, `jo`, `shr` and `or`, with no
memory access.  A sum consumed by the next numeric word stays in scaled
form.

**`GetAttr.Shape`.**  The feedback recipe is {type version 1234, shape
3, offset 2}.  The next entry that reads `dst` logs an inline float.

```
%1 = LOADF Frame.slots[obj] f0
     GUARD object(%1)                 [s1]
%2 = as_object %1
%3 = LOADF Object.type %2 ; %4 = LOADF Type.version %3
     GUARD eq(%4, 1234)               [s1]    ; type_version(%2, r)
%5 = inline_values %2, r
%6 = LOADF InlineValues.shape %5
     GUARD eq(%6, 3)                  [s1]    ; has_values(%2)
%7 = LOADF InlineValues.values[2] %5          ; interior borrow of %2
     GUARD inline_float(%7)           [s1]    ; from the consumer's logged kind
     slot f0.dst := %7 (dirty)                ; DUP of an uncounted value: removed
```

The kind guard at the load turns the DUP and the consumer's later CLOSE
into nothing (TraceMonkey's type-specialized loads *(memory)*).  It
resumes before the word, because nothing visible has happened.

**`Call.Exact`, inlined** (spectral_norm's `eval_A(i, j)`; the frame
event gives function version 77):

```
%10 = LOADF Frame.slots[fn] f0
      GUARD default_eval_frame          [s3]
      GUARD exact<function>(%10) ; %12 = LOADF Function.version %10 ; GUARD eq(%12, 77) [s3]
      GUARD frame_space(0x60)           [s3]   ; exact_positional folds: 2 args per feedback
%15 = ALLOC Frame in arena(nslots)
      STOREF Frame.executable %15, code(eval_A) ; STOREF Frame.previous %15, f0 ; ... ten header stores
      STOREF Frame.slots[0] %15, slot f0.tmp1 ; STOREF Frame.slots[1] %15, slot f0.tmp2   ; each, unrolled
      ENTER %15
      POLL_GUARD                        [s4: before the callee's Resume]
      ... eval_A's body ...
%20 = <return value>                           ; an inline float
      LEAVE                                    ; closes of the inline-int locals removed
%21 = LOADF Frame.return_pc f0
      GUARD eq(%21, f0.next_word)       [s5]
      slot f0.dst := %20 (dirty)
```

**`ForIter.List`.**  The log shows the item edge.

```
%1 = LOADF Frame.slots[pair.receiver] f0 ; GUARD exact<list>(%1) [s6]   ; entry block
%2 = LOADF Frame.slots[pair.cursor] f0   ; GUARD tagged_index(%2) [s6]
LOOP
%3 = PHI %2, %10
%4 = untag_index %3
%5 = LOADF List.size %1
     GUARD below(%4, %5)              [s6]     ; the end edge restarts ForIter in baseline code
%6 = LOADF List.items %1 ; %7 = LOADF Array.items[%4] %6
%8 = DUP %7
     slot f0.item := %8 (dirty) ; CLOSE old(item)
%10 = tag_index (add %4, 1)
     slot f0.pair.cursor := %10 (dirty)
... body ...
```

**Object-model operations at work: `self.x += 1`.**

```python
for i in range(n):
    self.x += 1
```

The words are `ForIter.Range`, `GetAttr.Shape`, `Add.Int`, and
`AttrWrite.Shape`, the store macro, with the same two checks.  One
iteration as emitted:

```
%a = LOADF Object.type %self ; %b = LOADF Type.version %a ; GUARD eq(%b, V)       ; load
%c = LOADF InlineValues.shape %iv ; GUARD eq(%c, S)
%x = LOADF InlineValues.values[k] %iv ; GUARD inline_int(%x)
%y = add_checked(%x, 1) ; GUARD no overflow
%a2 = LOADF Object.type %self ; %b2 = LOADF Type.version %a2 ; GUARD eq(%b2, V)    ; store
%c2 = LOADF InlineValues.shape %iv ; GUARD eq(%c2, S)
%old = STOREF InlineValues.values[k] %iv, %y ; CLOSE %old
```

| Pass | Effect | Why it is sound |
|---|---|---|
| CSE and guard elimination | the store's three loads equal the load's, so its guards go | the only write in between, to `InlineValues.values[k]`, kills facts over that field only |
| Refcount elision | `CLOSE %old` goes | `%old` is `%x`, an inline int |
| Peeling and invariant code motion (extension) | the type and shape checks leave the loop | `self` is invariant, and nothing in the loop writes `Object.type`, `Type.version` or `InlineValues.shape` |
| Store-to-load forwarding across the backedge, after peeling | the next iteration's `%x` is `%y`, a phi | no other write to the slot and no `runs_python` in the loop |

After CSE the loop body is: one type-version check, one shape check, the
slot load with its kind test, the checked add, the store, and the range
step.  With peeling it is the checked add, the store, and the range step.
The store stays, because other code can see the object.

**Object-model operations at work: raytrace's Vector temporaries.**
`reflectThrough` runs `d = normal.scale(self.dot(normal))`, then
`d.scale(2)`.  Both are method calls, so they are inlined, and so is the
`Vector(...)` construction (`Call.Init` with `__init__`):

```
%v = ALLOC Object(Vector) + InlineValues
     STOREF InlineValues.values[0] %v, %kx ; ... [1] %ky ; ... [2] %kz     ; __init__
%dx = LOADF InlineValues.values[0] %v                                     ; in d.scale(2)
...
%w = ALLOC Object(Vector) + InlineValues ; STOREF ... 2*%kx, 2*%ky, 2*%kz
     CLOSE %v                                                             ; d dies at return
```

| Pass | Effect |
|---|---|
| Guard elimination | `d`'s type check goes: its type is the constant class.  Its shape check goes when the slot-adding store in `__init__` is a visible macro, since the trace then knows the shape it leaves. |
| Store-to-load forwarding | `d.x`, `d.y` and `d.z` are the values just stored, so the loads go |
| Refcount | `CLOSE %v` reaches zero on its cold path: a C deallocation, no Python |
| Allocation sinking (extension) | `%v` never escapes, so its `ALLOC`, its three stores and its `CLOSE` are removed.  A snapshot that needs `d` carries {Vector, %kx, %ky, %kz}, and the exit handler materializes it. |

Temporaries made inside `Vector.__sub__` and `__add__` stay inside
opaque operator calls, until the operator arms enter frames in place
(§8).

### 6.10 Backend

- **Emitter.**  A direct x86-64 emitter, with forward linear-scan
  allocation over the SSA order.  An interval ends at the last use or the
  last snapshot reference.  Doubles go to XMM registers and the rest to
  GPRs, except `rbp`.
- **Lowerings.**  About 30 primitives are lowered to machine code: tag
  tests, `int_scaled`/`from_int_scaled`, checked add, subtract and
  multiply, double arithmetic and compares, `number_as_double`,
  `float_word`, `untag_index`/`tag_index`, `LOADF`, `STOREF`, `DUP` and
  `CLOSE`.  Every other primitive is called out of line through a
  generated copy of its C body.  Each lowering is tested against that C
  body on generated values.
- **Calls.**  Leaves are called with the SysV convention, through the
  baseline's support image and PLT when out of rel32 reach.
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
  - At `T_side` exits, the handler sets the recording bit and resumes at
    the exit's word in the observing evaluator.
  - The compiled side trace is linked by patching the exit stub.
  - Its link goes through memory: the handler writes homes first, and
    the side trace begins with loads whose guards it can often prove from
    the parent's facts.
  - Limits: 100 side traces per root, depth 8; an exit whose side trace
    aborts 4 times is blacklisted.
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
  thread may be inside it.

### 6.12 Integration

- **Entry** is only from baseline code, through the patched backedge
  copy of `Jump.Warm`; a loop running in the interpreter reaches its unit
  by OSR first.  The counter is a hole in the copy, bound to a
  per-backedge word in the unit.  The `.rop` text of `Jump.Warm` is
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
  drops the GIL inside a call.  The templates keep every arm's locks,
  because they are the arms.

## 7. Validation

| Check | What it catches | When |
|---|---|---|
| Reference evaluator against the build: every arm on generated operands (every tag class, objects of each layout) | an arm or macro that disagrees with its C | every DSL change |
| Template evaluation mode against the interpreter arm, every traceable arm | a template that disagrees with its arm | every generator change |
| Primitive lowerings against their C bodies on generated values | a wrong machine lowering | every backend change |
| Log replay with perturbation (edges flipped, kinds changed) | compiler errors on paths not seen | every compiler change |
| Differential runs: kernels and the smoke set with `PYTHON_TRACE=off` and `always` | wrong traces | every tracing change |
| `PYTHON_TRACE=exits` (seeded random guard failures) and `deopt` (exit at every snapshot point) | wrong snapshots and owners at exits | every tracing change |
| Exit fuzzing: generated loop bodies with types switching mid-loop, lists mutated by callees, `__del__` and weakref callbacks, `f_locals` writes from Python and from C, deep recursion through residual sites, `sys.settrace` turned on mid-loop | parking, finalizer-queue and invalidation errors | every tracing change |
| Finalizer timing: the upstream tests that read a finalizer's effect in the next statement, run with `PYTHON_TRACE=always` | a tier draining later than the interpreter | finalizer and tracing changes |
| Heap-fact audit (assert builds): after each CLOSE's zero path, recheck the live heap facts a trace relies on | a deallocator that changes reachable state | tracing changes |
| Injected allocation failure (`set_nomemory` tests) under every tier | a wrong generated raise point | allocation and tier changes |
| Refleak runs (`-R 3:3`) of the trace tests and loop-heavy modules | ownership errors at exits | tracing changes |
| Full suites, release and `--with-assertions` builds, with `PYTHON_TRACE=on` and `always` and the baseline `on` | everything | at each join |

The smoke set gates each unit, and the full suites gate each join, with
the regrtest timeouts of the standing rules.  Timing is recorded, not
gated.

## 8. Next steps

The work is ordered.  The DSL refactor comes first, because the
interpreter, the stencils and every JIT pass consume what it produces.
The runtime-model work runs alongside it, and four tracing units start
at once.  Sizes are guesses: S is about 2-4 agent-hours, M 4-8, L 8-16.
Each item leaves the interpreter and the baseline passing.

### 8.1 Refactor the DSL onto JIT-visible primitives

| # | Item | Goal | Size | Depends on | Unblocks |
|---|---|---|---|---|---|
| 1 | **Speculation construct** | The `branch` node with edge frequencies and targets, and restartable/post-action labels; `guard` and `cold` become sugar.  Generated C changes little; large per-arm deltas are flagged. | M (Opus design, Sonnet edits) | — | 2, 3; trace guards |
| 2 | **Implicit allocation failure** | `allocates` leaves and `alloc` get a generated cold failure edge with a derived raise point.  The 15 allocation-only raise edges, 6 raise points and the `raises` of 14 arms are deleted.  Checked by the `set_nomemory` tests. | S-M (Opus checker change, Sonnet edits) | 1 | 6; templates |
| 3 | **Layouts and field operations** | `layout`, `load`/`store`, `Obj<L>`/`as<L>`, facts as field predicates with derived kills, alias classes as fields.  The feedback and recipe layouts move into the form.  First layouts: Object, Type, HeapType, InlineValues, Dict, DictKeys, List, Tuple, the iterators, Cell, Function, Method, Code, Frame, Thread. | L (Opus) | 1 | 4, 6; templates; optimizer |
| 4 | **`alloc`, `each` and the hot visible helpers** | The two constructs.  Then as macros: `list_step`, `tuple_step`, `range_step`, the `admitted_*` and global readers, the boolean guard helpers, `push_exact`, `push_bound_exact`, `push_init`, `retire_frame_empty`, `deliver`, `events_pending`, `frame_space`.  Full suites and timing at the end. | L (Opus constructs, Sonnet rows) | 3 | 5; trace calls |
| 5 | **The remaining visible helpers** | The other visible rows family by family, and every `push_*` with its binding leaves.  Leaves are marked `leaf`, and `pure` where true. | L (Sonnet fan-out; Haiku for guard conversions) | 4 | inlining of all 25 frame entries |
| 6 | **Reference evaluator** | A Python evaluator over `rop_model` graphs, with primitive models and leaves through `ctypes`, and the differential test of every arm. | M (Sonnet) | 3 | the Python leg of template tests |

### 8.2 Runtime model

| # | Item | Goal | Size | Depends on | Unblocks |
|---|---|---|---|---|---|
| 7 | **Refuse jumps of a caller with a call in flight** | The frame-jump setter refuses them.  Delete `pending_redirect`, the 43 post-call `redirect_status` checks, the `redirected` cases, `retire_abandoned`, and the pending-redirect completion in `deliver`.  Update `test_ir_debugger_entry` and the redirect tests. | S-M (Sonnet, Opus review of the setter) | — | 10 |
| 8 | **Parked frame-locals writes** | The parked list on the frame object, the `disturbed` bit, and every frame-local writer on the parking path. | M (Opus) | — | 9; the trace's `disturbed` guard |
| 9 | **Remove the call anchors** | Delete `anchor_for_call`, `arg`, the anchor part of `retire_failed_call`, and the `roots(...)` debts at 60 sites.  The verifier lets home borrows cross `runs_python`.  Rewrite the anchor tests and record per-arm deltas. | M (Opus checker change, Sonnet fan-out) | 8 | traces running program code |
| 10 | **Finalizer queue** | The queue, its entries and its hooks (§2.5); the drains at `close_dispatch`, `process_error`, the end of `runs_python` leaves, polls, `gc.collect()` and teardown; the collector's finalizers through the queue; `push_*` declared `spends` without `releases`; `releases` out of the reentry set.  Rewrite `test_sort::test_key_with_mutating_del` and the project's reentrancy tests.  Full suites at the end. | L (Opus) | 7 | traces running program code |
| 11 | **Generic-site call feedback** | The callable's identity or function version, and a saturating count, at `Call.Generic` and `CallKw.Generic`. | S (Sonnet) | — | inlining at generic sites |
| 12 | **Documentation** | `register-ir.md`, `call-and-frame-lifetimes.md`, `lifetimes-and-language-semantics.md`, the language reference. | S (Sonnet) | each landing | — |

### 8.3 Tracing JIT

These four start at once.  None depends on the DSL's form: the log
records words, edges, frames and operand facts, and the backend consumes
the IR of §4.2, which tests can build by hand.

| # | Item | Goal | Size | Depends on | Unblocks |
|---|---|---|---|---|---|
| 13 | **Recording hook and path log** | The recording bit in the observing evaluator's test; `observe_word` calling the recorder; the `_PyEval_SwitchesLoop` rule; the log format; `IR_LOG_CASE` in the observing compilation; `-X trace_dump` and `-X trace_log`; the monitored-speed cost measured | M (Opus) | — | 16, 17 |
| 14 | **Counter and trace manager** | The `Jump.Warm` counter hole and cold call; thresholds, penalties, blacklisting, the residual bit; the trace table; patching backedge copies; unlinking and memory reclamation | M (Sonnet, Opus review) | — | 17-20 |
| 15 | **Backend scaffolding** | The emitter, linear scan, exit stubs and `_PyTrace_Exit`, entry through patched copies, callee-saved handling, code memory, unwind and the perf map; tests on hand-built IR and on primitive lowerings; the `exits` and `deopt` modes | L (Opus) | — | 18-20 |
| 16 | **Log replay** | Saving logs and recompiling them in-process with perturbations | S (Sonnet) | 13 | compiler tests, exit fuzzing |

These wait for the DSL:

| # | Item | Goal | Size | Depends on | Unblocks |
|---|---|---|---|---|---|
| 17 | **Templates and log-to-SSA** | The template product, the fold and lowering table, the log contract check, compilation from the log (§6.3), the template evaluation mode | L (Opus) | 1, 2, 3, 13 | 18 |
| 18 | **Optimizer and snapshots** | Passes 2-7 of §6.8 on field ids; snapshots with resume classes; the CLOSE queue check | L (Opus) | 17, 15; 9 and 10 before traces run program code | 19, 20; first gains on loops without calls |
| 19 | **Side traces and linking** | Side traces from hot exits, trace trees, links at loop headers | M (Opus) | 18 | gains on branchy loops |
| 20 | **Calls** | The inlining rule for `exit enter(` sites with real frames (exact, bound and class calls after 4, the rest as 5 converts them); the continuation guard; residual calls with the C-stack guard; FLUSH and the `disturbed` guard; generic-site targets | L (Opus) | 18, 4 (5), 8, 11 | gains on call-carrying loops |

**Concurrency.**  At most two Opus units run at once:
- first, the speculation construct with the recording hook, and the
  backend scaffolding next;
- then layouts with the finalizer queue, then `alloc`/`each` with
  templates;
- Sonnet units fill alongside.

### 8.4 Extensions after the first tracing JIT

In order of expected value; each one is a separate unit on the same IR.
1. **Operator arms that enter frames in place**, so the inlining rule
   covers `__add__` and its kind.  0.24 of raytrace's samples are in
   operator dunders.
2. **Loop peeling with invariant code motion.**
3. **Watchers** (dict, type, function) with a per-trace invalidation
   flag, so heap facts survive calls.
4. **Allocation sinking**, and with it virtual frames.
5. **Register-passing side-trace links.**
6. **Bounded unrolling of recursion and of short inner loops**, if
   measured worthwhile.
7. **Tracing generator transfers**, and function-entry traces if loop-less
   hot code is measured.

## 9. Expected effects and risks

### 9.1 Expected effect of the tracing JIT on its interpreter

These are estimates from Appendix A, not measurements.  Their error is
large.

| Kernel | Expected time | Why | With the extensions |
|---|---|---|---|
| nbody | 0.3-0.6 | float arithmetic on inline words in registers; inner loops in a trace tree | peeling, register links |
| spectral_norm | 0.4-0.7 | one inlined exact call per iteration, inline numbers | virtual frames |
| fannkuch | 0.7-0.9 | list loops; slicing stays leaf calls | invariant `List.*` loads hoisted |
| float | 0.7-0.9 | all three loops trace with `Call.Init` inlined; `sin`, `cos` and `sqrt` are leaf calls | allocation sinking of the Points |
| richards | 0.75-0.95 | 4 Python starts and 10 branches per iteration; homes survive its calls | watchers, peeling |
| deltablue | 0.85-1.0 | short loop bodies with calls | virtual frames |
| go | 0.85-1.0 | branchy (16% of branch events at biased sites); recursion and generic entries traced through residual calls and inlining | register links, peeling |
| raytrace, chaos | 0.95-1.05 | method-call temporaries visible but allocated; operator dunders opaque (raytrace 0.24 of samples, chaos 0.05) | operator arms in place, then allocation sinking: the main gain |
| deepcopy variants | 0.9-1.0 | generic entries inlined; time mostly in dict and copy leaves | — |
| xml_etree_generate, xml_etree_process | 0.95-1.05 | the serializer's loop traced; its recursion residual | recursion unrolling |
| json, logging, pickle, xml parse and iterparse | 0.95-1.0 | the traced loops call C for most of the work | — |
| generators, coroutines, nqueens, comprehensions | 1.0 (nqueens and comprehensions to 0.9 on their other loops) | generator frames are not traced | generator transfers |

The runtime-model items cost the normal path little:
- **Parking** costs nothing on the normal path.
- **Removing the anchors** saves up to about 2% on call-heavy kernels
  (Appendix A.4).
- **The finalizer queue** adds one load and branch per `runs_python`
  leaf call: about 0.06-0.17% of instructions on richards, go and chaos,
  offset where the same arms lose their `redirect_status` check.

### 9.2 Risks

| Risk | Evidence | Mitigation |
|---|---|---|
| Exits dominate on branchy loops | richards 37% and go 16% of branch events at biased sites | side traces; exit-rate blacklisting bounds the loss |
| The log cannot settle a case | the generator check reports it per arm | case trails, or `cold` |
| Monitored execution slows | one load and OR per word | measured by the recording-hook unit |
| Ownership errors at exits | the snapshot rules of §6.5 | the IR verifier, the `exits` and `deopt` modes, refleak runs |
| Residual calls cost more than measured, or recurse deep on the C stack | about 430 extra instructions measured | the C-stack guard; measure in the calls unit |
| Finalizer deferral breaks a test not found by the survey | 1 upstream test known to break; 66 read by hand | the first act of the queue unit is a full suite run |
| The DSL refactor slips | items 3 and 4 gate items 17-20 | items 13-16 proceed; hand-built IR keeps the backend moving |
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
| raytrace (20x20) | 14,283 | 20,238 | 1.42 | 1.42 | Vector 13,638 (12,840 at `Return.Empty`), Ray 3,738 |
| chaos (500 iters) | 15,409 | 22,264 | 1.44 | 1.44 | range and range_iterator 13,004, GVector 5,001 |
| go (10 games) | 25,092 | 7,494 | 0.30 | 0.018 | int 7,032 |
| deltablue (n=100) | 16,681 | 559 | 0.034 | 0.034 | OrderedCollection 526 |
| richards (1 run) | 116,271 | 2,344 | 0.020 | 0.020 | range_iterator 2,328 |
| spectral_norm (1 product) | 34,060 | ~530 | 0.016 | 0.016 | enumerate, tuple |
| float (5,000 points) | 14,999 | 6 | 0.0004 | 0.0004 | the Points die in one `list_dealloc` at the end |
| nbody (1,000 steps) | 16,000 | 2 | ~0 | ~0 | floats are inline words |

No class in these kernels defines `__del__` or creates weak references,
so a trace's CLOSE never finds the queue non-empty on them (§2.5).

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
| richards | 462M | 377k (`BranchTruth.Generic` 315k) | 432k | 8.2M | 1.8% |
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

Method: every `exit raise(...)` in `Python/register_ops/*.rop` traced
back through its block to the row whose error edge feeds it.  An edge is
allocation-only when that row's only failure is allocation (`box_i64`,
`build_tuple`, ...); a raise point is allocation-only when every edge
into it is; an arm when every raise edge it has is.  `concat_text`
counts as allocation-only although its allocation is size-dependent.
Poll errors (`end_poll` 19 edges, `poll` 6) are signals, so semantic.
Injected-failure tests: `rg -l 'set_nomemory|inject_memory_error'
Lib/test` finds 28 tests in 23 files.

### A.7 Helper classification

Method: every `extern helper` row read with its C body, one or two
levels of callees.  A helper is visible when its body is loads, tests and
stores over runtime-owned layouts with at most a bounded loop; it stays a
leaf when it enters hash tables, string building, generic protocols, or
more than about 60 lines.  The boundary rows are judgement calls; the
totals (141 visible, 159 leaves) are good to about ±10.

## Appendix B. Prior art

| System | What it does | What this design takes or avoids |
|---|---|---|
| LuaJIT | One IR level whose memory operations know the object model (`FLOAD` field ids, `HREFK`/`HLOAD`, `ALOAD`/`ASTORE`, `TNEW`/`TDUP` with stores); alias analysis on field ids; slot snapshots of modified slots; a generic exit handler; side traces and trace trees; hot counters, penalties, blacklisting; on-the-fly folding; copy-substitution peeling; allocation sinking | One IR level with field ids as alias classes; allocation as an operation with initialising stores; snapshots of dirty homes; the exit handler; side traces, trees and blacklisting; peeling and sinking as extensions |
| PyPy and RPython | The meta-tracer runs jitcodes, the interpreter's own flow graphs, with concrete values.  Visible unless marked (`@dont_look_inside`, `@elidable`, `@unroll_safe`); `promote`; quasi-immutables with `guard_not_invalidated`; `call_assembler`; `guard_not_forced`; virtuals and virtualizables | Recording over the interpreter's own semantics; visible-by-default helpers with declared leaves; `each`; residual calls as `call_assembler`; the `disturbed` guard for part of `guard_not_forced`'s role; watchers and virtual frames as extensions |
| V8 (Ignition, Sparkplug, Maglev, TurboFan, CSA, Torque) | Bytecode plus a feedback vector shared by the interpreter and baseline; simplified operators (`CheckMaps`, `LoadField`, `Allocate`) lowered later; FrameState for deopts, eager before an operation and lazy after a call; code dependencies.  Torque, a parsed and checked language, replaced most of the CSA builder.  `JSCallReducer` restates hot builtins, a second statement of semantics | Feedback as compile-time input kept sound by guards; field guards and loads; snapshots as FrameState; a parsed DSL over a staged builder; builtins visible from their one statement, so nothing is restated.  Not taken: two IR levels, and fatal out-of-memory (§2.4) |
| TraceMonkey | Type-specialized traces with guards at loads; trace trees; blacklisting | Kind guards at loads; trees for nested loops |
| HotSpot | Uncommon traps leave optimized code for the interpreter at a bytecode with a rebuilt frame | The model for restartable guards |
| Truffle and Graal | Partial evaluation of AST interpreters; `@CompilationFinal`; `transferToInterpreterAndInvalidate()`; explicit branch profiles | `miss` and `cold` edges are the declared form of a transfer and a profile.  Whole-interpreter partial evaluation is not needed: arms are small |
| JSC (offlineasm, DFG, B3) | The LLInt in a portable assembler DSL; DFG nodes declared with result types and clobber sets by abstract heap | Clobber sets by field, our alias classes |
| HHVM HHIR | One typed IR declared in a table, with effects, raise and reenter flags, and explicit refcounts | Declared effects per operation, explicit refcounts |
| Cinder | HIR with refcount insertion from borrow and steal declarations | Considered for refcounts and not taken (§4.5) |
| CPython tier 2 | Micro-op traces with side and warm exits; global and type watchers; a hand-written abstract interpreter (`optimizer_bytecodes.c`) restating each micro-op; a copy-and-patch backend keeping values in memory | Watchers as an extension.  The abstract interpreter is the warning that motivates one declared statement of facts and effects |
| CPython gh-139109 | Trace recording replaces projection (`4fa80ce74c6`) through dual dispatch, measured at +1.1% geomean with Richards 2x faster and the worst kernels 10-15% slower; value recording (`141fd8b8943`) | The recording bit in the observing evaluator; logged operand facts |

Entries marked *(memory)* in this document, and the descriptions above,
come from memory of those systems rather than their sources.  Parameter
values and file names may be off; no decision depends on them.
