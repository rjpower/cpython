# Register interpreter

The interpreter executes 8-byte register IR words from a code object's
executing copy (`_PyCodeExec`). Generated handlers dispatch to one another by
guaranteed tail call. The runtime tree's `InternalDocs/interpreter.md` owns
the implementation walkthrough; this page states the contract and file map.
[Status](../STATUS.md) holds measurements.

Related: [register IR](register-ir.md), [calls, frames and
lifetimes](call-and-frame-lifetimes.md),
[observer contract](handler-and-observer-contract.md),
[debugger transfers](debugger-frame-transfers.md),
[lifetimes](lifetimes-and-language-semantics.md), [PyValue](pyvalue.md), and
[JIT](jit.md).

```mermaid
flowchart LR
    Source["Python source"] --> Stack["Stack bytecode (co_code, .pyc)"]
    Stack -->|"first call: _PyCode_GetExec"| IR["Register IR words, code-owned"]
    IR --> Exec["Executing copy and feedback (_PyCodeExec)"]
    Exec --> Normal["Normal evaluator (ceval_normal.c)"]
    Exec -.->|"monitored or recording"| Observing["Observing evaluator (ceval_observing.c)"]
    Normal <--> Observing
    Normal --> JIT["Method and tracing JIT"]
```

## Entry and executing copy

`co_code` and `.pyc` files keep upstream stack bytecode with pinned opcode
numbers. The first call of a code object invokes `_PyCode_GetExec`
(`Python/ir.c`), which lowers the bytecode through the register CFG pipeline
(`Python/regcfg/regcfg.c`, `Python/regcfg/translate.c`, `Python/regcfg/rules.c`,
`Python/regcfg/passes.c`, `Python/regcfg/compact.c`, `Python/regcfg/verify.c`)
and `Python/ir_assemble.c` into immutable
8-byte IR words. `_PyCodeExec` is one allocation holding the mutable word copy
rewritten by specialization and instrumentation, the constant image, and the
feedback pool. A frame points into it and owns the code object; handler IDs are
dense and independent of stack opcodes.

IR registers are slots of `_PyInterpreterFrame.slots`: locals, cells, free
variables, hidden scalar constant homes, and compiler temporaries. They are
memory homes, not machine registers, with no stack pointer. Word indices are
the coordinates used by `f_lasti`, line tables, and exception tables.

## Handlers and file map

The `.rop` files in `Python/register_ops/`, `Python/bltinmodule.rop`,
`Modules/mathmodule.rop`, and `Objects/listobject.rop` declare every family,
arm, macro, and extern. `Tools/cases_generator` (`make regen-cases`) checks
them and emits `generated_rop_cases.c.h`, dispatch tables, metadata headers,
and the JIT's op table and templates (`Python/jit/generated/generated_jit_ops.c.h`,
`Python/jit/generated/generated_jit_templates.h`). Every arm declares its exits (`next`, `miss`,
`raise`), effects, and ownership; the generator verifies them explicitly.

Every handler, label, and routine shares one tail-call signature
`(tstate, frame, next_instr, word)` (`Py_IR_TAIL_CC` in `Python/ceval_tail.h`).
Only the driver `ir_evaluate` saves caller registers, keeping the C stack flat.
Clang uses `preserve_none` (r12-r15); GCC 15 uses `no_callee_saved_registers`;
no switch or computed-goto evaluator exists.

| File (`Python/`) | Holds |
| --- | --- |
| `ceval_evaluator.h` | evaluator template: dispatch tables, frame start, throw/close routines, JIT exits |
| `ceval_tail.h`, `ceval_macros.h`, `ceval_labels.h`, `ceval_routines.h` | tail-call binding, handler exit macros, labels, and VM routines |
| `ceval_normal.c`, `ceval_observing.c` | template compiled twice: unmonitored and monitored/recording |
| `ceval.c`, `ceval_gil.c` | `ir_evaluate` driver, `_PyEval_ProcessError`, `_PyEval_SwitchLoop`, GIL/eval breaker |
| `ceval_call.h`, `ceval_call.c` | call protocol: binding plans, frame push/retire, native calls, generators |
| `ceval_leaves.h`, `ceval_steps.c`, `ceval_generator.h` | evaluator-only leaf helpers (shared leaves in `pycore_rop_leaves.h`), out-of-line steps, `gen_return` |
| `specialize.c`, `specialize_attr.c`, `specialize_call.c` | adaptive specializers and feedback/recipe updates |
| `gc_verify.c` | reachability and ownership verifier ([lifetimes](lifetimes-and-language-semantics.md)) |

The reference evaluator (`Tools/cases_generator/rop_eval.py`,
`Modules/_testinternalcapi/rop_eval.c`) runs the same `.rop` graphs in Python
for differential testing against the compiled arms (`Lib/test/test_rop_eval.py`).

## Specialization, frames, errors, and observation

- **Feedback and recipes.** Specializing words and conditional branches own a
  feedback entry (`pycore_feedback.h`) progressing `FB_COLD` → `FB_MONO` →
  `FB_POLY` (2-4 rows in `_PyFbPoly`) → `FB_MEGA`. Attribute sites cache
  `_PyAttrRecipe` rows (`pycore_attr_recipe.h`) with guarded values
  (`_PyValueGuarded`) checked against receiver type version and layout/shape
  (with an interpreter-wide 4-way L1 type cache in `pycore_typecache.h`).
  Globals use `_PyGlobalRecipe` the same way. A guard miss transfers to the
  family's generic arm; `.pyc` files never serialize feedback.
- **Calls and frames.** Exact Python calls push a callee frame onto the
  thread's frame chunk and tail-dispatch in the same C activation using
  `return_pc` and `return_slot` ([call and frame
  lifetimes](call-and-frame-lifetimes.md)).
- **Errors.** A raising arm jumps to `process_error` → `_PyEval_ProcessError`
  (`Python/ceval.c`), which records tracebacks, notifies monitoring, unwinds
  frames iteratively (zero C stack growth per unwound Python frame), drains
  finalizers at entry and after each clear, and resumes a handler or exits.
- **Observation.** Monitored or trace-recording code runs in `ceval_observing.c`,
  entering/leaving through `IR_H_SWITCH` (`_PyEval_SwitchLoop`) so normal
  execution pays zero monitoring checks ([observer
  contract](handler-and-observer-contract.md),
  [debugger transfers](debugger-frame-transfers.md)).

## Known gaps

- Linux x86-64 GIL builds only (`Py_GIL_DISABLED` and 32-bit do not compile).
- Standalone cleanup words that only release a home remain in IR lowering.
- Debugger transfers that cannot be proven safe by the transfer planner are
  refused rather than approximated.
