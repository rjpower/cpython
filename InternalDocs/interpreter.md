# The bytecode interpreter

This document describes the workings of the interpreter, the part of Python
that executes compiled code. The interpreter runs a register IR, which the
first call of a code object lowers from its stack bytecode. The stack
bytecode is what the compiler emits and what `co_code` and `.pyc` files
hold. The IR is an implementation detail; it never reaches a `.pyc` file.

The canonical design is `pyjit/design/interpreter.md` and
`pyjit/design/register-ir.md` on branch `weaver/python-jit` of
<https://github.com/rjpower/cpython>. This page describes the code.

## Entry

The [Python Compiler](compiler.md) produces a [`CodeObject`](code_objects.md)
that holds the stack bytecode and the static data that executing it needs: the
consts, names, [exception table](exception_handling.md#format-of-the-exception-table)
and so on.

[`PyEval_EvalCode()`](https://docs.python.org/3/c-api/veryhigh.html#c.PyEval_EvalCode)
builds a [`Frame`](frames.md) and calls `_PyEval_EvalFrame()`. Unless a
[PEP 523](https://peps.python.org/pep-0523/) hook is set in
`interp->eval_frame`, this calls `_PyEval_EvalFrameDefault()`, which calls
`_PyEval_EvalFrameLoop()` in [Python/ceval.c](../Python/ceval.c). The loop
makes an activation record and an [entry frame](frames.md#entry-frames), and
calls the driver, `ir_evaluate()`, which starts the evaluator at the frame's
`instr_ptr`. A nonzero `throwflag` makes the evaluator raise the current
exception first; `gen.throw()` uses it.

The evaluator also receives the thread state, `tstate`, which holds the
exception state and the recursion depth, and links to the per-interpreter
and per-runtime state.

## Instruction words

An IR instruction is one 64-bit word, `_PyIRWord`:

```
 63      52 51      40 39      28 27      16 15       0
+----------+----------+----------+----------+----------+
|    D     |    C     |    B     |    A     |  handler |
+----------+----------+----------+----------+----------+
```

The low 16 bits hold the handler id (9 bits) and per-site flags. A, B, C and
D are 12-bit fields; C and D together form a 24-bit field. A field is a
frame slot, a feedback entry, or an immediate, as the handler's format in
[`pycore_ir.h`](../Include/internal/pycore_ir.h) says. Jumps hold an
absolute word index or a signed distance in words. The line table and the
exception table also count words.

The handler ids are dense and independent of the stack opcodes. The
generated tables in
[`pycore_ir_metadata.h`](../Include/internal/pycore_ir_metadata.h) give the
format of each handler.

## Lowering and the executing copy

The first call of a code object calls `_PyCode_GetExec()` in
[Python/ir.c](../Python/ir.c). It lowers the stack bytecode to the IR
(`_PyIR_LowerCode()`): the flowgraph's blocks of stack instructions become
register operations over virtual registers, the passes run, and slots are
assigned (see [the compiler](compiler.md#the-register-cfg)). The code object
keeps the result, a `_PyCodeIR`, unchanged for its lifetime. It then makes the
executing copy, `_PyCodeExec`: the words, the constant image and the feedback
entries in one allocation. Specialization and instrumentation rewrite the
executing copy, never the code object's words.

`dis` shows the stack bytecode. With `show_caches` or `adaptive` it also reads
the feedback entries of the executing copy.

## Feedback entries

Instructions that specialize, and every conditional branch, own a feedback
entry in the executing copy. Entry 0 is a header shared by the sites without
an entry of their own; it never specializes. A word names its entry by a
field, and a frame finds the entries at fixed negative offsets from
`frame->ir_words`. [`pycore_feedback.h`](../Include/internal/pycore_feedback.h)
defines the entry kinds and their fields. Each entry begins with a header
that holds a backoff counter, the kind and the state (cold, one observation,
polymorphic with up to four, or megamorphic). Entries are not part of the
instruction stream, and a `.pyc` file never holds one.

## The frame

Locals, cells, free variables, constants, the discard slot and temporaries
are slots of one array of [values](values.md) in the frame. A word names its
inputs and its output as slot numbers; a window-style word names the first
slot of a range of inputs. The register CFG assigns the temporaries. A slot
holds a value or NULL; there is no stack pointer.

## Dispatch

The interpreter is a set of tail-calling functions
([Python/ceval_tail.h](../Python/ceval_tail.h)). The evaluator in
[Python/ceval_evaluator.h](../Python/ceval_evaluator.h) is a template. Every
handler, label and routine is a function of one type that takes the thread
state, the frame, the next word and the current word. Dispatch is a
guaranteed tail call (`musttail`) of the function that the dispatch table
gives for the next word's handler id, so no dispatch grows the C stack.
`configure` requires a compiler with `musttail`: GCC 15 or clang. There is no
switch or computed-goto evaluator.

The handler bodies are generated. The `.rop` files in
[Python/register_ops](../Python/register_ops) declare each family and its
arms in a typed definition language.
[Tools/cases_generator](../Tools/cases_generator/README.md) checks them and
writes [`generated_rop_cases.c.h`](../Python/generated_rop_cases.c.h), the
dispatch tables, the metadata headers and the templates of the tracing JIT.

| File | Holds |
|---|---|
| `Python/ceval_evaluator.h` | the template: the dispatch tables and the frame start, throw and close routines |
| `Python/ceval_normal.c`, `Python/ceval_observing.c` | the template compiled twice, without and with monitoring |
| `Python/ceval.c` | the driver `ir_evaluate()`, `_PyEval_ProcessError()` and the switch to the other evaluator |
| `Python/ceval_call.h`, `Python/ceval_call.c` | the call protocol: binding, frame push and retirement, native calls, generator creation |
| `Python/ceval_leaves.h`, `Python/ceval_leaves.c` | the C bodies of leaf operations that arms call |
| `Python/ceval_steps.c` | out-of-line steps and the completion arms of `gen_return` |

## Observation

Monitoring (`sys.monitoring`, tracing, profiling) runs in a second
compilation of the evaluator, `Python/ceval_observing.c`, over its own
dispatch table. A code object that tools observe runs there; the normal
evaluator pays nothing for monitoring. A frame moves between the two at the
switch word (`IR_H_SWITCH`, `_PyEval_SwitchLoop()`), and `frame->return_pc`
keeps the real word. The executing copy has an `observe` array that tells the
observing evaluator which words fire which events; monitoring writes it and
never rewrites a word.

## Jumps

A jump word holds the absolute index of its target word. `FOR_ITER`, `SEND`
and the conditional branches hold the signed distance in words from the next
word. The assembler relaxes a loop whose exit is too far for the distance
field.

## Error handling

When a handler raises an exception, it leaves for the routine
`process_error`, which calls `_PyEval_ProcessError()` in
[Python/ceval.c](../Python/ceval.c). The exception is then handled as
described in the [exception handling documentation](exception_handling.md#handling-exceptions).

## Python-to-Python calls

A call word that finds a Python function pushes a new frame, binds the
arguments into its slots and dispatches the callee's first word, in the same
C activation. The caller's `return_pc` and `return_slot` say where the
callee's result goes. A return pops the frame and dispatches the caller's
`return_pc`. The C stack does not grow with Python call depth.

The entry frame ends an activation. A return to it takes the value out and
returns from `_PyEval_EvalFrameLoop()` to its C caller. An unhandled
exception does the same with NULL.

## The call stack

Frames are not objects. A lean `_PyInterpreterFrame` is allocated in a
per-thread stack (see `_PyThreadState_PushFrame` in
[Python/pystate.c](../Python/pystate.c)), which improves memory locality and
reduces overhead. If the current chunk has enough space
(`_PyThreadState_HasStackSpace`), `_PyFrame_PushUnchecked` can be used.

Sometimes an actual `PyFrameObject` is needed, such as when Python code calls
`sys._getframe()` or an extension module calls
[`PyEval_GetFrame()`](https://docs.python.org/3/c-api/reflection.html#c.PyEval_GetFrame).
In this case we allocate a proper `PyFrameObject` and initialize it from the
`_PyInterpreterFrame`.

Generators do not follow the push/pop model. This includes async functions,
which use the same mechanism. A generator object has space for a
`_PyInterpreterFrame` and its slots. A call of a generator function creates
the generator object, and its frame holds the bound arguments. When the
generator is resumed, the interpreter links its frame to the caller's and
dispatches its `instr_ptr`. See also the [generators](generators.md) section.

## Introducing a new instruction

A new handler for the register IR needs these changes:

1. Declare the family and its arms in a `.rop` file under
   [Python/register_ops](../Python/register_ops). Reuse the externs, macros
   and facts in `Python/register_ops/lib`.
2. If the compiler emits a new stack op, add its row to
   [`stack_ops.py`](../Tools/cases_generator/stack_ops.py) and its lowering to
   the translator in [Python/regcfg.c](../Python/regcfg.c). Document it in
   [`Doc/library/dis.rst`](../Doc/library/dis.rst). Update
   [`Python/codegen.c`](../Python/codegen.c) and
   [`Python/flowgraph.c`](../Python/flowgraph.c) to emit and optimize it, and
   [`Lib/dis.py`](../Lib/dis.py) if it reads its argument specially.
3. Run `make regen-cases`. It writes the handler ids, the opcode ids
   ([`Include/opcode_ids.h`](../Include/opcode_ids.h)), the metadata headers
   and [`Python/generated_rop_cases.c.h`](../Python/generated_rop_cases.c.h).
4. If the stack bytecode changes, bump `MAGIC_NUMBER` in
   [`Lib/importlib/_bootstrap_external.py`](../Lib/importlib/_bootstrap_external.py)
   and run `make regen-importlib` once the new stack op exists. A change that
   touches only the IR does not change `.pyc` files and needs no bump.

While you debug, stale `.pyc` files can hide a change in the stack bytecode.
`find . -name '*.py[co]' -exec rm -f '{}' +` removes them.

## Specialization

Specialization, introduced in [PEP 659](https://peps.python.org/pep-0659/),
speeds up execution by rewriting a word's handler based on runtime
information. A generic handler replaces itself with a faster one that fits
the case the program meets. The generic arm of a specializable family
advances the counter in its [feedback entry](#feedback-entries). When the
counter triggers, it calls a `specialize_*` function in
[`Python/specialize.c`](../Python/specialize.c), which records what it saw in
the entry and installs the specialized handler in the word.

A specialized arm checks that its assumptions still hold, using fields of the
entry such as a type or dictionary version. When a check fails, the arm exits
through `miss`: the word runs again from the family's generic arm, which
advances the counter. After enough misses the site specializes again to the
newest observation. A site that changes type keeps up to four observations,
then becomes megamorphic.

## Families of instructions

A *family* is a generic arm together with the specialized arms that can
replace it, declared in a `.rop` file as `family py.Name(operands...)` with its
exits (`next`, `miss`, `raise` and so on) and `generic(...)`. A family has
these properties:

* It corresponds to one instruction in the code the lowering emits.
* Its generic arm advances the feedback counter and, at regular intervals,
  tries to specialize. If it does not specialize, it runs the base
  implementation.
* It has at least one specialized arm for a particular value or set of values
  at runtime.
* All members use the family's feedback entry type, `Fb<Kind>`, and may read
  any of its fields.

The `GlobalRead` family in
[`Python/register_ops/names.rop`](../Python/register_ops/names.rop) is a
simple example. Its generic arm looks the name up in the frame's globals and
then its builtins. It has two specialized arms: `GlobalRead.Module`, which
reads a slot of the module dictionary, keyed on the globals version, and
`GlobalRead.Builtin`, which reads a builtin slot, keyed on both versions.

## Performance analysis

The benefit of a specialization is `Tbase/Tadaptive`, where `Tbase` is the
mean time of the base instruction and `Tadaptive` is the mean time of the
specialized and adaptive forms:

`Tadaptive = (sum(Ti*Ni) + Tmiss*Nmiss)/(sum(Ni)+Nmiss)`

`Ti` is the time of the `i`th arm in the family and `Ni` its execution count.
`Tmiss` is the time to process a miss, including the generic arm.

The ideal case has rare misses and specialized arms much faster than the
base. `GlobalRead` is near ideal: `Nmiss/sum(Ni)` is about zero, so
`Tadaptive` is about `sum(Ti*Ni)`.

## Design considerations

Instructions such as `GetAttr` and `Call` are not ideal. To keep `Tadaptive`
low, keep `Ti` low for every specialized arm and `Nmiss` low. Low `Nmiss` means
specializations for nearly all the values the base instruction sees. Low `Ti`
means few branches and few dependent memory accesses. The two goals can
conflict, which calls for judgement and experiment.

Keep the feedback entry small, to reduce pressure on the CPU's data cache.

### Gathering data

Before you choose how to specialize an instruction, gather data on how the
base instruction is used. The easiest place to instrument is the
specialization function. A `--enable-pystats` build counts specialization
successes and failures by family.

### Choice of specializations

The quality of the specializing interpreter depends on the quality of the
specializations and on the low overhead of specializing. Specialized arms
must be fast. Tailor each to a set of values for which membership is cheap to
test and sufficient to run the operation fast. For example,
`GlobalRead.Module` is specialized for globals dictionaries whose keys have
the expected version. The test is one comparison of versions and the
operation is one indexed load.

### Implementation of specialized arms

Write a specialized arm in two parts: guards that exit through `miss`
(`cf.Check`, or an `absent miss` branch on a feedback read), and the
operation, which should have no branches and few dependent loads. The parts
may overlap when the data for a guard serves the operation. If the operation
branches, consider a further specialization that removes the branch.

### Maintaining stats

In builds with `Py_STATS`, `FAMILY_STAT_INC()` and `SPECIALIZATION_FAIL()` in
`specialize.c` count each specialization attempt by family and failure cause.

## Additional resources

* Brandt Bucher's talk about the specializing interpreter at PyCon US 2023.
  [Slides](https://github.com/brandtbucher/brandtbucher/blob/master/2023/04/21/inside_cpython_311s_new_specializing_adaptive_interpreter.pdf)
  [Video](https://www.youtube.com/watch?v=PGZPSWZSkJI&t=1470s)
