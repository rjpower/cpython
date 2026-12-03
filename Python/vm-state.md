# Python VM State

The VM runs a register IR with a specializing adaptive interpreter
([PEP 659](https://peps.python.org/pep-0659/)). The first call of a code
object lowers its stack bytecode to the IR. See
[the interpreter](../InternalDocs/interpreter.md).

# Frame state

Almost all interpreter state is stored in the frame structure,
`_PyInterpreterFrame`. A pointer to the current frame is held in `frame`.
It contains:

- **slots**: the local variables (a.k.a. "fast locals"), cells, free
  variables, constants, a discard slot and the temporaries, in one array of
  values (`frame->base`)
- **instruction pointer** (`instr_ptr`), and the base of the executing copy's
  words (`ir_words`)
- **code object** (`f_executable`), which holds the stack bytecode, the lowered
  IR, lists of constants and names, the exception handling table, and the
  table that translates instruction offsets to line numbers
- **return pc** and **return slot**, only relevant during calls, telling the
  interpreter where to continue and which slot receives the result

Frames are linked in a singly-linked list via the `previous` pointer, pointing
from callee to caller. The frame also holds the current function, globals,
builtins, and the locals converted to dict (used to support the `locals()`
built-in). See [frames](../InternalDocs/frames.md).

## Slots and temporaries

There is no stack pointer. The temporaries are fixed slots that the register
CFG assigns; a temporary that holds no value is NULL.

## Instruction pointer

The canonical, in-memory representation of the instruction pointer is
`frame->instr_ptr`. It points to a word of the frame's executing copy. The
evaluator passes the word being run to each handler as an argument, and
`frame->instr_ptr` names it where code outside the handler needs it: a
callee, an exception or a monitoring event.

## Unwinding

Unwinding uses the exception table of the IR to find the next point at which
normal execution can occur, or fails if there are no exception handlers.
See [exception handling](../InternalDocs/exception_handling.md).

# Thread state and interpreter state

Another important piece of VM state is the **thread state**, held in `tstate`.
The current frame pointer, `frame`, is always equal to `tstate->current_frame`.
The thread state also holds the exception state (`tstate->exc_info`) and
recursion tracking data (`tstate->py_recursion_limit`, which each frame's
`depth` is compared with, and `tstate->c_stack*`).

The thread state is also used to access the **interpreter state**
(`tstate->interp`), which holds the "PEP 523 function"
(`tstate->interp->eval_frame`). The "eval breaker" flags are in the thread
state (`tstate->eval_breaker`).
