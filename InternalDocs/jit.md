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
3. **Log compiler** (`Python/trace_compile.c`, `Python/trace_eval.c`). It
   expands each word's template (`Python/generated_trace_templates.h`,
   written from the arm's `.rop` body) into trace IR instructions, running
   the emitter's rules as it goes. `trace_eval.c` runs the same templates
   on concrete values, for continuation exits and differential tests.
4. **Trace IR and passes** (`Python/trace_ir.c`, `trace_fold.c`,
   `trace_mem.c`, `trace_rc.c`, `trace_dce.c`, `trace_nan.c`,
   `trace_share.c`, `trace_verify.c`, and the framework in `trace_pass.c`,
   `trace_rewrite.c`, `trace_analysis.c`, `trace_facts.c`). See
   [trace_passes.md](trace_passes.md).
5. **Backend** (`Python/trace_backend.c`, `trace_alloc.c`, `trace_abi.c`,
   `trace_x64.c`). The target-neutral driver and the register allocator
   (a linear scan over SSA order), the C call classifier, and the x86-64
   encoder, instruction selection and exit stubs. Code goes to the JIT's code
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
