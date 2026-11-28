# Tracing JIT v0: design

Unit TV, 2026-11-28.  Design only: no product code.  Source read: the rir90
tree at `09079f91568` (root's merge of MS on top of `fdec1631680`, the
selected golden).  The reader knows compilers; this page states decisions,
reasons and rejected alternatives, and marks what is uncertain.

## 0. Summary

The v0 tracing JIT records hot loops, compiles them to x86-64 through SSA,
and exits back into the baseline JIT or the interpreter at a word.  Its
shape follows from five decisions (§2-§10 give the detail):

1. **The recorder is a third compilation of the evaluator** (design B).
   Its dispatch calls the recorder before each word.  The recorder builds
   SSA as it records, expanding each word's arm from a *trace template*
   that the generator prints from the arm's `.rop` graph.  It evaluates
   pure rows on the live operand values to choose the arm's path and to
   turn feedback into constants.  It never runs an effectful row again.
2. **The trace IR is SSA over the families' own vocabulary**: primitive
   rows, helper calls, and a few core operations (home load and store,
   guard, dup and close, phi, snapshot, frame push and pop, exit).  Guards
   carry the facts their rows declare; the verifier's fact closure removes
   redundant ones.  There is no second micro-op language.
3. **Exits restore the frame slots from snapshots.**  The slots are the one
   stack all three tiers share.  An exit resumes before a word or at a
   word's site with an exception pending, after one generic C handler has
   written the homes with the right ownership.
4. **Effects: frame homes are memory, and reentry publishes the frame
   first.**  A reentrant operation (a call into unknown code, or a release
   whose count reaches zero on an object that may finalize) publishes the
   homes before it and checks a reentry epoch after it.  The trace goes on
   with its facts if no Python ran.  If Python ran, a release exits after
   the word; a call site where Python ran while recording instead drops
   its heap facts and reloads homes, and goes on.  Measured:
   raytrace and chaos drop about 1.4 last references to objects that may
   finalize per loop iteration, so exiting at each one is not viable.
5. **The backend is a direct x86-64 emitter** with linear-scan allocation
   over the trace, machine lowerings only for the closed primitive catalog,
   and the baseline's code memory, support image, unwind registration and
   entry tables shared.

v0 is six units (§12): the DSL and generator products, the decomposition
of hot helpers, the recorder, the optimizer with snapshots, the backend
with exits, and inlined calls with side traces.  Expected v0 effect: large
on nbody and spectral_norm, some on float and richards, about neutral on
raytrace, chaos, go and deltablue until v1 adds allocation sinking,
virtual frames and watchers; none on generators.

## 1. Evidence gathered for this design

All measurements are on `rir90-release` (`3.16.0a1+dev`, gcc 15.2, head
`09079f91568`), single process, `nice`, CPUs 3-5.  Scripts were scratch
and are not kept; the method is stated so it can be repeated.

### 1.1 Loops, branches and calls per iteration

`sys.monitoring` callbacks (JUMP, BRANCH_LEFT/RIGHT, PY_START, CALL,
PY_YIELD) over one `run(loops)` after one warm run.  "Biased" is the share
of branch events at sites that go one way at least 95% of the time.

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

What follows for the design:
- nbody's hot inner loops run **10 and 5 iterations** per outer iteration;
  its low bias is loop exits.  A loop-only trace exits every 10 iterations,
  so side traces (or nested-loop linking) are needed in v0 to keep nbody in
  compiled code.
- Every call-heavy kernel runs 1-8 Python frame starts per iteration.  A
  trace that ends at a call is useless there: v0 must inline exact calls.
- richards, go, raytrace and chaos are branchy: only 16-52% of their
  branch events are at biased sites.  Their traces will exit often without side
  traces.
- generators yields once per iteration.  v0 does not trace generator
  transfers, so it gains nothing there.

### 1.2 Object deaths per iteration

gdb breakpoints on `_Py_Dealloc`, `_PyFloat_ExactDealloc` and
`_PyLong_ExactDealloc`, counting the dying object's type and the caller,
over one small workload run between two markers after three warm runs, and
backedges counted by `sys.monitoring` over the same workload in a separate
identical run.  A *top-level* death is one an arm or row causes directly
(caller `ir_tail_*`, `_PyRop_*`, attribute store, dict insert); a cascade
is a death inside another deallocator (`list_dealloc`,
`PyObject_ClearManagedDict`, `set_dealloc`, `enum_dealloc`, GC), which the
top-level release already covers.  "Leaf" means
`_PyObject_DestroyMayReenter()` is false: exact int, float, complex, str or
bytes (`Include/internal/pycore_value.h`).

| Kernel (workload) | Backedges | Top-level deaths | per iter | of which may reenter | per iter | Main types (top-level) |
|---|---|---|---|---|---|---|
| raytrace (20x20) | 14,283 | 20,238 | 1.42 | 20,238 | **1.42** | Vector 13,638 (12,840 at `Return.Empty`), Ray 3,738, tuple ~1,000, list ~1,200, bound method 400 |
| chaos (500 iters) | 15,409 | 22,264 | 1.44 | 22,264 | **1.44** | range + range_iterator 13,004 (inner loops ending), GVector 5,001, tuple 3,002, list 1,257 |
| go (10 games) | 25,092 | 7,494 | 0.30 | 462 | 0.018 | int 7,032 (leaf), range/iterators |
| deltablue (n=100) | 16,681 | 559 | 0.034 | 559 | 0.034 | OrderedCollection 526 at return |
| richards (1 run) | 116,271 | 2,344 | 0.020 | 2,344 | 0.020 | range_iterator 2,328 |
| spectral_norm (1 product) | 34,060 | ~530 | 0.016 | ~530 | 0.016 | enumerate, tuple at return |
| float (5,000 points) | 14,999 | 6 | 0.0004 | 6 | 0.0004 | the 5,000 Points die in one `list_dealloc` at the end |
| nbody (1,000 steps) | 16,000 | 2 | ~0 | 2 | ~0 | floats are inline words: nothing to free |

What follows:
- On raytrace and chaos a v0 trace would meet **more than one possibly
  reentrant last release per iteration**, most at the inlined
  `Return.Empty` that retires a callee's locals.  An exit at each would
  leave the trace every iteration.  Decision 4 therefore continues after
  the release when no Python ran (§6.4).
- No class in these kernels defines `__del__`, and none creates weak
  references, so no Python runs in these releases and the epoch check
  passes.
- range and range_iterator deaths are inner loops ending; their
  deallocators free only ints, so they can join the leaf list.
- Floats and small ints cost no refcount traffic at all: they are inline
  words (`pyvalue.md`).  nbody, spectral_norm and float need no allocation
  sinking to gain.

### 1.3 The code facts the design rests on

| Fact | Where | Consequence |
|---|---|---|
| A miss restarts the word: the checker refuses a miss after any action, with any owner outstanding, or with a home changed | `rop_verify.py`, rule `restart` | Every DSL guard is a safe trace guard that resumes before its word |
| Each normal and raise edge of an arm ends at a declared `point`: frame role, pc role, exception role, kept, spent and defined homes (206 points) | `point` declarations, `Program.exit_points` | These are the snapshot shapes of post-word and raise exits |
| Heap facts (`type_version`, `has_values`, `in_bounds`) die at writes and reentry; value facts live as long as the value | `rop_verify.py`, `HEAP_FACTS`, `KILLS`, `REENTRY` | The optimizer's fact lattice is already defined and checked |
| Allocation only schedules a collection (`_Py_ScheduleGC` sets an eval-breaker bit); collection runs at polls | `Python/gc.c:2006`, `ceval_gil.c:1405` | Allocation is not reentry |
| 98 primitive rows, 300 helper rows, 3 transfer rows, 56 macros, 258 arms (21 observing) | `Python/register_ops/*.rop` | Most arms are graphs of guards, primitives and SysV helper calls: traceable as they stand |
| 131 of the 398 rows declare `runs_python` | same | Reentry is common; it needs a cheap protocol |
| Compiled copies of `Jump.Warm` run no warm-up event | `jit_stencils.c:249` | The baseline has no loop counter yet: v0 adds one |
| The redirect walk rewrites a waiting caller's `return_pc` to the switch word | `ceval.c`, `redirect_thread()` | An inlined return must guard the caller's continuation |
| A frame switch reads the target code's entries (`exec->jit_entries`) | `jit.c`, `publish()` | Exits find the baseline copy of any word at exit time |
| The leaf-IR models of 74 primitives survive in `rop_primitives.py`, tested by `test_ir_leaf` | `Tools/cases_generator/rop_primitives.py` | A Python model per primitive already exists for differential tests |
| `SsaArm` and the templates were deleted in J4 | STATUS, J4 | The tracer needs a new lowering from the families: the trace templates |

## 2. Scope of v0

### 2.1 What is traced

| | v0 | Later |
|---|---|---|
| Root traces | Loops: a trace starts at the target of a hot interruptible backedge (`Jump.Warm`) and must close there | Function-entry traces for hot non-loop code (v2, if measurements show a gap) |
| Calls | Exact Python calls and class calls (`Call.Exact`, `Call.BoundExact`, `Call.Init` with its `InitResult` shim) and their returns (`Return.Empty`, `Return.Ordinary`) inlined with **real frames**, depth at most 8 | Virtual frames (v1); `Call.PyGeneral`, property and `__getitem__` frames (v1); residual calls of non-inlined Python (v1) |
| Native calls | Arms that call C (`Call.BuiltinO`, `Call.Len`, `Call.ListAppend`, descriptors) are guards plus helper calls | — |
| Side traces | From hot exits; linked through the frame homes | Register-passing links (v1) |
| Nested loops | A recording that meets a loop header with a trace ends there and links to it | Unrolling short inner loops into the outer trace (v1) |
| Generators and coroutines | Not traced: a frame switch into or out of a generator ends recording | v2 |
| Exceptions | A raise leaves the trace through a raise exit; recording aborts on a raise | Traced handlers (v2) |
| Observed code | Never traced (it runs in the observing evaluator) | — |
| Free-threaded build | Tracing compiled out | v2 |

### 2.2 Tiering

```mermaid
flowchart LR
  I[Interpreter] -->|32 warm-up events| B[Baseline unit]
  B -->|backedge counter reaches T_loop| R[Recording evaluator]
  R -->|loop closes| C[Optimize and assemble]
  C -->|patch the backedge copy| T[Trace]
  B -->|patched backedge| T
  T -->|exit at word X| B
  T -->|exit, no unit| I
  T -->|exit counter reaches T_side| R
  R -->|abort| B
```

- **Interpreter to baseline**: unchanged (`_PyJit_Event`, 32 events).
- **Baseline to recording**: the baseline copy of each interruptible
  backedge decrements a counter that lives in its unit.  At zero it makes a
  cold call into the trace manager, which either enters an existing trace,
  starts recording, or does nothing (blacklisted, penalty, no memory).
- **Trace entry**: once a trace exists for a header, the backedge copy is
  patched to jump straight to the trace, as J3 diverts copies.  The
  interpreter never enters traces directly: a loop running in the
  interpreter reaches compiled code through the baseline's existing OSR at
  `Jump.Warm`.  A code the baseline declines (loop body over 256 KB) is not
  traced in v0.
- **Thresholds** (parameters, to be measured, not tuned per benchmark):
  `T_loop` = 500 backedges in baseline code, `T_side` = 20 exits.  For
  reference: LuaJIT counts 56 for loops (`hotloop`) and 10 for exits
  (`hotexit`); PyPy uses 1039 and 200 (`threshold`, `trace_eagerness`).
  The hot loops measured run 10^4 to 10^5 iterations per run, so the
  warm-up is amortized either way.

### 2.3 Aborts and blacklisting

LuaJIT's model, which is simple and proven: an abort charges a penalty to
the loop (a doubled, randomized threshold); after `N_abort` = 4 aborts the
loop is blacklisted, and the backedge copy is patched back to a plain jump.
A trace whose exits per entry exceed a bound and that cannot grow a side
trace (abort or blacklisted exit) is retired and its loop blacklisted.  A
blacklist entry lives in the code's trace table and dies with the code.

### 2.4 Modes

`PYTHON_TRACE=off|on|always`, honoured only with the baseline on.  `on`
is the default once v0 qualifies.  `always` is a test mode: thresholds of
1, every loop recorded on first sight, every exit with a side trace.  Two
stress modes for validation (§11): `exits` (every guard fails on a
pseudo-random schedule) and `deopt` (every snapshot point exits).

### 2.5 The path to v1

v1 adds, in order of expected value: loop peeling with invariant code
motion; dict, type and function watchers with a per-trace invalidation
flag, so facts survive calls; virtual frames (header stores sunk into
snapshots); arms that enter operator frames (`__add__`, `__sub__`) in
place, so they inline; allocation sinking for objects that die in the
loop (raytrace's vectors); register-passing side-trace links; residual calls
of non-inlined Python; unrolling of short inner loops.  Each is a separate
unit on the same IR.

## 3. Collecting traces

### 3.1 The recorder: a recording evaluator

`Python/ceval_recording.c` compiles `Python/ceval_evaluator.h` a third
time, with `IR_RECORDING` set, as `ceval_observing.c` does with
`IR_OBSERVING`.  The only difference is the dispatch macro: before the
tail call to the next arm it calls

```c
int _PyTrace_Record(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    _PyInstr *next_instr);   /* 0: go on; 1: leave recording */
```

and on 1 it tail-calls the normal evaluator's entry at `next_instr`, as an
evaluator switch does today.  The normal and observing evaluators are
unchanged, so the normal path pays nothing.

- **Entering.**  The trace manager's hot-loop call returns a verdict; on
  "record" the baseline copy tail-calls `_PyEval_EnterRecording(tstate,
  frame, header)`.  The recording thread's `tstate` holds the recorder.
- **Frames.**  Calls and returns in the same activation must stay in the
  recording evaluator.  Its own dispatch table is not enough for that.
  The outlined regions (CR's `outline` regions of `Call.Exact`,
  `Call.BoundExact` and `Return.Empty`, and GF's generator transfers) are
  compiled per evaluator under their own names (`IR_TAIL_ID`,
  `IR_OUTLINED_FN`), so the third compilation gets its own copies; but
  their exits leave for compiled code.  `close_dispatch` runs
  `IR_JIT_SWITCH()`, frame switches and rejoins read
  `_PyFrame_JitEntries(frame)` (`exec->jit_entries`) through
  `IR_JIT_ENTER`, `IR_JIT_REJOIN()` does the same, and `Jump.Warm`'s
  `ROP_JIT_WARM` runs `IR_JIT_EVENT_AT`.  Under `IR_OBSERVING` all of
  these are bound to nothing (`ceval_macros.h`: the
  `defined(_PY_JIT_SUPPORTED) && !IR_OBSERVING` blocks), and so must they
  be under `IR_RECORDING`, or a recorded callee's return would leave for
  its unit unrecorded.  The same goes for the normal-only symbols that
  `ceval_evaluator.h` guards with `!IR_OBSERVING`
  (`IR_OUTLINED_JIT_ENTRY`, `IR_OUTLINED_HOT_JIT_ENTRY`, the
  `_PyEval_Jit*` exits, `_PyEval_StartFrame`, `_PyEval_CloseParked`):
  they are emitted by the normal evaluator only.  U3 turns these gates
  into one predicate, "this evaluator hands frames to compiled code"
  (true only for the normal one), rather than adding `!IR_RECORDING` to
  each.  The evaluator-switch pair `IR_THIS_EVALUATOR` /
  `IR_OTHER_EVALUATOR` and `_PyEval_SwitchesLoop(frame, IR_OBSERVING)`
  are two-way today; the recording evaluator's "other" is the observing
  one, and any switch out of it ends recording.  A
  nested activation (C code that calls Python) starts in the normal
  evaluator and is not recorded; the helper that started it is an opaque
  call in the trace.
- **Observed code.**  A frame start in observed code switches evaluators;
  the recorder sees the switch word and aborts.
- **Leaving.**  On close or abort, the frame continues in the normal
  evaluator at the current word; its next backedge in baseline code enters
  the new trace.

Rejected:
- *Recording in the observing evaluator*: couples two modes, and slows
  observation with a recorder test per word.
- *A dispatch table read from the thread state*: one load on every normal
  dispatch.
- *Recording from baseline code* (a recording unit): a second recorder, and
  units would need recompiling to record.  The tiers87 plan already chose
  one recorder in the interpreter.

### 3.2 Record and emit in one pass

The recorder is also the trace builder, as in LuaJIT (`lj_record.c`
emits IR while it records each bytecode, with the live stack in hand) and
PyPy (the meta-interpreter executes jitcodes on concrete values while it
records operations).  Building later from a log would need every observed
object kept alive or summarized; building at once reads types, versions
and shapes while the language still owns the objects.

At each hook for word *w* the recorder:

1. **Finishes word w-1**: it reads the post-state (which edge was taken,
   from `next_instr`; whether the frame changed; the values the word
   defined) and settles the cases of w-1's effectful rows (below).
2. **Expands word w's arm** from its trace template (§8.2), walking the
   template's blocks with the operands' live values:
   - a *pure row* (no effects, or `reads` only) that comes before the
     arm's first effectful row is evaluated on the live values through its
     generated fold function, which decides branches, guards and cases
     inside the arm, and gives constants.  The hook runs before the arm, so
     it sees the state those rows read.  A read row after an effectful one
     (`redirect_status` after a call) is not evaluated: its case is settled
     at the next hook like an effectful row's;
   - a *feedback read* (`feedback(read(...))`) is evaluated now and its
     value becomes a constant: the recipe, the callee facts, the
     descriptor (§4.3);
   - a `guard` becomes a GUARD op carrying the row's `test(...)` facts;
   - a `cold` case becomes a GUARD that the trace expects to hold;
   - an effectful row becomes an SSA operation (a CALL of a helper, or a
     machine-lowered primitive).  It is not run again.  If it has several
     cases, the recorder settles which one ran at the next hook, from the
     edge taken (§7.4 makes the generator prove that this is always
     possible);
   - `publish` updates the recorder's slot map (§3.3) and emits the
     retirements as CLOSE ops;
   - an exit to the next word or a jump continues recording; `enter` and
     `return` of inlinable arms push or pop a recorder frame (§3.5).
3. **Checks the end conditions** (§3.6).

Adaptation is not recorded.  A generic arm's `adapt_before_use_*` macro
writes counters and installs arms; none of that is language-visible, so the
template takes the `run` path and drops the feedback writes.

**Trace-local specialization.**  When a word holds its family's generic
arm, the recorder runs the adaptation macro's *sample* on the live values
without its `install`, and expands the candidate arm whose guards hold for
those values.  The macro already states the family's admission order
(`adapt_before_use_add` tries `Add.Int`, `Add.Float`, `Add.Text`,
`Add.Extended`).  So a site that went generic because it sees ints in one
loop and floats in another gets the specialized arm in each loop's trace.
v0 does this for families whose samples are pure (numeric, comparison,
truth and branch families); families whose candidates need a recipe from a
specializer row that writes the entry (`GetAttr`, `Call`) keep the
installed arm in v0.

### 3.3 What is recorded per word

The recorder keeps, per inlined frame, a **slot map**: home → SSA value,
with a dirty bit (written in the trace and not yet stored).  A home read
for the first time in the trace becomes an HLOAD from the frame with a tag
guard (and a type guard for objects whose type the arm will test),
LuaJIT's `SLOAD` with type check.

| Item | Source | Becomes |
|---|---|---|
| Arm | the word's handler id | which template to expand |
| Operand homes | the generated homes view of the format | slot-map lookups or HLOADs |
| Operand values | the homes, live | concrete inputs to pure rows |
| Tag class of each value | the word (null, inline int, inline float, tagged index, object, immortal) | the value's kind and a tag guard at load |
| Type of an object | `ob_type`, live | exact-type fact if a builtin; type-version guard otherwise |
| Type version, shape, keys version | the arm's own guards, evaluated live | GUARDs with constant recipes |
| Feedback entries | the arm's declared feedback reads | constants |
| Constants | the code's constant image | SSA constants (the code keeps them alive) |
| Edge taken | `next_instr` at the next hook | settles cases; branch guards |
| Frame change | frame pointer at the next hook | inlined call or return; abort otherwise |
| Python ran during the word | the reentry epoch before and after | the reentry mode of the word's calls (§6.4) |

### 3.4 Branches

A branch word (`BranchTruth.*`, `TestBranch`, `ForIter` item or end,
`Compare` fused with a jump) becomes a GUARD on the recorded direction, as
TraceMonkey and LuaJIT do.  Its exit resumes before the branch word, which
is effect-free up to the decision (restart rule).

### 3.5 Calls and inlining

- **Inlined**: `Call.Exact`, `Call.BoundExact` and `Call.Init` into code
  that is not observed and not already on the inline stack, up to depth 8.
  The trace keeps the arm's guards (default eval frame, function version, argument
  count, frame space), pushes a **real frame** (header written, arguments
  moved, as `push_exact` does), and records the callee's words in the same
  recording evaluator.  The callee's `Resume.Poll` contributes its
  instrumentation check and poll test.  `Return.Empty` and
  `Return.Ordinary` pop it: the callee's locals are closed (each a
  possible release, §6.4), the value is delivered to the caller's
  destination, and the caller's continuation is guarded to be the expected
  word (a debugger redirect or a monitoring walk changes it).
  `Call.Init` allocates the instance (an allocation, with a raise point),
  pushes the static `__init__` cleanup frame and then the `__init__` frame;
  both are real frames, and `InitResult.Check` is an ordinary word of the
  shim's code.  It is in v0 because raytrace, chaos, go, deltablue and
  float construct objects inside their hot loops: without it those loops
  abort and the rest of v0 is never exercised on object-oriented code.
- **Not inlined, v0**: a call that would enter a Python frame through any
  other arm (`Call.Generic` entering, `Call.PyGeneral`, properties,
  `__getitem__` frames) ends recording with an abort.  v1 adds
  residual calls (PyPy's `call_assembler`, a nested entry to the callee's
  own trace or unit).
- **Recursion**: a call to a code already on the inline stack aborts.
  LuaJIT unrolls up- and down-recursion a bounded number of times; that
  waits for a measured need.
- **Opaque calls**: native callables and generic paths are helper calls
  with their declared effects; Python they run is not recorded.  This
  includes user operators reached through type slots: `a - b` on two
  `Vector`s runs `Binary.Generic`, whose helper calls `__sub__` in a nested
  activation.  In v0 that is an opaque call (and, since Python runs, a
  killing reentry, §6.4).  Arms that enter such frames in place would make
  them inlinable; that is family work for v1.

### 3.6 When recording ends

| Condition | Outcome |
|---|---|
| The root frame reaches the trace's header again at depth 0 | **Close**: loop trace, with phis for loop-carried homes |
| The header of another loop that has a trace, at depth 0 | **Close with a link**: the trace ends by entering that trace through the homes |
| The root frame returns, or an exception unwinds out of it | Abort |
| A raise in any recorded word | Abort |
| A frame switch into or out of a generator, coroutine or delegation chain | Abort |
| A call that enters Python but is not inlinable (§3.5), or recursion | Abort |
| An arm with no template (`observes`, transfer rows, `Wide` until it has one) | Abort |
| More than 2,000 recorded words or 8,000 SSA ops (LuaJIT: `maxrecord` 4000 IR instructions; PyPy: `trace_limit` 6000) | Abort |
| A monitoring change, a GIL drop request or a signal during recording | Abort at the next hook |
| Recording memory exhausted | Abort |

A side trace records the same way, starting at its parent exit's word with
its slot map seeded from the parent's snapshot (as SSA values loaded from
the homes the exit wrote), and ends when it reaches any loop header with a
trace (normally its parent's): it links there.

## 4. The trace IR

### 4.1 Form

A linear array of SSA instructions (LuaJIT's design: an array, references
by index, constants below a bias, instructions above), with:
- an **entry block**: HLOADs and their guards for the homes the loop reads
  before writing; these run once per entry;
- a `LOOP` marker; the loop body follows;
- `PHI`s at `LOOP` for loop-carried homes (entry value, backedge value);
- **snapshots** attached to guards and exits (§5.2).

Side traces are linear with no `LOOP`.

### 4.2 Operations

| Class | Operations | From |
|---|---|---|
| Constants | int, double, value word, static or immortal object, code (strong reference held by the trace), recipe fields | constants, feedback reads, folding |
| Homes | `HLOAD(frame, slot)`, `HSTORE(frame, slot, v)` (emitted only at flushes and exits) | slot map |
| Primitives | the primitive rows: tag tests, untag and tag (`int_scaled`, `from_int_scaled`, `number_as_double`, `float_word`), checked arithmetic (`add_checked_scaled`), double arithmetic, compares, field loads (`borrow_shape_slot`, list size and item), `is_object`, `as_object` | primitive rows; each has a fold function and a machine lowering |
| Helper calls | `CALL row(args)` with the row's declared effects, ownership (`borrows`, `spends`, owned results) and `ensures` facts | helper rows |
| Guards | `GUARD row(args) -> snapshot` | `guard`, `cold` cases, branch directions, recorded case choices |
| Ownership | `DUP v`, `CLOSE v` | `dup`, `acquire`, `publish ... retire` |
| Frames | `FPUSH code`, `FPOP` (v0 real frames) | `push_exact`, `Return.*` |
| Reentry | `FLUSH snapshot`, `EPOCH_GUARD snapshot` | §6.4 |
| Control | `LOOP`, `PHI`, `POLL_GUARD` (eval breaker), `LINK target`, `EXIT` | backedges, ends |

### 4.3 Value kinds

The PyValue encoding (`pyvalue.md`) gives the lattice directly:

| Kind | Bits | Counted | Machine form in a trace |
|---|---|---|---|
| NULL | 0 | no | constant |
| inline int | top bits `0xFFF8...` | no | GPR, as the word or as `Scaled51` (`word << 13`) |
| inline float | IEEE bits + 2^49 | no | XMM as a double; boxed back by one subtraction |
| tagged index | `0x0001` top | no | GPR as `i64` |
| immortal object | pointer with bit 0 set | no | GPR |
| object, exact builtin type T | pointer, bits 1..0 = 00 | yes, unless immortal | GPR, fact `exact<T>` |
| object, heap type with version V | pointer | yes | GPR, heap fact `type_version` |
| object, unknown | pointer | maybe | GPR |

Two consequences matter:
- **Inline numbers need no boxing or unboxing pass.**  An inline float is
  a double plus a constant offset; an inline int is a shifted word.  The
  optimizer keeps doubles in XMM registers across iterations and converts
  only at exits and at helper calls, where the conversion cannot fail.
  NaN results are boxed objects (`box_float`), so a float result carries a
  cold case that is a guard.  This is why nbody and spectral_norm can gain
  without allocation sinking.
- **Feedback is compile-time input.**  As in V8, where TurboFan reads the
  feedback vector while compiling and its map checks keep the code sound,
  a recipe read from feedback is a constant in the trace, and the guards
  on the object (type version, shape) keep the trace correct if the
  feedback later changes.  A guarded constant (a descriptor, a class
  value: `_PyValueGuarded`) may be used only where its guard's fact is
  live, which the rows already state with `requires(type_version(o, r))`.

### 4.4 Ownership

Each object value carries an ownership state, a refinement of the DSL's
`B` and `O`:

| State | Meaning | At an exit that stores it in a home |
|---|---|---|
| owned | the trace holds one count | stored as is |
| borrowed(k) | uncounted; keeper k (a home, a container slot, an anchor) holds it alive | DUP, then store |
| uncounted | inline number, NULL, immortal: no count exists | stored as is |

Refcount operations are explicit SSA ops (`DUP`, `CLOSE`) because the
families state them explicitly (`dup`, `acquire`, `publish ... retire`),
and their placement relative to effects is part of the semantics (a close
may run a finalizer).  The refcount pass (§9.1, pass 5) removes operations on
uncounted values and cancels pairs.  Cinder's HIR instead inserts
increfs and decrefs in a late pass from declared borrow and steal
behaviour; that suits a method compiler that builds SSA from bytecode
without explicit ownership, but our arms already state ownership, and the
DSL checker verifies it.  Rejected: Cinder-style late insertion (it would
discard verified information and re-derive it).

## 5. Guards

### 5.1 From DSL guards to trace guards

The families express every guard one of three ways:

1. `guard row(args) else miss`, where `row` is a boolean row with
   `test(facts)`: `both_inline_int` (`test(inline_int(a), inline_int(b))`),
   `instance_version` (`test(type_version(o, r))`),
   `function_version` (`test(exact<function>(fn))`, reads the entry's
   version);
2. a `cold` case of a row with cases (`add_checked_scaled`'s `overflow`,
   `events_pending`'s `pending`, `frame_unobserved`'s `observed`);
3. a branch or case that the trace specializes on (a branch word's
   direction, `list_step`'s `item` against `end`).

Each becomes `GUARD cond -> snapshot` in the trace.  Kinds 1 and 2 restart
the word: the snapshot is the state before the word, which the checker's
restart rule proves is the interpreter state (no action, no outstanding
owner, no home changed before any miss).  Kind 3 restarts the branch word,
which is effect-free up to its decision.  Guards *after* a reentrant
operation (§6.4) and guards on a helper's result resume after the word, at
its point.

On success a guard adds its row's `test(...)` facts, and an `ensures(...)`
on an edge adds its facts on that edge.  A later guard whose facts are
implied by live facts is removed.  The fact language, the implications and
the kills are the verifier's (`rop_verify.py`), shared as a generated
table so the tracer and the checker cannot disagree.

### 5.2 The guard kinds

| Kind | Example row (family) | v0 | v1 | Fact | Survives reentry |
|---|---|---|---|---|---|
| Tag: inline int, inline float, inline number, tagged index, object, NULL | `both_inline_int` (Add), `float_operands`, `is_object`, `cursor_is_index` | check | check | `inline_int`, `inline_float`, `inline_number`, `tagged_index`, `object`, `nonnull`, `present` | yes (value) |
| Exact builtin type | `exact_list_iter`, `both_exact_str`, `is_module`, `exact_range_iter` | check | check | `exact<T>` | yes: builtin types refuse `__class__` assignment |
| Type version (heap type) | `instance_version` (GetAttr), `class_current`, `method_version` | check | check, or watcher + epoch to hoist | `type_version(o, r)` | no (heap) |
| Inline values and shape | `valid_inline_values`, `shape_current` | check | check | `has_values(o)` | no (heap) |
| Function version | `function_version`, `method_version` (Call) | check | function watcher | `exact<function>` + version | no (`__code__` and defaults are mutable) |
| Code identity of an inlined callee | follows from the function version | — | — | constant code | yes |
| Global and builtin dict keys versions | the global-read rows (`Fb<Global>`: `globals_version`, `builtins_version`) | check | dict watcher; the value becomes a constant | dict keys version | no |
| Identity of a constant object | `PyValue_Is` against a trace constant (a static type, an immortal object) | check | check | value identity | yes, if the trace holds the constant |
| Length and bounds | `list_step` decomposed: index below `ob_size` | check | check, LICM where no write to list items | `in_bounds(i, o)` | no (heap) |
| Integer overflow | `add_checked_scaled` `cold overflow` | check (jo) | check | `inline_int` of the result | yes |
| Float NaN result | `float_word` `absent` | check | check | `inline_float` of the result | yes |
| Eval breaker (signals, GC, drop request, monitoring, loop switch) | `events_pending` (Jump.Warm, Resume.Poll) | check at every backedge and inlined frame start | same | — | — |
| Instrumentation current | `instrumentation_current` (Resume) | check per inlined call | code watcher | — | — |
| PEP 523 hook absent | `default_eval_frame` | check | interpreter watcher | — | — |
| Frame space and recursion budget | `frame_space`, `recursion_budget` | check per inlined call | check | — | — |
| Weakrefs absent on a bound method | `no_weakrefs` (Call.BoundExact) | check | check | — | — |
| Caller continuation after an inlined return | `deliver`'s returned head against the expected word | check | check | — | — |
| Branch direction | `BranchTruth.*`, `TestBranch`, fused compares | check | check | the tested fact on each side | yes |
| Recorded case of a pure row | `list_step` `item`, `poly_shape` `hit` | check | check | the case's facts | per fact |
| Reentry epoch | §6.4 | check after each reentrant operation | same, plus the trace's invalidation flag | — | — |
| Pending redirect | `redirect_status` after calls | check (the families already do) | same | — | — |
| Loop-carried kind | a phi whose backedge value lacks the entry guard's fact | check before the backedge | same | the phi's kind | — |

Watchers wait for v1 because v0 has no use for them that checks do not
serve: v0 does not hoist across calls (no LICM), and every fact a watcher
would protect is re-checked after reentry anyway.  CPython's tier 2 uses
dict and type watchers to fold globals to constants
(`optimizer_bytecodes.c`); PyPy uses quasi-immutable fields and
`guard_not_invalidated`; V8 records code dependencies (map stability,
prototype chains) and deoptimizes dependent code.  v1 adopts the PyPy form:
a watcher sets the trace's invalidation flag, and the check after each
reentrant operation tests it together with the epoch, so facts can survive
calls.

## 6. Recovering to the interpreter

### 6.1 The uniform stack

The frame's slots (`_PyInterpreterFrame.base`: locals, cells, free
variables, constant homes, then temporaries) are the only frame layout.
The interpreter, baseline copies and traces read and write the same homes;
`instr_ptr` and `return_pc` are the same fields.  A thread frame's slots
sit in the thread arena, and an exact call overlaps the caller's argument
temporaries with the callee's first locals (`call-and-frame-lifetimes.md`,
"Ordinary calls and returns").  So an inlined callee's homes are simply
higher slots of the same arena, as in LuaJIT, where a callee's `BASE` is
a slot above its caller's and snapshots address slots relative to the
trace's base.

Consequences:
- An exit writes homes and sets `instr_ptr`; it never converts a frame
  format.
- An exit in v0 never builds a frame, because inlined frames are real.
- The baseline needs nothing new to receive an exit: every word boundary
  of a baseline unit is an interpreter state already (tiers87).

### 6.2 Snapshots

A snapshot is the interpreter state at a resume point, as a delta from the
trace's view:

```
snapshot := resume (before word X | at site w, exception pending)
            frames:   [(frame depth, code, word)]           -- v0: all real
            homes:    [(depth, slot) -> ref, ownership]     -- dirty homes only
            releases: [ref]                                 -- owners to close after publishing
```

- *homes* lists only homes that are dirty at that point (written in the
  trace since the last flush); clean homes already hold the right value
  in memory.  LuaJIT likewise records only modified slots.
- *ownership* is owned, borrowed (DUP at exit) or uncounted (§4.4).
- *releases* lists owners the trace holds that the interpreter state does
  not: an owned value whose publication the optimizer delayed past the
  point, or a CLOSE it sank.  They are closed **after** the homes are
  written, which is the `publish ... retire` order: the frame is coherent
  when a finalizer runs.
- Snapshots are shared between guards with no intervening home write, and
  stored compactly (LuaJIT `SnapShot`/`SnapEntry`; PyPy shares resume data
  between guards).

**Where resume points sit.**  Before every word that holds a guard
(restart); before the successor of every word with a reentrant operation
(post-call); at the site of every raise edge.  The families' `point`
declarations give the shape of each post-word and raise state: which
homes are defined, kept and spent, the frame role and the exception role.
For a raise edge the snapshot uses the declared point (`Add.BoxFailed`:
keep `x`, `y`; `Add.OpFailed`: spent `y`, `x`).

### 6.3 Exits

| Exit | Snapshot | Resumes |
|---|---|---|
| Guard (restart; V8's eager deopt) | before word X = the guarded word | X, in the baseline unit if published, else the evaluator |
| Post-call (V8's lazy deopt: epoch changed, redirect pending, result guard after a call) | before word X = the successor; homes already flushed | X |
| Raise | the declared raise point; `instr_ptr` = site | the error routine (`_PyEval_JitProcessError`) at w |
| Link | before the target loop's header | the target trace's entry |
| Side trace | the exit's snapshot | the side trace (homes written first in v0) |

**The exit path.**  Each guard jumps to a small per-exit stub that loads
the exit number and jumps to one generic handler.  The handler saves every
GPR and XMM to an `ExitState` on the stack and calls

```c
const void *_PyTrace_Exit(PyThreadState *, _PyInterpreterFrame *,
                          _PyTrace *, uint32_t exit, ExitState *);
```

which reads the snapshot, writes each dirty home from its register or
spill slot (boxing inline numbers back into words, DUPing borrowed
values), sets `instr_ptr` (and the frame chain's current frame), closes
the snapshot's releases, bumps the exit's counter, and returns the target:
`exec->jit_entries[X]` if the code's unit is published, else the
evaluator's dispatch entry.  The stub restores the stack pointer and
tail-calls the target with `(tstate, frame, next_instr, word)` in the
evaluator's convention.  This is LuaJIT's `lj_snap_restore` path: slow,
general and correct, and hot exits become side traces rather than faster
exits.  A raise exit returns `_PyEval_JitProcessError` with the exception
already set by the failing helper.

**Ownership at exits is harder than it looks.**  Three things must agree:
the interpreter state the snapshot names, the counts the trace actually
holds, and the order of retirement.  The evidence:
- `publish [dst = z] retire [spent(y), spent(x), old(dst)] at Add.Done`
  writes the destination, then closes the operands and the old value, in
  that order.  A trace that keeps `z` in a register (delayed store) and
  elided the close of `old(dst)` because it was an inline int must, at an
  exit after this word, store `z` and close nothing; at an exit before
  this word, keep `old(dst)` in the home and not store `z`.  So snapshots
  are per point, not per word.
- `anchor_for_call` duplicates each *local* source before a call, because
  the called code can rebind the local; the anchors are released after
  (`retire [roots(a), ...]`).  The epoch speculation of §6.4 must not
  elide an anchor: the epoch is checked only after the call, and if the
  callee did run Python and rebind the local, the operand would have been
  freed while the helper was using it.  An anchor DUP may be elided only
  when the row's *declared* effects exclude `runs_python`, never on
  speculation.
- `retire_frame_empty` closes every local of a returning callee, each a
  possible release.  An exit in the middle of an inlined return is not a
  word boundary.  v0 therefore never puts a snapshot inside an inlined
  return: the return's closes all happen before its point, and a release
  inside it continues or exits after the return word as a whole (§6.4).

The IR verifier (§9.1, pass 10) checks, at every snapshot, that each home's
interpreter owner is reconstructible from the snapshot entry and that
every count the trace holds is either stored or listed in releases.

**Inlined frames in v1.**  When v1 sinks frame headers, a snapshot's
frame list carries, per inlined frame, its code, function, the caller's
return slot and continuation word.  The exit handler then writes the
headers bottom-up, links them and sets the thread's current frame before
it writes homes.  The arena space for the deepest inline level is reserved
at trace entry, so an exit cannot fail for lack of space; this follows the
rule that inlined frame storage is reserved before any irrevocable effect
(`jit-tracing-research-20261101.md`).  V8's deoptimizer and LuaJIT's
`lj_snap_restore` both rebuild frames this way, from the frame-state
translation and from snapshot frame links.

### 6.4 Reentry: publish, run, check the epoch

A *reentrant operation* is a helper whose effects include `runs_python`
or `polls`, or a CLOSE that may reach zero on an object whose destruction
may reenter (§7.1 refines `releases`).  Frame homes are memory in the
alias class `homes` (§7.1); callbacks need a coherent frame
(`call-and-frame-lifetimes.md`: "All callback phases publish a coherent
current frame, compact PC, code owner, valid homes and exception state").

The protocol has three steps:

1. **Publish.**  `FLUSH snap`: store every dirty home with its owner, set
   `instr_ptr` to the word's site.  For a call this is inline on the hot
   path.  For a CLOSE it is on the cold path only (the decrement reached
   zero).
2. **Run** the operation: the helper call, or the deallocator.
3. **Check.**  `EPOCH_GUARD snap'`: compare the thread's reentry epoch with
   its value before step 2.  The epoch is bumped by:
   - every activation of the evaluator entered from C (the driver,
     `ir_evaluate()`).  A trace reaches Python only through a C helper,
     and Python reached from C always starts an activation; Python-to-
     Python calls inside an activation do not bump it;
   - every reacquisition of the GIL (`take_gil()`: other threads may have
     run);
   - every type modification (`PyType_Modified`);
   - every write to a frame's homes from outside the evaluator: the PEP
     667 proxy's writes (`framelocalsproxy_setitem` in
     `Objects/frameobject.c`, which `update`, `setdefault`, `pop` and the
     merge reach, and its deletions) and any `PyFrame_*` or
     `PyUnstable_Frame*` C API that stores a local.  Native code can reach
     these without starting an activation (a C extension that sets
     `sys._getframe().f_locals[name]`), so without this bump the homes of
     a traced frame could change under an unchanged epoch.
     `PyFrame_LocalsToFast` is a no-op in this tree and needs nothing.

   If it is unchanged, no Python ran, no other thread ran, and no frame's
   homes were written from outside: homes are as flushed, and the trace
   continues.  If it changed, the
   trace exits after the word (`snap'`, the word's normal point), and since
   the frame was already published the exit only closes the trace's extra
   owners and dispatches.

What survives step 3 when the epoch is unchanged:
- frame homes and their forwarding (only Python, another thread, or a
  frame-locals write changes them, and each bumps the epoch);
- value facts;
- heap facts, except those killed by the operation's own declared
  `writes(class)`.  A generic native call declares `runs_python`, which
  covers all writes, so its heap facts die even when no Python ran; a
  deallocator that runs no Python writes only unreachable objects, so
  after a release all heap facts survive (the release contract, §7.3).

**Speculation choice per site.**  The recorder knows whether Python ran
during the word (§3.3).  If it did not, the site uses the epoch guard as
above (speculate that no Python runs; this is PyPy's
`guard_not_forced` after a residual call, and V8's lazy deoptimization
checks a code's validity on return).  If Python did run while recording
(a user `__add__`, a property getter, a `__eq__` in a dict lookup), an
epoch guard would exit every time, so the site instead **kills**: after
the operation the trace drops its slot map for all its frames (homes are reloaded from memory on next use, with guards), drops
heap facts, and goes on.  Releases always speculate: deallocators run
Python only for classes with `__del__` or weak references, which no hot
loop in the measured kernels has (§1.2).

**What the epoch costs on the normal path.**  One increment of a
thread-state counter per evaluator activation entered from C, per GIL
reacquisition, per `PyType_Modified` and per frame-locals write from
outside the evaluator; nothing per frame push, per call inside an
activation, or per word.  The increment sits in the driver's entry, which
already saves the caller's registers and sets up the activation, so it is
one store among dozens; GIL reacquisition and type modification are
rarer still.  The cost inside a trace is one load and compare after each
reentrant operation.  §12.4 measures both (U5).

**Why not exit at every reentrant release.**  Measured (§1.2): raytrace
and chaos release 1.4 last references to user objects, tuples, lists or
bound methods per loop iteration, 12,840 of raytrace's 20,238 in the
inlined `Return.Empty`.  An exit at each would end the trace every
iteration.  The cold path (flush, deallocate, epoch check, reload the
registers the call clobbered, rejoin) costs about what the interpreter's
own deallocation costs.

**Why not defer releases to the poll.**  Delayed finalization is
language-permitted (`lifetimes-and-language-semantics.md`), but the
interpreter would still need the frame published to run the deferred
releases, which is an exit per iteration again.

**Why an epoch and not "the type has no finalizer".**  Destroying a user
object releases its attributes, which can be of any type; the check would
have to follow the whole graph that dies.  The epoch observes what
happened instead of predicting it.

### 6.5 Exit counters, side traces, linking, invalidation

- **Counters.**  Each exit has a counter in its snapshot record, bumped by
  the exit handler.
- **Side traces (v0).**  At `T_side` exits the handler, instead of
  dispatching, starts recording at the exit's word in the recording
  evaluator, with the parent's exit as the side trace's origin.  When the
  side trace compiles, the exit stub is patched to jump to it.  In v0 the
  link goes through memory: the generic handler writes the homes first,
  and the side trace begins with HLOADs (with guards it can often prove
  away from the parent's facts, which it inherits as the facts of the
  snapshot's values).  LuaJIT passes the parent's registers and spill
  slots straight to the side trace (`asm_head_side`); that is v1.
- **Limits.**  At most 100 side traces per root (LuaJIT `maxside` 100) and
  a side-trace depth of 8.  An exit whose side trace aborts 4 times is
  blacklisted: it keeps exiting.
- **Nested loops.**  An inner loop's trace exits at the loop's end
  (`ForIter` end guard).  That exit becomes hot, and its side trace runs
  the rest of the outer iteration and links back to the inner trace at
  its header, forming a trace tree.  For nbody's 10- and 5-trip inner
  loops this keeps the whole outer loop in traces.
- **References.**  A v0 trace holds strong references only to the code
  objects it inlines; every other constant is static, immortal or kept by
  those codes' constants.  Functions, types and instances are guarded by
  version or kind, never held, so a trace adds no edge the collector would
  need to traverse and no cycle through code.
- **Invalidation (v0).**  All guards are checks, so no running trace can
  become unsound.  A trace is unlinked (its backedge copy restored, its
  side-trace stubs unpatched) when its root code dies, when any code it
  inlines becomes observed, when its unit is superseded (the new unit's
  backedge copy is patched afresh), or when it is retired for exiting too
  often.  Its memory is reclaimed by the baseline's departure-window
  protocol (J1): no thread may be inside it.
- **Invalidation (v1).**  Watchers set the trace's invalidation flag; the
  post-reentry check tests it; entries are unlinked at once.

## 7. Visible effects

### 7.1 The effect lattice, refined

The families declare effects from a closed set (`rop_catalog.Effect`):
`reads`, `writes`, `allocates`, `raises`, `releases`, `runs_python`,
`polls`, `switches_frame`.  The verifier covers `runs_python` over all
but `polls` and `switches_frame`, treats `releases`, `runs_python`,
`polls` and `switches_frame` as reentry, and kills heap facts at reentry
and writes.  The tracer needs two refinements:

1. **Alias classes on `reads` and `writes`.**  Without them every write
   kills every heap fact, and a store to one list item would kill a type
   version.  The closed set:

   | Class | Holds | Example writers |
   |---|---|---|
   | `homes` | frame slots | publish; any Python (f_locals) |
   | `type` | type versions, MRO, type dict | type modification only (`PyType_Modified`) |
   | `shape` | instance inline values' validity and shape, managed dict pointer | attribute store adding a slot, `__dict__` materialization |
   | `values` | instance value slots | attribute store into an existing slot |
   | `dict` | dict keys version and entries | dict stores, global stores |
   | `list` | list size and items | `list.append`, item stores, unpack-into-list |
   | `cell` | cell contents | cell stores |
   | `iter` | iterator state (range iterator fields) | `range_step` |
   | `thread` | eval breaker, current frame, recursion budget | frame push and pop, polls |
   | `feedback` | counters, entries, installed arms | adaptation (dropped in traces) |

   A row with `reads` or `writes` and no class means all classes, so the
   change is additive; the hot rows gain classes in unit U1.
2. **`releases` split by what dies.**  `releases on (x)` today means
   "closing x may run a finalizer".  The tracer distinguishes:
   - *uncounted*: x is an inline number, NULL or immortal: no operation;
   - *leaf*: x's exact type has a deallocator that frees no Python object
     and runs no Python (int, float, complex, str, bytes, extended with
     range and range iterator): a decrement and a direct call at zero, not
     reentry;
   - *reentrant*: anything else: a decrement, and at zero the reentry
     protocol of §6.4.

   The class is decided per value in the trace, from its facts.

### 7.2 Classification for the optimizer

| Effect | May reorder | May remove | May sink | Resume point | Kills |
|---|---|---|---|---|---|
| none (pure) | freely, after the guards whose facts it `requires` | if unused | yes | — | — |
| `reads(c)` | across anything that does not write c or reenter | if unused; CSE with an equal read | yes | — | — |
| `writes(c)` | not across reads or writes of c, reentry, or snapshots that name c's state (homes) | no (v0) | no (v0) | — | heap facts of c; forwarded loads of c |
| `allocates` | like `reads(nothing)`; not reentry (collection is only scheduled) | if unused (the object never escapes) | v1 (allocation sinking) | — | — |
| `raises` | not across other visible effects | no | no | a raise point | — |
| `releases`, leaf | yes, within the same word's publish | if its DUP pair cancels | yes | — | — |
| `releases`, reentrant | not across visible effects | if its DUP pair cancels | not past a snapshot in v0 | after the word (on the cold path) | with the epoch unchanged: nothing; else the trace exits |
| `runs_python` | never | no | no | after the word | homes (unless the epoch speculation holds), all heap facts |
| `polls` | — | — | — | before the word: a trace never polls; its poll guard exits and the interpreter polls | — |
| `switches_frame` | — | — | — | inlined calls and returns only; otherwise recording ends | — |

### 7.3 Particular effects

- **Decrefs that can run `__del__`.**  A CLOSE is a decrement plus a
  conditional destruction.  The decrement itself is invisible; only the
  destruction at zero is an effect, and only on the path where the count
  reaches zero.  The trace keeps the decrement where the arm has it, puts
  the destruction on a cold path, and applies §6.4 there.  The release
  contract the epoch relies on: *a destructor that runs no Python changes
  no object reachable from Python other than reference counts*.  The
  runtime's own types satisfy it; ported extensions are rebuilt and must
  (a validation mode audits it, §11).
- **Calls into unknown code.**  `runs_python`: flush before; after,
  epoch speculation or kill (§6.4).  The families already follow each such
  call with `redirect_status` (a debugger's line jump during the call);
  that becomes a guard to a redirect exit.
- **Descriptors, `__eq__`, `__hash__`.**  These hide inside helper rows
  that declare `runs_python` (generic attribute lookup, dict lookup with a
  non-str key, generic compare).  Rows for the exact-str dict lookup and
  for slot reads declare `reads` only; the trace benefits exactly where
  the families already distinguish the cases.
- **GC.**  Allocation schedules a collection; the collection runs at the
  next poll, which in a trace is a backedge or inlined frame start, and
  that poll exits.  So the collector never runs inside a trace body, and
  never sees a home that a trace has not published.  A cascade of
  deallocation inside a release is not a collection.
- **Feedback writes** (adaptation) are not language-visible and are
  dropped.
- **Line and instruction events** do not exist outside the observing
  evaluator; a monitoring change reaches the trace at its next poll
  (backedge or inlined frame start), which is the same switch point the
  interpreter has (OB: a change made mid straight-line code takes effect at
  the next switch point).

### 7.4 What the generator verifies for traces

- every arm has a template, or is declared untraceable with a reason
  (`observes`, transfer rows);
- **trace determinability**: every row with several cases inside a
  traceable arm is pure (the recorder evaluates it), or has a `cold` case
  (a guard), or its cases lead to exits the recorder can tell apart (`ok`
  to `next`, `err` to `raise`);
- every primitive used in a template has a fold function and a machine
  lowering, or a callable out-of-line copy;
- every alias class named in `reads`/`writes` is in the catalog;
- every `leaf` type in the release list has a deallocator declared leaf
  (a C-side static table, checked against the catalog).

## 8. The DSL refactoring

### 8.1 What the families must state, and what they already state

| Needed by the tracer | Today | Change |
|---|---|---|
| Blocks as SSA templates | arms and macros are typed block graphs with single assignment (`rop_model.Graph`) | none; the generator serializes them |
| Guards as declarations with facts | `test(...)` on boolean rows; `guard ... else miss` | none |
| Result facts | `ensures(edge.fact(...))` | none |
| Ownership | `B`/`O`, `dup`, `acquire`, `publish ... retire`, `borrows`, `spends` | none |
| Resume states | `point` declarations, 206 of them | none |
| Effects | `effects(...)`, closed | alias classes on reads/writes (§7.1); `releases` keeps its meaning, the tracer refines per value |
| Primitive semantics the tracer can fold | C bodies of primitive rows; Python models in `rop_primitives.py` for the old leaf subset | every primitive row binds a fold function (its C body, compiled out of line) and a machine lowering or out-of-line call |
| Visible internals of hot helpers | `list_step`, `tuple_step`, `range_step`, `push_exact`, `retire_frame_empty`, `deliver`, the `admitted_*` readers are opaque C | restate the hot ones as macros over primitives (§8.3) |
| Which helpers may be called from traces | `c SYMBOL as CONVENTION` | the 3 `transfer` rows are not callable; all SysV conventions are |

The `.rop` language changes are small: an alias-class argument on
`reads`/`writes` (`effects(reads(list), writes(values))`), a `trace`
clause on an arm when it must be refused (`trace(no: "reason")`), and new
primitive rows.  The generator gains one product, the trace templates,
and one table, the primitive fold and lowering table.

### 8.2 The trace templates

For each arm the generator prints a compact, read-only template, PyPy's
jitcode idea applied to our families:

```
template Add.Int_TLL
  operands: dst=A:temp  x=B:local  y=C:local
  b0:  v0 = use x ; v1 = use y
       guard both_inline_int(v0, v1)            facts inline_int(v0), inline_int(v1)
       v2 = int_scaled(v0) ; v3 = int_scaled(v1)
       case add_checked_scaled(v2, v3): fits(s) -> b1(s) ; cold overflow(w) -> b2(w)
  b1(s): v4 = from_int_scaled(s)                facts inline_int(v4)
       goto b3(v4)
  b2(w): case box_i64(w): ok(z) -> b3(z) ; err(e) -> raise Add.BoxFailed
  b3(z): publish dst=z ; retire spent(y), spent(x), old(dst) ; point Add.Done
       exit next
```

Each instruction names a row by id, its operands (operand fields, block
parameters, earlier values), the facts it adds, and its cases with their
targets.  The C trace builder walks the template with live values; the
same walker in an *evaluation mode* runs a template concretely (pure rows
through their fold functions, helpers through their C bodies, publishes
into a scratch frame).  That evaluation mode is the differential test of
§11: every traceable arm, template against interpreter arm, on generated
operand values.  It is the rir90 plan's freeze recommendation 3 ("run the
pilot's SSA in a test evaluator") made permanent.

Rejected: *generated C recorder functions per arm* (about 250 functions
of generated C that each emit IR): faster recording, but a second printed
form of every arm, and harder to run concretely for tests.  Recording cost
is amortized over the trace's life.

### 8.3 Helpers to decompose

The trace optimizer can only see what the templates expose.  These rows
sit in the kernels' hot loops and hide a load, a bounds test or a branch
the optimizer needs; each becomes a macro over primitives, so the
interpreter's arm, the stencil and the template all come from the new
macro.  Per-arm instruction changes in the interpreter are recorded, not
gated.

| Row | Today | As a macro over |
|---|---|---|
| `list_step(it, c)` | C: bounds test, item load, dup, next cursor | `list_size`, `untag_index`, `lt`, `list_item_borrow`, `dup`, `tag_index` |
| `tuple_step` | C | `tuple_size`, `tuple_item_borrow`, as above |
| `range_step` | C: reads and writes the iterator | `range_len`, `range_next` (reads/writes `iter`), `from_i64` with a cold box |
| `admitted_shape`, `admitted_instance_slot`, `admitted_recipe` | C readers of the entry | feedback-field reads (`fb_read(entry.f)`), which the recorder folds |
| `push_exact` | C: frame header, argument moves | `frame_reserve`, header stores, `move_args` (a bounded `each` over the arguments, unrolled per site) |
| `retire_frame_empty` | C: closes the locals, pops | `each` local: `close`, then `frame_pop` |
| `deliver` | C: return slot store, returns the caller's head | `home_exchange` in the caller, `load_return_pc` |
| `events_pending` | C: one load and a test | `load(thread.eval_breaker)`, `test_mask` |

The criterion: decompose a helper when a hot loop in the measured kernels
runs it and its body is a handful of loads, tests and stores; leave it a
call otherwise (dict operations, string building, generic protocols).

### 8.4 How the verifier checks it

- The template is printed from the same checked graph the C arm comes
  from, so it inherits the restart, publish, ownership and fact proofs.
- The new rules of §7.4.
- Each primitive's fold function is its C body; its machine lowering is
  tested against that body on generated values (the old `test_ir_leaf`
  method), as GOAL.md requires for hand-written lowering.
- Alias classes: the checker refuses a row whose C evidence names a write
  outside its declared classes when the row is reviewed; the classes of a
  helper are part of its `evidence(contract: ...)` text and its review.

### 8.5 Worked examples

The four examples below show the arm as written, then the trace IR the
recorder emits for one recorded execution, before optimization.  Notation:
`%n` SSA values, `[snap k]` snapshots.

#### `Add.Int` (member TLL: temporary destination, local operands)

```
arm Add.Int inline over(locals: TLL, TTL; rest) ...
  entry():
    let l:B = use(x); let r:B = use(y);
    guard both_inline_int(l, r) else miss;
    let a = int_scaled(l); let b = int_scaled(r);
    call add_checked_scaled(a, b) { fits -> Fits(); overflow -> Overflow(); }
  Fits(s): goto Finish(from_int_scaled(s));
  Overflow(full): call box_i64(full) { ok -> Finish(); err -> Failed(); }
  Finish(z): publish [dst = z] retire [spent(y), spent(x), old(dst)] at Add.Done;
```

Recorded with `x` = 5, `y` = 7 (both inline), the destination's old value
an inline int:

```
%1 = HLOAD f0.x                 ; first use in the trace
     GUARD inline_int(%1) [snap 0: before this word]
%2 = HLOAD f0.y
     GUARD inline_int(%2) [snap 0]
     GUARD both_inline_int(%1, %2) [snap 0]   ; removed: implied
%3 = int_scaled %1
%4 = int_scaled %2
%5 = add_checked_scaled.fits %3, %4 [snap 0]  ; cold overflow: a guard (jo)
%6 = from_int_scaled %5                       ; fact inline_int(%6)
     slot f0.dst := %6 (dirty)                ; publish: no store
     CLOSE old(dst)                           ; removed: inline int, uncounted
     ; spent(x), spent(y): locals, nothing to retire
```

After optimization the loop body holds `shl`, `shl`, `add`, `jo`, `shr`,
`or` (or just the scaled sum, carried to the next numeric consumer), and no
memory access: the home is written only at exits.

#### `GetAttr.Shape` (member TL: temporary destination, local receiver)

```
arm GetAttr.Shape inline over(locals: TL; rest) ...
  entry(): call admitted_shape(fb, name) { hit -> Check(); absent -> Miss(); }
  Check(r): let v = use(obj); guard is_object(v) else miss;
    let o = as_object(v);
    guard instance_version(o, r) else miss;
    guard shape_current(o, r) else miss;
    let result:O = dup(borrow_shape_slot(o, r));
    publish [dst = result] retire [spent(obj), old(dst)] at GetAttr.Done;
```

`admitted_shape` reads feedback only: the recorder evaluates it and folds
the recipe `r` = {type_version 1234, shape 3, offset 2} into constants.

```
%1 = HLOAD f0.self
     GUARD object(%1) [snap 1]
%2 = as_object %1
%3 = load_type_version %2                ; reads(type)
     GUARD eq(%3, 1234) [snap 1]          ; fact type_version(%2, r)
%4 = load_shape %2                       ; reads(shape)
     GUARD eq(%4, 3) [snap 1]             ; fact has_values(%2)
%5 = load_value_slot %2, 2               ; reads(values); requires the two facts
     GUARD inline_float(%5) [snap 1]      ; recorded: an inline float
%6 = DUP %5                              ; removed: uncounted
     slot f0.dst := %6 (dirty)
     CLOSE old(dst)                      ; per its kind
```

The `inline_float` guard is the trace's own: the arm does not test the
slot's kind, but the consumer will, and testing at the load turns the DUP
and the later CLOSE into nothing (TraceMonkey's type-specialized loads).
It restarts the word like the arm's own guards: nothing visible has
happened before it.  With the receiver loop-invariant and no write to
`type` or `shape` in the loop, v1's LICM hoists the two version guards out
of the loop; in v0 they are re-checked each iteration (two loads, two
compares).

#### `Call.Exact`, inlined

```
arm Call.Exact split ...
  entry() outline:
    guard default_eval_frame(thread) else miss;
    guard function_version(use(fn), fb) else miss;
    guard exact_positional(frame, args, fb) else miss;
    guard frame_space(thread, fb) else miss;
    let c:NewFrame = push_exact(thread, frame, fn, args, fb);
    exit enter(c) resume Call.Returned;
```

Recorded calling `eval_A(i, j)` (spectral_norm):

```
%10 = HLOAD f0.fn_tmp                         ; or forwarded from the GetGlobal
      GUARD default_eval_frame [snap 3]        ; v1: interpreter watcher
      GUARD exact<function>(%10), func_version(%10) == 77 [snap 3]
      GUARD exact_positional ; folded: the entry says 2 args, no self
      GUARD frame_space(thread, 0x60) [snap 3]
%11 = FPUSH code=eval_A, func=%10, args=f0.tmp+1..+2   ; real frame (v0)
      ; recorder frame f1: slots f1.i, f1.j alias f0.tmp+1, f0.tmp+2
      ; callee's Resume.Poll:
      GUARD instrumentation_current(eval_A) [snap 4: before f1's Resume]
      POLL_GUARD eval_breaker [snap 4]
      ... the body of eval_A, from its own templates ...
      ; Return.Empty:
%20 = <the return value>                       ; an inline float
      CLOSE f1.i ; CLOSE f1.j                  ; removed: inline ints
      FPOP f1
%21 = load_return_pc f0
      GUARD eq(%21, f0.next_word) [snap 5: before f0's next word]
      slot f0.dst := %20 (dirty)
```

The function version guard keeps the callee's code constant, so the
recorder inlines its templates.  `FPUSH` and `FPOP` write and clear the
header in v0 (about ten stores and the arena pointer); v1 sinks them into
snapshots, so an inlined call costs its guards only.

#### `ForIter.List`, after decomposing `list_step`

```
arm ForIter.List inline ...
  entry():
    let r:B = use(pair.receiver);
    guard exact_list_iter(r) else miss;
    call list_step(r, use(pair.cursor)) { item -> Item(); end -> Exhausted(); }
  Item(iv:O, nc:O):
    publish [item = iv, pair.cursor = nc] retire [old(item), old(pair.cursor)] at ForIter.Stepped;
    exit next();
  Exhausted(ev:O): publish [] retire [spent(pair), owned(ev)] at ForIter.Exhausted;
    exit branch(done);
```

With `list_step` as a macro (`list_size`, `untag_index`, `lt`,
`list_item_borrow`, `dup`, `tag_index`), recorded on an item path:

```
; entry block (once per entry)
%1 = HLOAD f0.pair.receiver
     GUARD exact<list>(%1) [snap 6]         ; value fact: hoisted to the entry
%2 = HLOAD f0.pair.cursor
     GUARD tagged_index(%2) [snap 6]
LOOP
%3 = PHI %2, %9                              ; the cursor, loop-carried
%4 = untag_index %3
%5 = list_size %1                            ; reads(list)
     GUARD lt(%4, %5) [snap 6]               ; recorded case: item; fact in_bounds
%6 = list_item_borrow %1, %4                 ; reads(list); borrowed(keeper: list %1)
     GUARD object(%6), type_version(...) ... ; as the body's consumers need
%7 = DUP %6                                  ; owned item
     slot f0.item := %7 (dirty)
     CLOSE old(item)                         ; the previous iteration's item
%8 = add %4, 1
%9 = tag_index %8
     slot f0.pair.cursor := %9 (dirty)       ; old cursor: an index, uncounted
... loop body ...
```

The `end` case is the loop exit; its guard restarts the `ForIter` word in
baseline code, which runs the exhaustion (closing the pair, branching to
`done`).  `DUP %7` and the next iteration's `CLOSE old(item)` form a pair
across the backedge; v0 keeps both (an increment and a decrement with a
zero test), v1 can cancel them when nothing in the body writes `list` or
reenters (CPython 3.14's borrowed loop variables do this in the
interpreter).

## 9. Compile passes and the backend

### 9.1 The pipeline

| # | Pass | v0 | Notes |
|---|---|---|---|
| 1 | Recording to SSA, with on-the-fly folding | yes | LuaJIT folds and CSEs as it emits (`lj_opt_fold.c`); we do the same through a fold engine keyed by row id, using the fold functions for constant inputs |
| 2 | Slot forwarding (load and store forwarding over homes) | yes | the slot map is the forwarding: an HLOAD only for the first read; HSTORE only at flushes and exits; reentry kills (§6.4) |
| 3 | Guard elimination by facts | yes | facts from `test`/`ensures`, killed by alias class and reentry; the verifier's implication table |
| 4 | Constant folding and CSE of pure and read rows | yes | reads CSE only within one alias-class epoch |
| 5 | Refcount elision | yes | (a) no op on uncounted values; (b) DUP/CLOSE pairs on a value whose keeper is not written (by class) or released, and with no reentry, between them; (c) exits restore owners (§6.3) |
| 6 | Dead code elimination | yes | keeps guards, effects, and everything a snapshot references |
| 7 | Loop peeling and invariant code motion | v1 | LuaJIT's copy-substitution (`lj_opt_loop.c`): emit the body twice, CSE the second against the first; invariant guards and loads then sit in the first copy |
| 8 | Allocation sinking | v1 | LuaJIT `lj_opt_sink.c`, PyPy virtuals: objects that do not escape the loop are not allocated; snapshots carry their fields; exits materialize them |
| 9 | Register allocation | yes | linear scan over the linear trace; snapshot references keep values live; phis at `LOOP` constrain the backedge |
| 10 | IR verifier | yes | ownership at every snapshot (§6.3), facts used by removed guards are live, no reentry between a DUP-elided borrow and its use |
| 11 | Code generation | yes | direct x86-64 (§9.3) |

Range analysis, narrowing (LuaJIT `lj_opt_narrow.c`), store sinking into
the heap and dead store elimination wait for evidence.

### 9.2 Unboxing

No pass: the recorder emits the scaled and double forms because the
templates already compute in them (`int_scaled`, `number_as_double`), and
the boxing primitives (`from_int_scaled`, `float_word`) are cheap pure
operations that DCE removes when their only users are other numeric
operations.  A double that must enter a home at an exit or a helper's
argument is converted there; the conversion of a non-NaN double cannot
fail.  Integers outside the inline range are boxed objects, reached only
through the cold overflow guard.

### 9.3 Backend: a direct x86-64 emitter

- **Register allocation.**  LuaJIT allocates registers backwards in one
  pass while emitting machine code backwards, which ties allocation to
  snapshots and exits naturally (`lj_asm.c`).  v0 does a forward linear
  scan over the SSA order with interval ends from the last use or the last
  snapshot reference, which is simpler to debug; the loop's phis get their
  backedge moves at the loop end.  Doubles go to XMM registers, the rest to
  GPRs.  `rbp` is reserved (the evaluators keep the driver's frame there).
- **Callee-saved registers depend on `Py_IR_TAIL_CC`.**  The trace is
  entered and left by tail calls in the evaluator's convention
  (`Python/ceval_tail.h`), and that convention has three forms:

  | Compiler | `Py_IR_TAIL_CC` | rbx, r12-r15 at a tail-call boundary | Trace |
  |---|---|---|---|
  | clang | `preserve_none` | scratch | uses them freely |
  | GCC on x86-64 with the attribute | `no_callee_saved_registers` | scratch | uses them freely |
  | any other | empty: plain SysV | must hold the driver's values | saves the ones it uses at entry, restores them in every exit stub, link and side-trace jump before the tail call; or avoids them |

  The golden's build is the second row: gcc 15.2 reports
  `__has_attribute(no_callee_saved_registers)`, and in `rir90-release`
  `ir_tail_close_dispatch` writes rbx, r12, r13 and r14 without saving
  them; only the driver, `ir_evaluate()`, saves its caller's registers,
  once per activation.  The emitter must not assume this: it takes the
  convention as a generated build constant, and in the third row it
  saves.  The save costs one push and one pop per register used, per
  trace entry and per exit or link, never per iteration, because the loop
  runs inside the trace.  `rbp` is never used in any row.
- **Calls.**  Helpers are called with the SysV convention, through the
  baseline's support image and PLT when out of rel32 reach.  A call
  clobbers the caller-saved registers; values live across it are spilled
  or kept in callee-saved registers, which the trace may use between entry
  and exit (after saving them, in the plain SysV form).
- **Entry and exit.**  A trace is entered by a tail call (`jmp`) from a
  baseline backedge copy with `(tstate, frame, next_instr, word)` in the
  argument registers; its prologue reserves a spill area below the
  driver's frame and records it in its FDE.  It leaves only through exit
  stubs, links and side traces, each of which restores the stack pointer
  and tail-calls.
- **Code memory, unwind, perf map.**  The baseline's (`jit_memory.c`,
  `_PyJitUnwind_Register`, the perf map), so gdb, faulthandler and perf
  see traces as they see units.
- **Primitive lowerings.**  v0 lowers about 30 primitives: the tag tests,
  `int_scaled`/`from_int_scaled`, checked add, subtract and multiply,
  double add, subtract, multiply, divide and compare, `number_as_double`,
  `float_word`, field loads, `untag_index`/`tag_index`, compares, DUP and
  CLOSE.  Every other primitive is called out of line through a generated
  copy of its C body.

Rejected:
- **Copy-and-patch over micro-op stencils generated from the DSL.**  It
  would reuse the baseline's machinery, but stencils fix their operands in
  memory or in a convention's registers, so values cannot stay in
  registers across operations without a variant per register assignment.
  Upstream's tier-2 JIT has this shape and gains little over its
  interpreter.  Keeping loop values in registers is the point of v0.
- **LLVM or another external backend.**  Build dependency and compile
  latency, and the measured build uses one GCC configuration.
- **Whole-arm stencils in traces.**  A trace of arm copies is the baseline
  again, with exits.
- **Backward allocation as LuaJIT does.**  Better code with less work, but
  a second unfamiliar idiom; a candidate for v1 if the forward allocator's
  code is poor.

## 10. Integration

### 10.1 Entering traces

- **From baseline code**: the patched backedge copy of the loop's
  `Jump.Warm` (and of a side trace's link target) jumps to the trace's
  entry.  The trace's entry block loads and guards the homes it needs; a
  failing entry guard exits to the loop header word in the baseline.
- **From the interpreter**: not directly.  A loop running in the
  interpreter reaches the baseline at `Jump.Warm` (existing OSR), whose
  next backedge enters the trace.
- **The counter.**  The baseline copy of `Jump.Warm` gains a counter hole
  bound to a per-backedge word in its unit, and a cold call at zero.  The
  `.rop` text of `Jump.Warm` does not change: the stencil binding of its
  warm-up row differs from the interpreter's, as `IR_JIT_EVENT_AT` already
  does (`jit_stencils.c:249`).  The row's declaration is extended to say
  so.

### 10.2 Exits into either tier

An exit's target is read at exit time: `exec->jit_entries[X]` when the
code's newest unit is published, else the evaluator's dispatch at `X`.  A
trace does not depend on a particular unit; superseded units do not
invalidate it.  A word whose arm the specializer changed since recording
is not a problem: the trace carries its own copy of the old arm's
semantics, guarded, and resumes at the word whatever arm it now holds.

### 10.3 Observation (design B)

- Observed code never runs in the normal evaluator, so it is never
  recorded and never runs a trace.
- When a code becomes observed, every trace that has it as root or inlines
  it is unlinked.
- A trace that is running when monitoring turns on: the change sets the
  eval breaker (`_PY_EVAL_LOOP_SWITCH_BIT` from the redirect walk), and the
  trace exits at its next backedge or inlined frame start, at a word, where
  the interpreter switches evaluators.  An inlined callee's return guards
  its caller's continuation, so a caller whose `return_pc` the walk sent to
  the switch word exits there.
- The normal path pays nothing: traces live behind the baseline's
  backedge copies, and the recording evaluator is a separate compilation.

### 10.4 Generators, exceptions, free threading

- **Generators** (v0): a frame switch into or out of a generator ends
  recording.  A loop inside a generator's own code is traceable if it
  does not yield.  The generators kernel is unaffected.  Why not v0:
  generator frames live in the generator object, not the arena, so the
  uniform-stack argument does not hold for them as it stands.
- **Exceptions** (v0): recording aborts on a raise; a trace leaves by a
  raise exit with the declared point's state, and the existing unwinder
  runs.  A `try` whose body does not raise is traced; its handler is not.
- **Free threading** (v0): tracing is compiled out under
  `Py_GIL_DISABLED`.  The profile qualifies GIL builds only
  (`runtime-architecture.md`), and the epoch argument (§6.4) assumes
  another thread runs only when this one drops the GIL.  This is a
  whole-tier position, not a dropped lock in a port: every arm a trace
  copies keeps its locks, because the templates are the arms.

## 11. Validation

| Check | What it catches | When |
|---|---|---|
| Template evaluation against the interpreter arm, every traceable arm, generated operands (values of every tag class, objects of each recorded type) | a template that disagrees with its arm | every generator change (U1) |
| Primitive lowerings against their C bodies on generated values | a wrong machine lowering | every backend change (U5) |
| Differential runs: each kernel and the smoke set with `PYTHON_TRACE=off` and `always`, comparing outputs | wrong traces | every unit from U3 |
| `PYTHON_TRACE=exits`: every guard fails on a pseudo-random schedule (seeded) | wrong snapshots and owners at exits | every unit from U5 |
| `PYTHON_TRACE=deopt`: exit at every snapshot point | the same, exhaustively for the traced paths | U5, U6 |
| Exit fuzzing: a fuzzer of loop bodies (types switching mid-loop, lists mutated by callees, `__del__` and weakref callbacks in loops, `f_locals` writes from Python callbacks, `f_locals` writes from native code that starts no activation (a test extension doing `PyObject_SetItem` on `sys._getframe(n).f_locals` from a leaf C call in the loop), `sys.settrace` turned on mid-loop) | reentry and invalidation errors | U5, U6 |
| Release-contract audit (assert builds): after each speculated release, recheck every live heap fact the trace relies on | a deallocator that changes reachable state | U5 on |
| Refleak runs (`-R 3:3`) of the trace tests and the suites' loop-heavy modules | ownership errors at exits | U5, U6 |
| Full suites, release and assert, `PYTHON_TRACE=on` and `always`, JIT `on` | everything | at each wave join |

The full suites gate the join (release and assert, `on` and `always`),
with the regrtest timeouts of the standing rules.  The smoke set gates each
unit.  Timing is recorded, not gated.

## 12. Plan

### 12.1 v0 units

| Unit | Goal | Size | Expected effect |
|---|---|---|---|
| **U1** DSL and generator for traces | alias classes on `reads`/`writes`; the `trace(no: ...)` clause; fold functions and the lowering table for primitive rows; the trace templates; the template evaluator and its differential test over every traceable arm; the verifier rules of §7.4 | L (Opus design, Sonnet rows) | none at run time |
| **U2** Decompose hot helpers | the rows of §8.3 as macros over primitives; interpreter and stencils regenerated; per-arm instruction deltas recorded | M (Sonnet) | interpreter about neutral |
| **U3** Recorder | `ceval_recording.c`; entry from a baseline counter; the template walker emitting SSA with live values; trace-local specialization for pure-sample families; aborts, penalties, blacklisting; IR dumps (`-X trace_dump`) | L (Opus) | none (recording cost at warm-up only) |
| **U4** Optimizer and snapshots | passes 2-6 and 10 of §9.1; snapshots with ownership; the release split | L (Opus) | none until U5 |
| **U5** Backend and exits | the emitter and linear scan; exit stubs and the generic handler; entry by patched backedge copies; the reentry protocol and the epoch; trace lifetime and unlinking; the `exits` and `deopt` modes | L (Opus) | first gains: loops without calls |
| **U6** Calls and side traces | inlined `Call.Exact`/`Call.BoundExact`/`Call.Init`/`Return.*` with real frames; side traces from hot exits linked through homes; nested-loop linking | M-L (Opus) | gains on call-carrying and branchy loops |

Sizes: M is about 4-8 agent-hours, L about 8-16; both are guesses.
Opus is used for U1's design and for U3-U6, which are design-critical;
U1's row work and U2 suit Sonnet.  At most two Opus units at once:
U1 and U3 can start together (U3 needs U1's templates only at its end);
U2 runs alongside; U4 follows U3; U5 follows U4; U6 follows U5.

### 12.2 Expected effect per kernel (v0 against the interpreter)

These are estimates from the profile in §1, not measurements; the error is
large.

| Kernel | v0 | Why | v1 |
|---|---|---|---|
| nbody | 0.3-0.6 | float arithmetic on inline words in registers; inner loops of 10 and 5 trips kept in a trace tree by side traces; unpacking of lists and tuples via decomposed steps | peeling, register-passing links |
| spectral_norm | 0.4-0.7 | one inlined exact call per iteration, inline ints and floats; `enumerate` stays a helper call | virtual frames remove the frame push |
| float | 0.7-0.9 | all three loops trace once `Call.Init` is inlined; `sin`, `cos` and `sqrt` stay helper calls; `__slots__` reads and stores of inline floats | virtual frames for the `__init__` and method frames |
| richards | 0.8-1.0 | 4 Python starts and 10 branches per iteration: inlining and side traces carry it; attribute traffic stays | watchers keep facts across calls; LICM |
| raytrace | 0.95-1.05 | 7.8 Python starts per iteration, many of them vector operators run by `Binary.Generic` in nested activations (opaque, killing reentries); 1.4 object deaths per iteration on the cold release path | arms that enter operator frames in place, then allocation sinking and virtual frames: the main gain |
| chaos | 0.95-1.05 | as raytrace; inner range loops | as raytrace |
| go | 0.95-1.05 | branchy (16% biased), 20 hot loops | side-trace register links, LICM |
| deltablue | 0.9-1.0 | short loop bodies (7 instructions) with calls | virtual frames |
| generators | 1.0 | not traced | v2 |

### 12.3 Risks

| Risk | Evidence | Mitigation |
|---|---|---|
| Exits dominate on branchy loops | richards 37%, go 16% of branch events at biased sites | side traces in v0 (U6); exit-rate blacklisting bounds the loss |
| The release cold path is slower than estimated | 1.4 reentrant releases per iteration on raytrace and chaos | measure the cold path in U5; v1 sinking removes most of them |
| The release contract is broken by some deallocator | not observed; extensions are ported by us | the audit mode; a type flag to mark a type reentrant-always |
| Ownership errors at exits | §6.3 | the IR verifier, `exits`/`deopt` modes, refleak runs |
| Recording overhead or abort storms at warm-up | unknown | penalties and blacklisting; record warm-up cost separately (cold against warm time) |
| Code size of traces and side traces | unknown | limits of §6.5; count bytes per kernel |
| The template walker is too slow to record | unknown; recording runs once per trace | measure records per second in U3 |
| Real-frame inlining costs too much on call-heavy loops | J5/CR: a call and return takes about 249 instructions interpreted | measure the inlined call's cost in U6; virtual frames in v1 |

### 12.4 What to measure first

1. **The share of hot loops that are traceable** as the arms stand: in
   U3, before any compiling, record every hot loop of the 29 kernels and
   count closes, aborts by cause, trace lengths and inline depths.  This
   decides whether v0's abort list (generic Python calls, generators,
   recursion) is too strict.
2. **Exits per iteration by cause** with recording-only traces replayed
   against live execution (a guard-only check mode): how often each guard
   would fail, before the backend exists.
3. **The release cold path's cost** and how often the epoch changes, on
   raytrace and chaos (U5).
4. **The cost of an inlined real-frame call** against the interpreter's
   249 instructions per call and return (U6).
5. **The epoch's cost on the normal path** (U5): counts of epoch bumps
   per kernel by source (activations from C, GIL reacquisitions,
   `PyType_Modified`, frame-locals writes), and the instruction count of
   the driver's entry with and without the increment, with tracing off.
   The expectation is no measurable change; nothing is added per frame
   push.
6. Cold against warm time for every kernel, with tracing on, at each join,
   as the standing measurement rules ask.

## 13. Prior art used

| System | What this design takes |
|---|---|
| LuaJIT | record-and-emit; slot-based snapshots of modified slots only; the generic exit handler; side traces from hot exits and trace trees for nested loops; hot counters, penalties and blacklisting; on-the-fly folding; later, copy-substitution peeling and allocation sinking |
| PyPy | recording by walking the interpreter's own semantic code (jitcodes) with concrete values; guards with resume data shared between guards; `guard_not_forced` after residual calls (our epoch guard); `guard_not_invalidated` and quasi-immutables (our v1 watchers); virtuals (v1) |
| V8 | feedback as compile-time input with checks keeping code sound; FrameState and translations (our snapshots); eager deopts before an operation and lazy deopts after a call; code dependencies (v1 watchers); Sparkplug's baseline as the exit target |
| TraceMonkey | type-specialized traces with guards at loads; trace trees for nested loops; blacklisting of loops that abort |
| HotSpot | uncommon traps as the model for guards that leave optimized code for the interpreter at a bytecode with a rebuilt frame |
| CPython tier 2 | traces of micro-operations with side exits and warm exits; watchers for globals and types; and, as a warning, a hand-written abstract interpreter (`optimizer_bytecodes.c`) that restates every operation, which declared facts replace here; a copy-and-patch backend that keeps values in memory |
| Cinder | refcount insertion from declared borrow and steal behaviour (considered, §4.4) |

Where this page describes another system from memory rather than from its
source, the detail (parameter values, file names) may be off; the
decisions do not depend on those details.
