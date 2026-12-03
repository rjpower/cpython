# The JIT compilers

The runtime has two JIT compilers on x86-64. Both run the interpreter's own
arms as machine code. The design is `pyjit/design/jit.md` on branch
`weaver/python-jit` of <https://github.com/rjpower/cpython>. This page maps
the design to the code. The trace compiler's passes have their own guide,
[trace_passes.md](trace_passes.md).

## Controls

| Setting | Values |
|---|---|
| `-X jit=` or `PYTHON_JIT` | `off`, `on` (compile after a warm-up count), `always` |
| `PYTHON_JIT_WARMUP=N` | the warm-up events before `on` compiles a code object |
| `-X trace=` or `PYTHON_TRACE` | `off`, `on`, `always`, `exits`, `deopt` |
| `-X trace_dump[=passes\|full]` | write each compiled trace to stderr |
| `-X trace_log` | write the recorder's logs |

`always` and the `PYTHON_TRACE` test modes exist for tests. Performance work
uses `on`.

## The baseline JIT

A unit is the machine code of one executing copy of a code object. It is a
copy of each word's stencil, in word order, with the holes patched. A stencil
is the interpreter's arm compiled once more, with the word's fields and the
arm's exits as holes.

| File | Holds |
|---|---|
| `Python/jit.c` | units, warm-up, publication and frame switches (`pycore_jit.h`) |
| `Python/jit_stencils.c` | the unit that is compiled to stencils, never linked |
| `Tools/jit/stencils.py` | reads that object and writes the table of stencils into the build tree |
| `Python/jit_support.c` | the stencil image, its PLT and the patching of holes (shared with traces) |
| `Python/jit_memory.c` | code memory |
| `Python/jit_unwind.c` | DWARF unwind information for generated code |
| `Python/perf_jit_trampoline.c` | perf jitdump support |

## The tracing JIT

A trace is one iteration of a hot loop, compiled with its guards. A guard
that fails leaves through an exit that rebuilds the interpreter state.

1. **Manager** (`Python/trace_manager.c`, `pycore_trace.h`). Counts loop
   backedges, applies thresholds and penalties, and links, unlinks and
   reclaims traces and the side traces that grow from their exits.
2. **Recorder** (`Python/trace_record.c`). Recording is a mode of the
   [observing evaluator](interpreter.md#observation). It writes a path log,
   one entry per word that one iteration ran, with the arm, the case taken
   and the facts that the arm's guards tested.
3. **Log compiler** (`Python/trace_loop.c`, `trace_reduce.c`,
   `trace_expand.c`, `trace_state.c`, `trace_carry.c`, `trace_eval.c`).
   It expands each word's template (`Python/generated_trace_templates.h`,
   written from the arm's `.rop` body) into trace IR instructions, running
   the emitter's rules as it goes.
   - `trace_loop.c` walks the log: entry, header, phis, backedge, peeling,
     side traces, `_PyTrace_CompileLog` and the dumps.
   - `trace_reduce.c` decides which template a word expands and whether a
     call is inlined, bound or residual. An arm that enters a frame
     declares `inlines` in its `.rop` row; the generator checks that it has
     a traceable template.
   - `trace_expand.c` expands a template into guards, operands, spans,
     calls, continuations and case edges.
   - `trace_state.c` holds the frame model: logical frames, homes, dirty
     sets, snapshots and flushes, and the push, entry and retirement of
     inlined frames, including the `__init__` shim.
   - `trace_carry.c` finds what one iteration does to the root frame's
     homes, whether it flushes, and its length.
   - `trace_eval.c` runs the same templates on concrete values, for
     continuation exits and differential tests.

   A call to a builtin function or method that has a `bind` or
   `bind method` body in a `.rop` file (`Modules/mathmodule.rop`,
   `Objects/listobject.rop`) expands that body in place. The registry is
   keyed by the method definition and the arity.
4. **Trace IR and passes** (`Python/trace_ir.c`, `trace_fold.c`,
   `trace_mem.c`, `trace_rc.c`, `trace_dce.c`, `trace_nan.c`,
   `trace_share.c`, `trace_sink.c`, `trace_verify.c`, and the framework in `trace_pass.c`,
   `trace_rewrite.c`, `trace_analysis.c`, `trace_facts.c`). See
   [trace_passes.md](trace_passes.md).
5. **Backend** (`Python/trace_backend.c`, `trace_alloc.c`, `trace_abi.c`,
   `trace_x64.c`). The target-neutral driver and the register allocator
   (a linear scan over SSA order), the C call classifier, and the x86-64
   encoder, instruction selection and exit stubs. A `machine` row declares
   how any target treats an op, and a `lower x64` row names the family
   function that encodes it (`lib/machine.rop`, `lib/x64.rop`, or the op's
   module file). The generator writes `_PyTrace_Machine` and
   `_PyTraceTarget_Rows` from them. Code goes to the JIT's code
   memory.
6. **Exits** (`Python/trace_exit.c`). An exit's handler saves the trace's
   registers and calls `_PyTrace_Exit()`, which turns the exit's snapshot
   into the state of the word that execution resumes at.

One `_PyTraceZone` (`Python/trace_zone.c`) holds all memory of one
compilation and frees it at once.

## Tests

`Lib/test/test_trace_*.py` cover each stage: `test_trace_record`,
`test_trace_compile`, `test_trace_opt`, `test_trace_passes`,
`test_trace_backend`, `test_trace_manager` and others. The modules that run
traces take `PYTHON_JIT=always` and the `PYTHON_TRACE` modes.
`Lib/test/test_rop_generator.py` checks the generators that write the
templates and the trace op table.
