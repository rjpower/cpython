# Frames

Each call to a Python function has an activation record, commonly known as a
"frame". It contains information about the function being executed, consisting
of two parts:

* The header: the per-frame object references needed by the VM, including
  globals dict, code object, instruction pointer, the previous frame, etc.
* The slots: the local variables (including arguments, cells and free
  variables), then the temporaries, which hold the values of expressions
  being evaluated.  The instructions of the register IR name slots by
  number (see [Include/internal/pycore_ir.h](../Include/internal/pycore_ir.h)).

A frame has `co_framesize - FRAME_SPECIALS_SIZE` slots, a fixed number. The
slots are numbered `[locals, cells, free variables, constants, discard,
temporaries]`. The constant slots hold the code's scalar constants and
immortal objects, which a frame copies in and does not own. The discard slot
takes a result that nothing reads, and `f_locals` never shows it. There is no
stack pointer: every slot holds a value or NULL. A temporary that no
instruction has written yet, or that an instruction consumed, is NULL, so
the code that walks a frame (clearing it, the garbage collectors, `f_locals`,
setting `f_lineno`) visits every slot and skips NULL.

The definition of the `_PyInterpreterFrame` struct is in
[Include/internal/pycore_interpframe_structs.h](../Include/internal/pycore_interpframe_structs.h).

# Allocation

Python semantics allows frames to outlive the activation, so they need to
be allocated outside the C call stack. To reduce overhead and improve locality
of reference, most frames are allocated in two per-thread stacks that share
one data stack: the frame stack holds their headers and the value stack holds
their slots, and `frame->base` points to slot 0 (see
`_PyThreadState_PushFrame` in [Python/pystate.c](../Python/pystate.c)).

Frames of generators and coroutines are embedded in the generator and coroutine
objects, with their slots, so are not allocated in the per-thread stacks. See
`_PyGenObject` in
[Include/internal/pycore_interpframe_structs.h](../Include/internal/pycore_interpframe_structs.h).
A frame that keeps its slots, as these do, has them in `owned_slots`, and
`base` points there.

## Layout

The value stack grows from the start of a chunk of the thread's data stack,
up to `tstate->datastack_top`, and the frame stack grows from its end, down
to `tstate->datastack_limit`, so that one test,
`_PyThreadState_HasStackSpace()`, checks the room for both:

```
  chunk:  | slots of A | slots of B ... |    free    | header B | header A |
          ^ data[0]                     ^ top        ^ limit
```

When a call has no room, both the header and the slots go to a new chunk
(`push_chunk()`). The chunk records `value_top`, the top of the value stack
before its first frame was pushed, which popping that frame restores.

A chunk also keeps an `initialized` frontier: the cells below it hold
defined values, and inactive cells are NULL. Reserving a frame fills only the
uncertain suffix with NULL. Writing a header first truncates the frontier, so
that value-capable memory is never read as a header. Popping a frame does not
restore the frontier, and every path that retires a frame leaves the
reusable cells NULL.

A call pushes a new frame and moves the arguments from the caller's window
into its slots (`_PyEval_call_bind_*` in [Python/ceval_call.h](../Python/ceval_call.h)).

### The header

The header contains, among others, these fields:

* The code object (`f_executable`) and the function (`f_funcobj`)
* Globals and builtins dicts, borrowed from the function
* Locals dict (not the "fast" locals, but the locals for eval and class creation)
* Heap allocated `PyFrameObject` for this activation record, if any.
* `instr_ptr`, `ir_words` and `return_pc`, described below
* `return_slot`: the slot of this frame that receives a child's result

The function holds the globals and builtins, so the frame keeps one strong
reference to the function and borrows the other two.

### Frame objects

When creating a backtrace or when calling `sys._getframe()` the frame becomes
visible to Python code. When this happens a new `PyFrameObject` is created
and a strong reference to it is placed in the `frame_obj` field of the header
section. The `frame_obj` field is initially `NULL`.

The `PyFrameObject` may outlive a stack-allocated `_PyInterpreterFrame`.
If it does then `_PyInterpreterFrame` is copied into the `PyFrameObject`,
whose temporaries are NULL at this point.
The previous frame link is updated to reflect the new location of the frame.

This mechanism provides the appearance of persistent, heap-allocated
frames for each activation, but with low runtime overhead.

### Generators and Coroutines

Generators (objects of type `PyGen_Type`, `PyCoro_Type` or
`PyAsyncGen_Type`) have a `_PyInterpreterFrame` embedded in them, so
that they can be created with a single memory allocation.
When such an embedded frame is iterated or awaited, it can be linked with
frames on the per-thread stack via the linkage fields.

If a frame object associated with a generator outlives the generator, then
the embedded `_PyInterpreterFrame` is copied into the frame object (see
`take_ownership()` in [Python/frame.c](../Python/frame.c)).  The copy,
`_PyFrame_Copy()`, moves the slots and leaves NULL behind, because the slots
of a frame on the value stack may be its caller's.

### Field names

Many of the fields in `_PyInterpreterFrame` were copied from the 3.10 `PyFrameObject`.
Thus, some of the field names may be a bit misleading.

For example the `f_globals` field has a `f_` prefix implying it belongs to the
`PyFrameObject` struct, although it belongs to the `_PyInterpreterFrame` struct.
We may rationalize this naming scheme for a later version.


### Entry frames

Each call of `_PyEval_EvalFrameLoop()` from C code keeps an activation record on
the C stack. The record holds an entry frame, a `_PyInterpreterFrame` owned
by `FRAME_OWNED_BY_INTERPRETER`, which becomes the `previous` frame of the
frame that the call runs. Its `instr_ptr` and `return_pc` name a trampoline
word, so a return or a yield from the first frame lands in the trampoline.
Its `Return.External` arm takes the value from the entry frame's slot 1 and
ends the activation. No instruction needs to test whether its frame is the
first one.

### Base frame

Each thread state contains an embedded `_PyInterpreterFrame` called the "base frame"
that serves as a sentinel at the bottom of the frame stack. This frame is allocated
in `_PyThreadStateImpl` (the internal extension of `PyThreadState`) and initialized
when the thread state is created. The `owner` field is set to `FRAME_OWNED_BY_INTERPRETER`.

External profilers and sampling tools can validate that they have successfully unwound
the complete call stack by checking that the frame chain terminates at the base frame.
The `PyThreadState.base_frame` pointer provides the expected address to compare against.
If a stack walk doesn't reach this frame, the sample is incomplete (possibly due to a
race condition) and should be discarded.

The base frame is embedded in `_PyThreadStateImpl` rather than `PyThreadState` because
`_PyInterpreterFrame` is defined in internal headers that cannot be exposed in the
public API. A pointer (`PyThreadState.base_frame`) is provided for profilers to access
the address without needing internal headers.

See the initialization in `new_threadstate()` in [Python/pystate.c](../Python/pystate.c).

#### How profilers should use the base frame

External profilers should read `tstate->base_frame` before walking the stack, then
walk from `tstate->current_frame` following `frame->previous` pointers until reaching
a frame with `owner == FRAME_OWNED_BY_INTERPRETER`. After the walk, verify that the
last frame address matches `base_frame`. If not, discard the sample as incomplete
since the frame chain may have been in an inconsistent state due to concurrent updates.


### Remote Profiling Frame Cache

The `last_profiled_frame` and `last_profiled_frame_seq` fields in
`PyThreadState` support an optimization for remote profilers that sample call
stacks from external processes. When a remote profiler reads the call stack, it
writes the current frame address to `last_profiled_frame`. The eval loop then
keeps this pointer valid by updating it to the parent frame whenever a frame
returns (in `_PyEval_FrameClearAndPop`) and increments the sequence.

This creates a "high-water mark" that always points to a frame still on the stack.
On subsequent samples, the profiler can walk from `current_frame` until it reaches
`last_profiled_frame`, then validate the pointer and sequence before using cached
callers. This prevents a later frame that reuses the same `_PyInterpreterFrame`
address from being mistaken for the sampled frame. The cache significantly
reduces the amount of remote memory reads needed when call stacks are deep and
stable at their base.

The update in `_PyEval_FrameClearAndPop` is guarded: it only advances the
pointer and sequence when `last_profiled_frame` is non-NULL AND matches the
frame being popped. This prevents transient frames (called and returned between
profiler samples) from corrupting the cache anchor, while avoiding any overhead
when profiling is inactive.


### The Instruction Pointer

`instr_ptr` points to the word of the executing copy that is running, or, in a
suspended frame, to the word that runs when the frame resumes. During a call
to a Python function it points to the call word, because this is what an
exception traceback shows. `ir_words` is word 0 of the executing copy: jump
targets are offsets from it, and feedback entries lie at fixed negative
offsets from it.

While a frame waits for a child, `return_pc` holds the real word at which it
goes on. A frame that monitoring sent to the switch word keeps the switch
word there instead (see [the interpreter](interpreter.md#observation)).

The value that comes back goes to the caller's slot `return_slot`, which the
calling word sets. For a suspended generator, `return_slot` names the slot of
the value it yielded, where the value sent in goes.

### RESUME

A frame that a call pushes, that the interpreter enters, or that a generator
resumes starts after its `RESUME` when that would do nothing: the eval
breaker has nothing pending and the code's instrumentation is current
(`_PyRop_StartSkips()` in [Python/ceval_macros.h](../Python/ceval_macros.h)).
Otherwise `RESUME` runs. The observing evaluator never skips it.
