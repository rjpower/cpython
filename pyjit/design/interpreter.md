# Register interpreter

The interpreter runs register IR words from a code object's executing copy.
Generated handlers dispatch to one another by tail call. The code owns the
detailed description (`InternalDocs/interpreter.md` in the runtime tree); this
page gives the contract and the map of files. [Status](../STATUS.md) holds
measurements.

Related: [register IR](register-ir.md) (words, operands, source maps),
[calls, frames and lifetimes](call-and-frame-lifetimes.md),
[observer contract](handler-and-observer-contract.md),
[debugger transfers](debugger-frame-transfers.md),
[lifetimes](lifetimes-and-language-semantics.md), [PyValue](pyvalue.md) and
[JIT](jit.md).

```mermaid
flowchart LR
    Source[Python source] --> Stack[Stack bytecode: co_code, .pyc]
    Stack -->|first call: _PyCode_GetExec| IR[Register IR words, code-owned]
    IR --> Exec[Executing copy and feedback]
    Exec --> Normal[Normal evaluator]
    Exec -.->|monitored code| Observing[Observing evaluator]
    Normal <--> Observing
    Normal --> JIT[Baseline and tracing JIT]
```

## Entry and the executing copy

`co_code` and `.pyc` files hold stack bytecode with pinned upstream opcode
numbers. The first call of a code object calls `_PyCode_GetExec`
(`Python/ir.c`). It lowers the bytecode (`_PyIR_LowerCode`, through
`regcfg.c`, `regcfg_passes.c` and `ir_assemble.c`) to eight-byte IR words.
The code object keeps them unchanged. `_PyCodeExec` is one allocation: the
copy that specialization and instrumentation rewrite, the constant image and
the feedback entries. A frame holds pointers into it and owns the code.
Handler ids are dense and independent of the stack opcodes.

IR registers are slots of the frame's `PyValue` array: locals, cells, free
variables, constants, a discard slot and temporaries. They are memory homes,
not machine registers. There is no stack pointer. Word indices are the offsets
that `f_lasti`, the line table and the exception table count.

## Handlers

The `.rop` files in `Python/register_ops` declare each family and its arms in
a typed definition language. `Tools/cases_generator` checks them and writes
`generated_rop_cases.c.h`, the dispatch tables, the metadata headers, the
stencil declarations and the tracing JIT's templates and trace ops.
`make regen-cases` runs it. Every operand has a name and a type, and each arm
declares its exits (`next`, `miss`, `raise`), effects and ownership; the
generator verifies these and does not infer them.

A handler, label and routine is a function of one type taking the thread
state, the frame, the next word and the current word. Dispatch is a
guaranteed tail call through the compilation's table. `configure` requires
GCC 15 or clang; no switch or computed-goto evaluator exists. Clang passes the
four arguments in r12-r15 (`preserve_none`); GCC uses
`no_callee_saved_registers`.

| File | Holds |
| --- | --- |
| `Python/ceval_evaluator.h` | the evaluator template: dispatch tables, frame start, throw and close routines |
| `Python/ceval_tail.h`, `ceval_macros.h`, `ceval_labels.h`, `ceval_routines.h` | the tail-call binding, the macros arms leave through, labels and VM routines |
| `Python/ceval_normal.c`, `ceval_observing.c` | the template compiled twice, without and with monitoring |
| `Python/ceval.c` | the driver `ir_evaluate`, `_PyEval_ProcessError`, `_PyEval_SwitchLoop` |
| `Python/ceval_call.h`, `ceval_call.c` | the call protocol: binding, frame push and retire, native calls, generator creation |
| `Python/ceval_leaves.h`, `ceval_leaves.c` | C bodies of the leaf rows that arms call |
| `Python/ceval_steps.c`, `ceval_generator.h` | out-of-line steps and the completion arms of `gen_return` |
| `Python/specialize.c` | the `specialize_*` functions that install specialized handlers |
| `Python/gc_verify.c` | the reachability verifier ([lifetimes](lifetimes-and-language-semantics.md)) |

Only the driver `ir_evaluate` saves its caller's registers, once per
activation. A tail call leaves the C stack flat.

The reference evaluator (`Tools/cases_generator/rop_eval.py`, with
`rop_eval_table.py`) runs the same arms in Python against the build, through
`Modules/_testinternalcapi/rop_eval.c`. `rop_differential.py` compares it with
the compiled arms on generated operands (`Lib/test/test_rop_eval.py`).

## Specialization and feedback

Instructions that specialize, and every conditional branch, own a feedback
entry (`pycore_feedback.h`). An entry has a header with a backoff counter, the
kind and the state: cold, one observation, polymorphic with up to four rows,
or megamorphic. A word names its entry by a field. The generic arm of a family
advances the counter and calls a `specialize_*` function, which records what
it saw and installs a specialized handler in the executing copy. A specialized
arm re-checks its guards (type version, shape, dictionary or globals version)
and leaves through `miss` to the generic arm. A `.pyc` never holds an entry.

Attribute feedback stores `_PyAttrRecipe` rows (`pycore_attr_recipe.h`): the
guards of one lookup path and its payload, read together. A recipe stores
cached values as `_PyValueGuarded`, not as a borrow or an owner. A hit
checks the receiver's type version and layout, makes a transient borrow, and
acquires an owned result before it retires the receiver, because retirement
can run Python. Shared-key insertion invalidates the owning type; replacing a
dictionary invalidates inline values; type and MRO changes invalidate class
values. Descriptor precedence and custom attribute hooks stay in the
specializer's classification. A guard that fails keeps the generic path.
Globals use `_PyGlobalRecipe` the same way.

## Frames, calls and generators

A frame owns its homes; a value is released when its owner is overwritten,
consumed or retired. A call word that finds a Python function binds the
arguments into a new frame in the thread's chunk and dispatches the callee in
the same C activation. `return_pc` and `return_slot` name where the result
goes. An entry frame ends the activation. Details, including known-call plans,
generators and delegation, are in
[call and frame lifetimes](call-and-frame-lifetimes.md).

## Errors

A handler that raises leaves for the `process_error` routine, which calls
`_PyEval_ProcessError` (`Python/ceval.c`) with the origin word and an emitted
checkpoint. The function adds a traceback entry, reports the raise to
monitoring and finds the handler in the exception table. A handler's entry
clears the scratch slots above it, stores the `lasti` index if asked, installs
the exception in its slot and reports the handled event. With no handler it
clears the frame's scratch, reports the unwind and retires the frame. It loops
over the unwound Python frames and returns handled or exit; native recursion
does not grow with the Python depth. Finalizers drain at its entry and after
each clear. A source observer that fails hands its resolved recovery to the
evaluator activation, and the unwinder consumes it once for the matching
frame.

## Observation

Monitored code runs in a second compilation of the evaluator
(`ceval_observing.c`) over its own dispatch table. Before each word it checks
what monitoring observes there. A frame moves between the evaluators at the
switch word (`IR_H_SWITCH`). The normal path pays no test for monitoring. See
the [observer contract](handler-and-observer-contract.md) and
[debugger transfers](debugger-frame-transfers.md).

## Known gaps

- The interpreter supports Linux x86-64 with the GIL. Free-threaded and
  32-bit builds do not compile.
- Cleanup words that release a value without another effect remain in the
  lowering; removing each needs an owner destination and a cleanup protocol.
- The interpreter's timing outliers are code placement and are deferred.
- Observation of a frame in an unsupported state (a transfer the debugger
  plans cannot prove) is refused, not approximated.
