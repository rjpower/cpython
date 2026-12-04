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
| `PYTHON_JIT_CODE_BUDGET=N` | the bytes of copies after which `on` raises the warm-up (0: no budget) |
| `PYTHON_JIT_WARMUP_OVER=N` | the warm-up events once the code budget is spent |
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

### When a code object compiles

Under `on`, a code object compiles when it has run `_PyJIT_WARMUP` warm-up
events: frame entries and backward jumps. A compiled word repays its copy by
running again and again, and the pass over the code (an entry or a backedge)
is what each event counts, whatever the code's size. Compiling fewer, hotter
codes keeps the units' footprint in the instruction cache and the iTLB small,
which the evaluator's shared arms do not need; on application code the
copies' cost is fetch stalls, not instructions.

The default is 1024 events. On the held-out pure-Python benchmarks, 32 events
compiled 6 to 33 MB of copies per benchmark and 1024 compiles 0.6 to 10 MB,
while the code that compiles still runs 93 to 99.9% of the events (77 to 83%
on the flattest profiles, argparse and sqlalchemy). The kernels compile 1.9 MB
at 32 events, nearly all of it start-up code, and 0.1 MB at 1024.

Once the copies of the process pass `_PyJIT_CODE_BUDGET` bytes
(`jit_hot_bytes` plus `jit_cold_bytes`, 2 MB: the reach of the L2 TLB with
4 KB pages), the warm-up becomes `_PyJIT_WARMUP_OVER` (16384 events): only
very hot code compiles after that. The compile that crosses the budget
changes `interp->ceval.jit_warmup` once, so the event path is unchanged. The
three constants are in `Include/internal/pycore_jit.h`.
`always` compiles at the first event and has no budget.

The trace manager counts backedges in the copies, so a loop is recorded
`_PyTRACE_T_LOOP` backedges after its code compiles: a higher warm-up delays
tracing by that many passes of a loop in a code that is entered once.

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
   `trace_expand.c`, `trace_expand_calls.c`, `trace_expand_spans.c`,
   `trace_state.c`, `trace_vframe.c`, `trace_carry.c`, `trace_eval.c`).
   It expands each word's template (`Python/generated_trace_templates.h`,
   written from the arm's `.rop` body) into trace IR instructions, running
   the emitter's rules as it goes.
   - `trace_loop.c` walks the log: entry, header, phis, backedge, peeling,
     side traces, `_PyTrace_CompileLog` and the dumps.
   - `trace_reduce.c` decides which template a word expands and whether a
     call is inlined, bound or residual. An arm that enters a frame
     declares `inlines` in its `.rop` row; the generator checks that it has
     a traceable template.
   - `trace_expand.c` expands a template into guards, operands, case edges
     and call completions; `trace_expand_calls.c` handles calls,
     continuations and row/feedback expansion; `trace_expand_spans.c`
     expands spans and call-operand takes.
   - `trace_state.c` holds the frame model: logical frames, homes, dirty
     sets, snapshots and flushes, and the push, entry and retirement of
     inlined frames, including completing calls (`py.Call.Init` /
     `py.Call.InitReturned` returning through `IR_COMPLETE_HEAD`).
   - `trace_vframe.c` keeps exact-call inlined frames virtual until an
     escape, folding `virtual(...)` derivations from `lib/layouts.rop` and
     emitting `frame.Materialize` only when an operation or exit requires a
     real frame in memory.
   - `trace_carry.c` finds what one iteration does to the root frame's
     homes, whether it flushes, and its length.
   - `trace_eval.c` runs the same templates on concrete values, for
     continuation exits and differential tests.

   In the Stage 2 call and frame layout, pushed Python frames enter their
   `py.Start` word (`py.Start.Frame` / `py.Start.Resume`), which writes the
   rest of the header (`frame.InitImage`) and checks the recursion limit;
   plain returns retire fixed locals and constant slots in the arm via
   `own.RetireFixed`; class calls with `__init__` (`py.Call.Init`) complete
   through `py.Call.InitReturned` (`IR_COMPLETE_HEAD`) rather than a shim
   frame; and inlined exact calls remain virtual until an escape.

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
   `trace_x64.c`, `trace_x64_emit.h`, `trace_x64_lower.c`). The
   target-neutral driver and the register allocator (a linear scan over SSA
   order), the C call classifier, and the x86-64 target: `trace_x64_emit.h`
   holds the register/condition constants and byte encoder, `trace_x64.c`
   holds the register file, ABI tables, moves, prologue, exit stubs and
   patching, and `trace_x64_lower.c` holds instruction selection for the
   `MACHINE` ops. A `machine` row declares how any target treats an op, and
   a `lower x64` row names the family function that encodes it
   (`lib/machine.rop`, `lib/x64.rop`, or the op's module file). The
   generator writes `_PyTrace_Machine` and `_PyTraceTarget_Rows` from them.
   Code goes to the JIT's code memory.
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
