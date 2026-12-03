# JIT design

This page describes the JIT: a tail-calling interpreter, a baseline method
JIT built from copies of the interpreter's own arms, and a tracing JIT that
compiles hot loops to x86-64. Each part states its contract, how it is
built, and its known gaps. The operation language and the IR are in
[register-ir.md](register-ir.md); the extern form, the call backend and the
register manager are in [externs-and-call-backend.md](externs-and-call-backend.md).
Paths are relative to the runtime tree.

## Overview

- **One statement of semantics.** Register families in `.rop` define every
  operation. The generator prints the interpreter's arms, the baseline's
  stencils, the tracing JIT's templates and a reference evaluator.
- **Four tiers share one frame layout**: a tail-calling interpreter, an
  observing evaluator for monitored code and trace recording, a baseline JIT
  (copy-and-patch stencils of the arms) and a tracing JIT. Every word
  boundary is an interpreter state, so any tier can hand a frame to any
  other at a word.
- **The tracing JIT records a loop as a path log** in the observing
  evaluator, then compiles it from the `py` words' templates, per-word
  feedback and the log to x86-64 through SSA over field operations. Exits
  restore every frame's slots from snapshots. Calls from five call arms are
  inlined with real frames; other calls into Python end a recording in the
  default mode.
- **Reentry is rare and explicit.** Python never runs inside a release:
  finalizers and weakref callbacks go to a per-thread queue that drains at
  defined points. A write to a waiting frame's locals parks the old owner.
  Only a call into Python is reentry. See [call and frame
  lifetimes](call-and-frame-lifetimes.md). Allocation only schedules a
  collection, which runs at polls, so allocation is not reentry.
- **Allocation failure is implicit.** Every allocation carries a cold
  failure edge; no trace exit allocates. Computed NaNs are two immortal
  floats.

State at `pyjit/golden` (`412063ffe16`, tag `pyjit-golden-20261202-struct96`):
`PYTHON_TRACE` is on by default; across the 29 benchmark kernels 95 loops
compile and 21 are refused. [Status](../STATUS.md) owns timings.

### Source map

| File (`Python/`) | Holds |
|---|---|
| `jit.c`, `jit_stencils.c`, `jit_memory.c`, `jit_unwind.c`, `jit_support.c` | the baseline: units, warm-up, stencil table, code memory, unwind registration |
| `trace_manager.c` | thresholds, penalties, linking, unlinking, retirement and reclamation of traces |
| `trace_record.c` | the recorder and the path log |
| `trace_loop.c`, `trace_reduce.c`, `trace_expand.c`, `trace_state.c`, `trace_carry.c` | compilation from the log: the walker, entry, phis, backedge and peeling; template choice and inlining; template expansion; the frame model (homes, dirty sets, snapshots, flushes, inlined frames); the carry analysis |
| `trace_eval.c` | the template evaluator |
| `trace_ir.c`, `trace_zone.c` | the trace IR, its rep table, the compile zone |
| `trace_fold.c`, `trace_mem.c`, `trace_facts.c`, `trace_analysis.c` | emitter rules (fold, CSE, guards, load CSE, forwarding) and the analyses (facts, roots, uses, writes) |
| `trace_pass.c`, `trace_rewrite.c`, `trace_rc.c`, `trace_dce.c`, `trace_nan.c`, `trace_share.c`, `trace_sink.c`, `trace_verify.c` | the pass registry and the whole-trace passes, the rewriter and the verifier |
| `trace_backend.c`, `trace_alloc.c`, `trace_abi.c`, `trace_x64.c`, `trace_exit.c` | the backend and the exit path |
| `generated_trace_ops.c.h`, `generated_trace_templates.h` | generated op table and templates |

## Values and frames

A value is an eight-byte `PyValue` word ([pyvalue.md](pyvalue.md)).

| Kind | Encoding | Counted |
|---|---|---|
| NULL | 0 | no |
| inline int | 51-bit integer, scaled form `word << 13` | no |
| inline float | IEEE bits + 2^49; NaN is one of two immortal floats | no |
| tagged index | `0x0001` in the top bits | no |
| immortal object | pointer with bit 0 set | no |
| object | pointer, bits 1..0 = 00 | yes |

Integer overflow leaves the inline range and is boxed, which allocates.

A frame (`_PyInterpreterFrame`) holds a header, then its slots: locals,
cells, free variables, constant homes, temporaries. Every tier reads and
writes the same slots, and `instr_ptr` and `return_pc` are the same fields in
every tier. Thread frames live in the thread's arena: an exact call pushes
the callee's frame above the caller's and moves the operands into the
callee's first locals. Generator frames live in the generator object.

Frame links are stored in one place. `frame.EnterLinks(%t, %f, %c, %slot,
%next)` (`lib/thread.rop`) stores the caller's `return_slot` and `return_pc`
and the thread's `current_frame`, and takes a unit of `recursion_remaining`;
the generator inserts it before every `frame.Enter`. `frame.Depart(%t, %f)
-> DeadFrame` makes the caller current, returns the budget unit and yields
the token that retirement spends. `rop_check` refuses a store of those fields
anywhere else. A binder that releases the method operand before the enter
links its child early, because the release may run Python.

## Tiers

| Tier | What it is | Runs |
|---|---|---|
| Interpreter | A tail-calling evaluator compiled from `Python/ceval_evaluator.h`. Each arm is a function; dispatch is a tail call through a static table. Needs `musttail` (GCC 15 or clang). | Unobserved code until the baseline compiles it |
| Observing evaluator | The same header compiled with `IR_OBSERVING`. `DISPATCH()` tests each word for observation and for the thread's recording bit and jumps to `observe_word`. It never hands a frame to compiled code. | Monitored code, and trace recording |
| Baseline JIT | Copy-and-patch stencils of the interpreter's arms, one copy per word | Warm unobserved code |
| Tracing JIT | Traces compiled from templates of the same arms | Hot loops |

### Baseline JIT

A **unit** is one copy of each head word's stencil in word order, with the
word's fields and the arm's exits patched into holes (`Python/jit.c`,
`bind_hole()`). A stencil is the interpreter's arm compiled once more
(`Tools/jit/stencils.py` reads the objects; `Python/jit_stencils.c` and
`generated_jit_stencil_decls.h` hold the table). Code memory is
`Python/jit_memory.c`, unwind registration `jit_unwind.c`, shared helpers
`jit_support.c`. The perf map and gdb see units and traces alike.

Contract:

- `PYTHON_JIT=off|on|always` (`-X jit=...`). `on` compiles a code object
  after 32 warm-up events (frame entries and backward transfers,
  `_PyJIT_WARMUP`); `always` compiles at the first event and is a test mode.
- A word the unit has no copy for, or an outlined cold region's exit,
  dispatches in the evaluator. A stub reached recompiles the words that have
  now run. A unit goes stale when a word changes its arm; `on` recompiles at
  most twice (`_PyJIT_MAX_DEOPTS_ON`), `always` up to eight times.
- **The decline rule.** In `on` mode the baseline declines a code whose loop
  has a straight run of copies longer than the L1i, 32 KB
  (`_PyJIT_MAX_RUN_BYTES`, `loop_run_bytes()`). A run is the hot bytes of the
  copies between two branches, inside a backward jump's target and the jump.
  A run past the L1i refetches each copy from the L2, so such code runs
  slower compiled than in the interpreter's one copy of each arm. A loop of
  many runs, each under 32 KB, still compiles.

Gaps: stencils carry no honesty checks (the stencil reader refuses the
scope's relocation); the baseline is gated to Linux x86-64.

### Hand-offs

| From | To | How |
|---|---|---|
| Interpreter | baseline | `_PyJit_Event` after the warm-up; at a backward jump (`py.Jump.Warm`, OSR) or a frame switch, the evaluator tail-calls `exec->jit_entries[word]` |
| Baseline | interpreter | a word without a copy, or an outlined cold region's exit, dispatches in the evaluator |
| Either | observing evaluator | monitoring marks the code observed; the frame switches at the switch word (`_PyEval_SwitchesLoop`), and the monitoring walk rewrites waiting callers' `return_pc` to it |
| Baseline | tracing | the `py.Jump.Warm` copy counts backedges; at the threshold it calls the trace manager; once a trace exists the copy's backedge jumps to it |
| Tracing | baseline or interpreter | an exit writes the homes and tail-calls `exec->jit_entries[X]` if the code's unit is published, else the evaluator at X |
| Baseline | observing evaluator, recording | the trace manager sets the thread's recording bit and resumes the frame there |

Every tier enters and leaves a frame through the transitions above: the
generator expands `frame.EnterLinks` before each `frame.Enter` in the
interpreter, the copies and the trace templates alike.

### The tail-call convention

Every tier enters and leaves arms, copies and traces by tail calls with
`(tstate, frame, next_instr, word)` in argument registers. `Py_IR_TAIL_CC`
(`Python/ceval_tail.h`) has three forms:

| Compiler | Form | rbx, r12-r15 at a tail-call boundary |
|---|---|---|
| clang | `preserve_none` | scratch |
| GCC on x86-64 | `no_callee_saved_registers` | scratch |
| any other | empty (SysV) | must hold the driver's values |

The golden build is the second form (gcc 15.2). Only the driver,
`ir_evaluate()`, saves its caller's registers, once per activation. `rbp` is
reserved by every form, for frame-pointer unwinders. Generated code takes the
form from a build constant; in the SysV form it saves the callee-saved
registers it uses at entry and restores them before each outgoing tail call.

## The trace IR

Traces are made of body operations ([register-ir.md](register-ir.md)) plus
the `trace` ops:

| Op | Meaning |
|---|---|
| `#s = trace.Snapshot before wN \| at P \| raise P` | the interpreter state an exit restores: frames, dirty homes with owners, releases |
| `trace.Guard %t #s` | leave through snapshot `#s` unless `%t` |
| `trace.Loop`, `trace.Phi` | the loop header and its carried values |
| `trace.PollGuard #s` | the eval-breaker test at backedges and inlined frame starts |
| `trace.Flush #s` | store dirty homes before a call |
| `trace.CStackOk` | the C-stack margin test before a residual call |
| `trace.Link`, `trace.Exit #s` | jump to another trace; leave through the generic exit |

A trace contains no `cf` op, `frame.Use` or `frame.Publish`. `frame.Use` is
the slot map's value for the home (on the first read, an `obj.LoadField` of
`Frame.slots[x]` and a kind guard); `frame.Publish` is slot-map writes marked
dirty, then an `own.Close` per retired owner. A trace is a line with at most
one loop, so trace order is dominance order.

Every op carries provenance: the word it came from (`w14
py.GetAttr.Shape`) and the macros it was expanded from. `-X trace_dump`
prints macros collapsed (`trace.Guard obj.TypeIs(%2, 1234) #s1`);
`-X trace_dump=full` prints every expanded op; `=passes` dumps after each
pass.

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
```

### Value kinds

| Kind | Machine form | Fact |
|---|---|---|
| inline int | GPR, as the word or as `Scaled51` | `val.IsInlineInt` |
| inline float | XMM as a double | `val.IsInlineFloat` |
| tagged index | GPR as `Size` | `val.IsTaggedIndex` |
| object, exact builtin type T | GPR | `obj.IsExact(T)` |
| object, heap type | GPR | `obj.TypeIs(o, version)` |

Every trace value has one **rep**: `WORD`, `PTR`, `I64`, `BOOL`, `SCALED`
(an int51 shifted by 13), `SIZE`, `F64` (`_PyTRACE_REP_*`,
`pycore_trace_ir.h`). An op's operand and result reps come from its `.rop`
signature. The rep table (`_PyTraceIR_RepInfo`, `trace_ir.c`) gives each
unboxed rep its snapshot restore action, box and unbox:

| Rep | Restore | Box | Unbox |
|---|---|---|---|
| `SCALED` | `INT` | `val.FromIntScaled` | `val.IntScaled` |
| `F64` | `DOUBLE` | `val.DoubleWord` (requires `val.NotNaN`) | `val.AsDouble` |
| `SIZE` | `INDEX` | `val.TagIndex` | `val.UntagIndex` |

A rule in `lib/rules.rop` folds each unbox of its own box to the operand. Inline numbers need no boxing pass: a
loop keeps ints, doubles and indexes in registers across the backedge and
boxes only at exits and extern calls. `val.AsDouble` lowers by its operand's
facts: a known float is a decode alone, a known int a conversion alone, any
other operand a two-way test of the tag. Known gap: no `BOOL` box exists,
since the log records no bool kind, so loop-carried bools stay words.

### Ownership in compiled code

| State | Meaning | At an exit that stores it in a home |
|---|---|---|
| owned (`O`) | the code holds one count | stored as is |
| borrowed (`B`), keeper k | uncounted; keeper k (a home, a container slot, an interior field) keeps it alive | `own.Dup`, then store |
| uncounted | inline number, NULL, immortal | stored as is |

The backend lowers `own.Dup` and `own.Close` by the facts of their operand:
an uncounted word needs nothing; a `COUNTED` word (a constant owning a count,
or the result of an op declared `fresh`) takes `inc` and `dec`/`jz`; an
object word tests bit 0 first (it may be immortal); an unknown word takes the
generic sequence. The verifier proves every claim of the uncounted state at
each Dup, Close, spend, snapshot home and phi.

## The tracing JIT

### Scope and triggers

| Item | Design |
|---|---|
| Root traces | A trace starts at the target of a hot interruptible backedge (`py.Jump.Warm`) and closes there. |
| Calls | A call into Python at an exact, bound-method, plan or `__init__` site is inlined with real frames, to depth 8. Other calls into Python run as residual calls in the test modes; in `on` mode a recording ends at them. |
| Side traces | From hot exits, linked through the frame homes; an inner loop's exit grows a side trace that links back to the inner trace, forming a tree. |
| Not traced | Generator and coroutine frames (a switch ends recording and, in `on` mode, blacklists the loop); exception handlers (a raise leaves through a raise exit); observed code; the free-threaded build (compiled out). |

Thresholds are parameters to measure, not to tune per benchmark
(`pycore_trace.h`):

- A loop records after 500 backedges in baseline code (`_PyTRACE_T_LOOP`); an
  exit arms a side recording after 20 (`_PyTRACE_T_SIDE`).
- An abort charges the loop a doubled, randomized threshold; the fourth abort
  blacklists it and patches its backedge copy back to a jump.
- Side traces: at most 100 per root, depth 8. An exit whose side trace aborts
  four times is blacklisted.
- **Retirement.** Every exit of a tree counts, including both halves of a
  round trip through a linked side trace. Every 1,024 exits the manager
  compares the passes of the root's header with the exits; below 8 passes per
  exit it unlinks the tree, and the loop counts again at twice its last
  warm-up. The second retirement blacklists the loop. A linked round trip
  costs about 500 instructions, so a branch taken 1 time in 7 breaks even and
  the rule retires from about 1 in 16.

`PYTHON_TRACE=off|on|always|exits|deopt`, honoured only with the baseline
on. `on` is the default. `always` sets thresholds to 1. `exits` fails every
guard on a seeded pseudo-random schedule and `deopt` exits at every snapshot
point; both check exits. Three rules keep tracing from costing more than the
baseline, in `on` mode only: a recording ends at a call into Python that the
compiler cannot inline; a generator abort blacklists the loop at its first
abort; a thrashing tree is retired. The test modes trace every call and
generator and never retire a tree.

### Recording: the path log

Recording is a mode of the observing evaluator. Its `DISPATCH()` test
includes the thread's recording bit; `observe_word` calls the recorder, then
runs the word. The normal evaluator does not change, and monitored code pays
one load and OR per word. `_PyEval_SwitchesLoop` keeps the recording
activation's frames in the observing evaluator, and every hand-off to
compiled code is bound to nothing there. A nested activation started from C
runs normally and is not recorded. Source: `Python/trace_record.c`.

The log holds one entry per word (at most 2,000, in the thread state):

| Field | Source | Used for |
|---|---|---|
| word index, arm id | `next_instr`, the arm that ran | which template to expand; compilation refuses an entry whose word holds a different arm |
| edge | the next entry's word | branch directions, `obj.ListStep`'s item or end, other cases |
| frame event | the frame pointer against the previous entry's | enter (with the callee's code and function version), return, residual, or none |
| operand facts | for each operand the arm's guards test: the tag class; for an object `ob_type`, the type version and, with a shape guard, the shape; for a versioned fact, its deciding row's result | settling guards; kind guards on loads |
| case trail | written by the arm, in the observing compilation only | extern cases that nothing else recovers |

- **Case trails.** For an extern with several non-raise cases whose outcome
  leaves no mark on the edge or the facts, the generator emits
  `IR_LOG_CASE(k)` on each case edge. It is nothing in the normal evaluator
  and a bit test and log write in the observing one. Adaptation edges write
  no trail, because adaptation is never compiled.
- **Misses.** A specialized arm that misses jumps to its generic arm. In the
  observing evaluator only, that jump calls `_PyTrace_RecordMiss`: it rewrites
  the last entry to the generic arm, clears its trail, logs the facts again and
  sets `missed`. In `on` mode a miss at a polymorphic call site ends the
  recording with cause `call`.
- **Residual sites.** At a residual call the recorder logs the call, then
  nothing until the callee returns.

| Recording ends by | Outcome |
|---|---|
| the root frame reaches the header again at depth 0 | close: a loop trace |
| the root frame returns or unwinds, a raise, a generator switch, an arm with no template | abort (`return`, `raise`, `generator`) |
| a root recording reaches a word before its loop header | abort `leaves`; the manager tries the loop again |
| more than 2,000 entries | abort `length`; the manager marks the deepest callee residual if one dominates the log |
| in `on` mode, a call into Python that cannot inline | abort `call` |
| the spill frame would exceed one page | abort `frame` |
| a monitoring change, a GIL drop request or a signal | abort at the next hook |

A side trace records the same way from its parent exit's word, with its slot
map seeded from the parent's snapshot, and closes at the root's header. The
abort causes are `_PyTrace_ABORT_*` in `pycore_trace.h`. Return aborts are the
largest cause across the kernels (298 recordings).

### Compilation from the log

Compilation runs right after recording, synchronously, under the GIL
(`Python/trace_loop.c` walks the log; `trace_reduce.c`, `trace_expand.c`, `trace_state.c` and `trace_carry.c` do the rest). It walks the log and expands each word's template
with abstract values, keeping a slot map per inlined frame that maps
`Frame.slots` to SSA values with a dirty bit. The first read of a home is an
`obj.LoadField` of `Frame.slots[k]` with a guard on its logged tag class; for
an object the guard tests `val.Present` first.

**Templates.** The generator prints one read-only template per arm: its body
with visible macros expanded, each op naming its row or field by id and
carrying its provenance (`rop_templates.py`, `generated_trace_templates.h`).
The template evaluator (`trace_eval.c`) runs a template concretely, for the
differential tests and for continuation exits.

**How each case is settled.**

| Row or edge | Settled by |
|---|---|
| tag tests | the logged tag classes |
| type, shape and function-version guards | the logged version and shape, and the feedback recipe |
| feedback readers | the feedback, read as constants |
| bounds tests and branch words | the edge |
| overflow and NaN | the next entry's tag class of the destination |
| extern cases not otherwise recoverable | the case trail |
| `cf.Each` with a constant bound | unrolled, up to 16 |

Every edge not taken becomes a `trace.Guard`. The generator checks the **log
contract**: every hot terminator with two or more live edges declares what
settles it (`settle` in the template) and refuses the arm otherwise.

| Source | The edges are settled by |
|---|---|
| `LIVE` | nothing: one edge is neither cold nor a miss |
| `FOLD` | constants, immediates and feedback |
| `CHECKED` | a check before the terminator that made its condition true |
| `TRAIL` | the case trail the word logged |
| `EXIT` | the arm exits the edges reach, by the following word |
| `FACTS` | a test declared `decides`, of logged operands |

Selection by facts uses deciding predicates only: a fact the log does not
record does not hold and does not fail; a failed necessary fact makes a test
false; all facts holding makes a test true only for a `decides` row;
otherwise the case comes from the log or the arm is refused. A branch on an
exact-type test of a logged operand settles by the logged type; a logged
fact's operand is a family operand or a call element `args[k]`.

**Cold post-action cases.** The template check admits one after a row that
runs Python and in a call's cases, because those edges leave through a
continuation. So a call that runs no Python may have a cold post-action case
(`py.ExceptMatch.Match`, `py.ForIter.Gen`, `py.Send.Gen`).

**Trace-local specialization.** When a word holds its family's generic arm,
compilation expands the candidate arm whose guards the logged facts satisfy,
in the admission order the family's adaptation macro states (`py.Add.Int`,
`py.Add.Float`, `py.Add.Text`).

- A candidate is admitted only when every check of its entry block calls a
  `decides` row or macro whose facts are lattice facts of logged operands,
  each positively logged. A candidate whose admission is not decided keeps
  the generic word. A word that missed keeps its contradiction rule.
- A row with `sufficient(...)` sets admits through groups: group 0 holds the
  necessary facts, each other group is one full alternative.
- Admission facts are read after the entry block's last guard.
- A candidate that settles an edge from the case trail is not selected by
  facts: the trail belongs to the arm that ran.
- Adaptation is never compiled. A candidate stands in for the generic word
  and reads no feedback, so it must be right for every value of the immediates
  its adaptation chooses it by; the generator checks this.

**Per-operand admission.** The compiler admits a test row that declares
`sufficient(...)` sets operand by operand (`admit_operands`). When the logged
operands satisfy a set, each operand lacking the set's fact gets the kind
guard of its logged tag, and of the satisfied sets it takes the one needing
the fewest guards. The joint guard then folds away: `val.FloatOperands` of two
inline floats becomes two float guards, and one word's float guard lowers to
one range compare. It runs before the word's effects, at the joint guard's
point and with its snapshot. An operand logged as an inline int keeps the
joint test, which admits an int or a float, because an int-logged operand is
often a float on later runs; a float guard that fails exits before the word
and can grow a side trace.

`-X trace_log` saves logs. A test compiles a saved log again, perturbed
(edges flipped, kinds changed), against the same process state.

### Guards

One guard op, `trace.Guard`. Its snapshot follows from the verifier's label
on the edge. A primitive with a cold case carries its guard fused
(`arith.AddChecked %a, %b #s0` exits through `#s0` on overflow).

| Edge | In the trace | Resumes |
|---|---|---|
| restartable | `trace.Guard` | before the word |
| post-action, reaching a declared point with no further action | `trace.Guard` | at that point: after the word, or at a raise point with the exception pending |
| post-action, otherwise | no guard: the path is compiled out of line and rejoins or exits at its point | |

**Guard elimination is CSE.** A guard is a compare over field loads
(`obj.TypeIs` expands to loads of `Object.type` and `Type.version`, then
`arith.Eq`). A later identical compare with no write to those fields and no
`runs_python` between is the same value, so its guard goes. Facts of values
(a tag class, an exact type, a truth value, an uncounted word) are never
killed; a fact about the heap is a guard that CSE removes while no write to
its fields lies between.

| Guard | Fact | Survives an opaque call |
|---|---|---|
| tag (`val.BothInlineInt`, `val.IsObject`) | the tag class | yes |
| exact builtin type (`obj.IsExact`) | type and layout | yes (builtin types refuse `__class__` assignment) |
| type version, shape (`obj.TypeIs`, `obj.ShapeIs`) | the version, `obj.HasValues` | no |
| function version | `obj.FunctionVersion(fn, v)` | no |
| global and builtin dict keys versions | keys version | no |
| bounds (`obj.ListStep`) | `obj.InBounds` | no |
| integer overflow, float NaN (cold cases) | result kind | yes |
| eval breaker (`trace.PollGuard`) at backedges and inlined frame starts | | |
| instrumentation current, PEP 523 hook, frame space, recursion budget | per inlined call | |
| caller continuation after an inlined return | `return_pc` is the expected word | |
| `frame.Disturbed` after each opaque `runs_python` call | | |
| `trace.CStackOk` before each residual call | | |
| finalizer queue empty, fused into the zero path of an `own.Close` | | |
| loop-carried tag class: a phi whose backedge value lacks the entry value's class | the tag class, the only fact a phi carries | |

Heap facts are re-checked after opaque calls; no invalidation flag keeps them
alive across calls (a gap, below).

### Snapshots and exits

```
#s = trace.Snapshot (before wN py.F.A | at point py.F.P | raise py.F.P, exception pending | inside wN, continuation)
       frames:   [(%frame, lframe, word)]            -- root first
       homes:    [(frame, slot) -> %value, restore]  -- dirty or committed
       releases: [%value]                             -- closed after the homes are written
```

- **Frames** run from the root to the innermost. `frame` is the trace value
  of the frame pointer (the root's is `trace.Frame`; an inlined frame's is the
  result of the op that pushed it, a `NewFrame`); `lframe` is the logical
  frame. The innermost frame resumes at the snapshot's word; a caller resumes
  at its call word.
- **Restore actions.** `KEEP` (committed, no exit stores it), `STORE` (an
  owned or uncounted word), `DUP` (a borrowed word, counted, then stored),
  `INT`, `INDEX`, `BOOL`, `DOUBLE` (an unboxed value built into its word).
  The action must agree with the value's rep and ownership. A snapshot names
  the unboxed value and its action, never the tag that boxed it.
- **Unboxed values own nothing.** A `SCALED` value fits an inline int by its
  domain; a `SIZE` value lies in `val.TagIndex`'s range; a `DOUBLE` restore
  runs `PyValue_FromDouble`, which returns one of the static immortal NaNs
  (`_PyFloat_NaN[signbit]`) for a NaN. So an exit never allocates and never
  fails.
- Only homes the trace has written are listed. A home is **dirty** from the
  trace's write until a `trace.Flush` stores it (the slot still holds the old
  owner, which the trace has closed); it is **committed** from the flush
  until the trace writes it again, and an exit does not store it, so a write
  that a frame-locals proxy made during a call survives. The verifier keys
  committed homes by (frame value, slot).
- *releases* lists owners the trace holds that the interpreter state does not;
  they are closed after the homes, in `frame.Publish` order.
- Snapshots are per point, not per word, and are shared between guards with no
  home write between them. No snapshot sits inside an inlined return.
- A **continuation** snapshot resumes inside a word. It names the arm's
  template, the block and op, the case taken and its payload, and the
  template values the rest of the word reads (a call's out slot is a second
  payload). Its exit writes the dirty homes, sets the innermost `instr_ptr` to
  the word, takes the `disturbed` bit of every frame, and runs the rest of the
  word in the template evaluator, which disposes of every owner the word holds.
  A row that runs Python uses it for the edges the trace does not follow and
  for the `disturbed` guard.
- One walker enumerates every reference an instruction holds: operands,
  keeper, snapshot homes, releases, payload and captures. Naming, dead code,
  allocation, verification and the passes use it.

**Exits** (`Python/trace_exit.c`). Each guard jumps to a stub that loads its
exit number and jumps to one handler. The handler saves GPRs and XMMs to an
`ExitState` and calls `_PyTrace_Exit(tstate, frame, trace, exit, state)`:

1. read each frame pointer from the exit map;
2. write each dirty home into its frame's slot from its register or spill
   slot, by the restore action; it never closes the slot's old content;
3. set only the innermost `instr_ptr` and the thread's current frame (callers'
   `instr_ptr`, `return_slot` and `return_pc` are their call words', stored
   when the trace pushed each frame);
4. close the releases and drain the finalizer queue;
5. bump the exit's counter and return the target.

The target is `exec->jit_entries[X]` if the unit is published, else the
evaluator's dispatch. Raise exits return `_PyEval_JitProcessError` with the
exception set. Exits never build a frame, because inlined frames are real.

### Calls

**Re-entry classes.** What a call does to the trace's state is its class
(`_PyTraceOpInfo.reentry`), generated from the extern's declared effects, the
highest that applies. The log compiler materializes by class alone
(`emit_call` before the call, `after_call` after it on the followed edge):

| Class | Declared by | Before the call | After the call | Dies |
|---|---|---|---|---|
| `NONE` | `effects()`, `reads`, `writes`, `allocates`, `raises`, `releases(nodrain)` | nothing | nothing; the case guard is the outcome test | facts and forwarded loads of its `writes` |
| `FRAME` | an `Args` operand, without `runs_python` | a window flush | nothing | its `writes` |
| `DRAINS` | `releases` without `nodrain` (C only) | nothing | the queue test | its `writes` and `Thread.eval_breaker` |
| `PYTHON` | `runs_python`, `polls`, `switches_frame` | `trace.Flush` of every frame | the queue test, then a `frame.Disturbed` guard per frame | every heap fact, `Head` values, interior borrows |

Details are in [externs and the call backend](externs-and-call-backend.md).
The queue test is a load and branch of the eval-breaker bit; on failure the
trace exits through a continuation whose exit drains. A **window flush**
stores only the homes of the call word's window; a **full flush** stores each
frame's dirty homes with their owners and sets the innermost `instr_ptr`,
after first boxing each dirty unboxed home as explicit IR that folds and
shares. A flush stores words only. Across an opaque call, frame homes and
their forwarding survive (they change only by a parked write, which sets
`disturbed`), value facts survive, heap facts die, feedback constants
survive guarded by their facts. No call is followed by a poll; the trace
polls at the backedge and at an inlined callee's start.

**Inlining.** A call whose callee the log entered is compiled in line with
real frames. Five arms inline; each declares `inlines` in its `.rop` row, and the generator checks that it enters a frame and has a traceable template:

- `py.Call.Exact` and `py.Call.BoundExact`: the push macro (`frame.Allocate`,
  `obj.InitField`s, `own.TakeRange`) expands in the trace;
- `py.Call.PyGeneral` and `py.CallKw.Plan`: the binder `call.PushPlan` runs
  as an extern that returns the bound frame, with a failure edge through a
  continuation;
- `py.Call.Init`: `call.PushInit` pushes two frames, the cleanup shim
  (`_Py_InitCleanup`, which holds the instance) and the initializer.

The other `frame.Enter` sites (`py.CallEx`, `py.GetAttr.Property`,
`py.GetItem.Getitem`, `py.ForIter.Generic`) run residually.

- **The callee guard.** The log's callee must be the function named by the
  site's feedback; the trace guards its version at the push. `__init__` also
  guards `Frame.executable` at the initializer's first word.
- **Levels.** `frame.Enter` switches the compiler to the callee's level, with
  its own home map. Pushed arguments are dirty homes of the callee. A
  binder-pushed frame has only its parameters and free variables in memory;
  every other slot is NULL and loads at its first read.
- **The recursion guard.** A trace cannot raise inside a frame it is
  entering, so it guards `0 < remaining` before the call word and exits there
  when the budget is spent.
- **Logical frames.** The compiler appends a `_PyTraceLFrame {code, caller,
  kind, budget, exc, return_slot, call_word, ret_word, nlocals}` per enter
  (two for `__init__`). `kind` is `ROOT`, `CALL` or `SHIM`. The verifier
  checks that each snapshot frame's logical caller is the previous snapshot
  frame's, and that a caller waits at its callee's `call_word`.
- **Returns.** An inlined return is `py.Return.Empty` (the frame's scratch
  is vacant). It tests `frame.Unobserved`, flushes the callee's homes, retires
  the frame with `own.RetireFrameEmpty` (`releases(nodrain)`), delivers the
  result to the caller's destination, and returns to the caller's level. After
  the deliver a `frame.FinalizersPending` guard exits at the caller's next
  word if finalizers were queued. A row with a `DeadFrame` operand is refused
  at level 0 and unless its class is `NONE`. `py.Return.Ordinary` is refused.
- **Not inlined:** a recursive call, one past depth 8, generator and
  coroutine callees, observed code, and in `on` mode a callee with the
  residual mark. A test mode runs such a call residually; `on` mode ends the
  recording.
- **Invalidation.** A trace holds its inlined codes, is unlinked when one
  becomes observed, and is reclaimed only when no running frame is in its
  words.

**Bound builtins.** `len`, `isinstance`, `abs` and two-argument `min` and
`max` are bound to bodies written in `.rop`. A site that calls one runs
`py.Call.Bound1` or `py.Call.Bound2`, and the trace expands the binding's
template in place of the call. The recorder logs the arguments as call
elements. See [externs and the call backend](externs-and-call-backend.md).

**Residual calls.** A `py.Call` or `py.CallKw` word whose callee the log
entered or ran residually, or whose arm has no template, compiles to the
generic arm's block that calls a native callable (`call.Native`), after a
`trace.CStackOk` guard. The callee's log entries are skipped and the trace
goes on at the caller's word after the call. The call goes through the
ordinary vectorcall path, so a Python callee runs in a nested activation with
its own traces. The recorder logs a callee as residual when its code is
already on the recording stack, when it lies past depth 8, or when the log's
code table is full. When the remaining C stack is below a margin the trace
exits before the word and the interpreter calls in place. A residual call into
Python costs more than the interpreter's in-place call, so `on` mode records
through a call into Python only when it can inline; the test modes record
every call and, on a refused compile at a call, retry up to four times with
that call residual.

**Opaque calls.** Native callables and generic protocols are externs, and the
Python they run is not recorded. This includes user operators reached through
type slots (`a - b` on two `Vector`s runs `py.Binary.Generic`, whose extern
calls `__sub__` in a nested activation).

### Optimizer

The effects table governs what the passes may move or remove:

| Effect | May reorder | May remove | Kills |
|---|---|---|---|
| pure | after the guards whose facts it requires | if unused | |
| `obj.LoadField F` | across anything that neither writes F nor runs Python | if unused; CSE | |
| `obj.StoreField F` | not across loads or stores of F, `runs_python`, or snapshots that name F | no | facts over F; forwarded loads of F |
| `obj.Allocate L`, `frame.Allocate` | like a pure op until it escapes | if it never escapes | |
| `own.Close` | within the word's `frame.Publish` | if its `own.Dup` pair cancels | nothing |
| an extern of class `PYTHON` | never | no | heap facts; homes survive |
| `trace.PollGuard` | | | |

`writes_through`: a row's declared writes reach any object unless the row has
one `NewFrame` parameter and its `inits` cover every field it writes; then
they reach only that frame, and a load of another object survives the row.

**Passes** (`Python/trace_*.c`, registry in `trace_pass.c`; masks in
`pycore_trace_pass.h`):

| Pass | Notes |
|---|---|
| Log to SSA, with folding and CSE | rules keyed by row id; the rules of `lib/rules.rop` (engine and pattern forms, indexed per op) answer a row that undoes its operand's producer (`trace_fold.c`) |
| Slot forwarding | the home map: a load of a home only for the first read, a store only at `trace.Flush` and exits |
| Load CSE and guard elimination | rules at emission; a guard goes when the trace repeats it or its facts prove it; CSE keys operands by word roots |
| Store-to-load forwarding | a load after a store to the same field and object, with no `runs_python` between, takes the stored value; a fresh object never aliases an earlier one |
| Refcount elision (`trace_rc.c`) | no op on uncounted values; `own.Dup`/`own.Close` pairs cancel when the source stays alive between them |
| Dead code elimination (`trace_dce.c`) | keeps guards, effects and snapshot references |
| NaN (`trace_nan.c`) | below |
| Allocation sinking (`trace_sink.c`) | removes an allocation that only its own stores and loads reach, so `for i, x in enumerate(a_list)` builds no tuple (the `obj.EnumerateListStep` macro); `InternalDocs/trace_passes.md` states the rules |
| Peeling | below |
| Snapshot sharing (`trace_share.c`), compaction | merge snapshots of guards with no home write between; renumber |
| IR verifier (`trace_verify.c`, pass 7) | ownership at every snapshot; facts behind removed guards still live; witnesses of every row's requirements; reps; no interior borrow used after a write to its field; the keeper of every store; `DUP` homes as holds |
| Register allocation | forward linear scan; snapshot references keep values live (externs doc) |
| Code generation | the backend, below |

One fact analysis serves the compiler, the rules, the passes and the backend;
its facts are of values and never die. A pass reaches instructions through one
stepping function and one walker and asks analyses (roots, facts, uses,
writes) that answer in O(1) or O(log n), so each pass is linear or n log n.
A test counts each pass's work on five shapes at three sizes and fails if a
4x step grows it more than 6x. Each optional pass has a mask bit; mask 0
leaves lowering, compaction and the verifier. After each pass an assert build
runs the verifier and names the pass that broke the trace. The runtime tree's
`InternalDocs/trace_passes.md` states the registry, the cost rule and the
steps for adding a pass (one file per pass).

**Identity through `own.Dup`.** A word and its `own.Dup` are one value with
two owners. FACTS, CSE (operands by word root) and WRITES all go through the
word root, so `val.AsObject %dup` is the earlier `val.AsObject %src` and a
store through the Dup is a store to the source's object.

**Refcount elision.** The pair `d = own.Dup s ... own.Close d` cancels, both
going and `d` becoming `s`, when `d`'s one consumer is that Close; the pair
lies on one side of the loop header; `s` stays alive between them (a
borrowed `s` while its keeper chain does, an owned `s` while nothing takes or
retires it); and no `trace.Flush` stores `d` as a home. A snapshot home of `d`
becomes a `DUP` home of `s`. `own.Close` declares no writes, only `releases`,
so a close between the pair does not stop it.

**Representation selection.** The first walk records, for each home the
loop writes, the rep of its value at the iteration's end. In the second walk
a loop-carried home gets a phi of rep R when its logged tag at the first read
is R's word kind and the first walk ended with an R value in it. The compiler
loads the slot, guards its kind and unboxes once; at the backedge a back value
of rep R is used as it is, a word back value has its kind guarded and is
unboxed, and any other home keeps a word phi. An unboxed phi owns nothing, and
a double phi is `NotNaN` at every snapshot in the loop. A read of an unboxed
home returns the rep's box as pure IR; the consumer's unbox folds through
`inverse`, so `x = x * a + b` leaves `IntScaled`, `FromIntScaled`, `AsDouble`
and `FloatWord`'s word out of the loop body. A deciding test of two operands
that declares the same facts of each reduces to a test of one operand when the
facts hold of the other. A `sufficient(...)` row folds to true when one set
holds of the operands' facts.

**NaN at the boundary** (`nan`, mask bit 256). A double needs `val.NotNaN`
only where it becomes a word: an operand of an op that `requires(val.NotNaN)`
(`val.DoubleWord`, a flush's box, a word argument) or the entry or back value
of a `not_nan` phi. The pass is linear, runs after dead code elimination and
erases each `val.FloatWord` whose word nothing uses and whose double has no
such use. A snapshot home needs none, because the exit restores a NaN as an
immortal float. So `a * b + c`, whose result is boxed, keeps one check.

**Loop peeling** (`peel`, mask bit 512). A loop compiles as an entry, the
peeled iteration, `trace.Loop` with its phis, and the loop. The second walk
goes over the log twice, once before `trace.Loop` and once after, through one
emitter. Without the bit, in a side trace, or when the first iteration exceeds
`_PyTRACE_PEEL_MAX_INS`, the loop is not peeled.

- The peeled copy starts from the entry state and ends with the carry, each
  loop-carried home's end value converted to the phi's rep, and the poll of the
  backedge word. The loop copy starts from the loop-head state.
- The emitter carries its tables (CSE, loads, FACTS, ROOTS, WRITES) across
  `trace.Loop`. A rule's answer from before `trace.Loop` is admitted only if
  the value is **invariant**, decided once at `trace.Loop` by a forward walk:
  entry values, constants, `trace.Thread` and `trace.Frame` are invariant; a
  pure op is when its operands' word roots are; a load that takes no owner is
  when its operands are and WRITES finds no write in the peeled copy that may
  reach it; nothing else is. So type, version, dict-keys, `IsExact` and kind
  guards of invariant values leave the loop. Forwarding from a store does not
  cross `trace.Loop`.
- After the loop copy the compiler asks WRITES, for each peeled load the loop
  took, whether a loop write may reach it, and refuses the trace if so.
- Peeling doubles the emitted iteration, and a short loop pays the peeled
  iteration at each entry.

**The trace IR in memory** (`trace_ir.c`, `pycore_trace_ir.h`). An instruction
is 24 bytes: an op, a rep and ownership state, operands as 16-bit references
into an operand pool, a snapshot, a keeper, a field and one immediate. Readers
take a generated view (`_PyTraceV_<op>_of(ir, k)`, checked in assert builds);
hand emissions use a generated builder with named parameters. A compilation's
memory comes from one zone (`trace_zone.c`): a chunked bump allocator held by
the thread's recorder and reset after the trace is installed; no pass frees
anything. The compiled trace is one block, sized before code generation.

### Backend

[Externs and the call backend](externs-and-call-backend.md) covers the target
split, call layouts, the register manager and exit locations. Files:
`trace_backend.c` (driver, frame, call sequence, exits, placement),
`trace_alloc.c` (liveness, scan, parallel moves), `trace_abi.c` (SysV
classifier), `trace_x64.c` (registers, family lowering functions, encoder, instruction
selection, prologue, exit stub and handler) and `pycore_trace_target.h` (the
interface).

- A direct x86-64 emitter with forward linear-scan allocation over SSA order.
  An interval ends at the last use or the last snapshot reference. Doubles go
  to XMM registers, the rest to GPRs except `rbp`. The spill frame, with the
  saved registers, is bounded to one page; a trace that needs more is refused
  and its recording aborts with cause `frame`.
- Machine-lowered ops are the `val` and `arith` ops, `obj.LoadField`,
  `StoreField`, `InitField`, `AddressAt`, `own.Dup`, `own.Close` and the
  `trace` ops. Every other row is called out of line under its extern's own C
  signature. A few rows have no lowering and the compiler refuses a loop that
  needs one (rows taking a value span, transfer rows, rows with a parameter
  with no C type). Each machine lowering is tested against the op's C lowering
  on generated values.
- `val.FloatWord` is the NaN guard, so it stays a root; with its word unused
  it emits only `ucomisd; jp`.
- A trace is entered by a tail call from a baseline backedge copy. Its
  prologue reserves a spill area recorded in its FDE. It leaves only through
  exit stubs, links and side traces, each restoring the stack pointer and
  tail-calling. Unwind rows name callee-saved registers by DWARF column, and
  every stack adjustment has a row.
- Code memory lies within rel32 reach of libpython's text; placement refuses a
  trace whose call does not reach.

### Side traces, linking and invalidation

- Each exit counts down from `T_side`. Raise exits, end exits and every exit
  of a trace at depth 8 are never armed. At zero the handler writes the homes
  and starts a recording that resumes at the exit's word in the observing
  evaluator. The compiled side trace becomes the parent exit's link; the stub
  is not patched.
- The link goes through memory: the exit handler writes the homes, then
  `link_step` (`trace_exit.c`) returns the side trace as the target, which
  begins with loads and keeps every entry guard. In a peeled root each copy
  has its own snapshots, and a side trace links to the root's start. An exit
  inside an inlined frame grows no side trace; the manager counts it as
  `side_inlined`.
- A trace holds strong references only to the code objects it inlines.
  Functions, types and instances are guarded, never held.
- Every guard is a check, so a running trace cannot become unsound. A trace is
  unlinked when its root code dies, a code it inlines becomes observed, its
  unit is superseded, or it exits too often. Its memory is reclaimed by the
  baseline's departure-window protocol: no thread may be inside it. The manager
  drains its dead list where a root or side recording starts and where a thread
  leaves its outermost activation. A dead trace survives the drain while any
  thread's frame chain holds its root or inlined words.

### Integration

- **Entry** is only from baseline code, through the patched backedge copy of
  `py.Jump.Warm`; a loop running in the interpreter reaches its unit by OSR
  first. The counter is a hole in the copy bound to a per-backedge word.
- **Exits** read their target at exit time, so a trace depends on no particular
  unit and resumes at the word whatever arm it then holds.
- **Observation.** Observed code is never recorded and never runs a trace.
  When monitoring turns on, the eval breaker is set and a running trace exits
  at its next poll guard. An inlined return guards its caller's continuation,
  so a caller whose `return_pc` the monitoring walk rewrote exits there. See
  [handler and observer contract](handler-and-observer-contract.md).
- **Generators.** A loop inside a generator's own code is traceable if it does
  not yield.
- **Exceptions.** A `try` whose body does not raise is traced; handlers are
  not.
- **Free threading.** Tracing is compiled out under `Py_GIL_DISABLED`. The
  exit and call rules assume another thread runs only when this one drops the
  GIL inside a call. Templates keep every arm's `locked(...)` macros.

## Validation

[validation.md](validation.md) states the gates. The JIT's checks are:

- the reference evaluator against the build for every arm, on generated
  operands (`test_rop_eval`);
- template evaluation against the interpreter arm for every traceable arm;
- each op's `x64` lowering against its C lowering;
- log replay with perturbation;
- differential runs with `PYTHON_TRACE=off` and `always`;
- `PYTHON_TRACE=exits` and `deopt` for snapshots and owners at exits;
- exit fuzzing: types switching mid-loop, lists mutated by callees, `__del__`
  and weakref callbacks, `f_locals` writes, deep recursion through residual
  sites, `sys.settrace` turned on mid-loop;
- finalizer-timing tests under `PYTHON_TRACE=always`;
- injected allocation failure under every tier, and refleak runs of the trace
  tests;
- the honesty scopes of assert builds ([externs](externs-and-call-backend.md)).

The free-threaded protocols (list items, cells, `disturbed`, parked owners,
`locked(...)` macros) are checked by the generator only; no free-threaded
build compiles them.

## Known gaps

- **Refusals.** 23 of the 117 kernel loops are refused. Causes include
  `Binary.Generic` with object operands, branches that no log fact, edge or
  contract settles, and rows with no lowering.
- **Returns.** A recording whose root frame returns aborts; return aborts are
  the largest cause (298).
- **Inlining sites.** Only five call arms inline. `py.CallEx`,
  `py.GetAttr.Property`, `py.GetItem.Getitem` and `py.ForIter.Generic` run
  residually, `py.Return.Ordinary` is refused, and exits inside inlined
  frames grow no side traces.
- **Ten rows over six arguments** compile in no loop (#802): `own.RetireSources`
  has no lowering, the recorder aborts `f(*a)` at `py.CallEx.Py`, and
  `len(*t)` refuses on `py.CallEx.NonPy`'s unsettled `^Prepared` edge.
- **Side-trace links** go through memory (`link_step`); a linked round trip
  costs about as many instructions as an exit to the baseline.
- **Heap facts** die at every opaque call; no watcher invalidates a trace.
- **Register manager.** One split value is reloaded twice in nbody.
- **Rep.** No `BOOL` box; `range`'s index has no `I64` to `SCALED` row.
- **The baseline** has no honesty checks in stencils, and the free-threaded
  build is not compiled.

## Next steps

The next round's plan is pending review; [status](../STATUS.md#next-steps)
gives the order. In design terms:

1. Coverage: compile polymorphic call sites as a type switch over observed
   callees; let a recording that returns seed a side or function-entry trace;
   trace class instantiation and `Binary.Generic` with a Python dunder method.
2. Inlined calls without frames: scalar-replace the callee frame and
   materialise it only at exits and at calls that observe it.
3. Trace code generation: inline lowerings for the iteration and container
   protocols, guard before dup, fused float check and unbox, constant-index
   folding, registers across back edges, one poll per iteration.
4. Backlog #802: the ten rows with more than six arguments, blocked by
   `own.RetireSources`, the recorder at `CallEx.Py` and `CallEx.NonPy`'s
   `^Prepared` edge.
