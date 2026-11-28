# Tracing JIT v0: design

Unit TV, 2026-11-28, revision 3.  Design only: no product code.  Source
read: the rir90 tree at `1b22f7f63c7` (`pyjit/golden`).  Rev 3 rebuilds
the design on DR's decisions (`dsl-ir-design` rev 2, `R/dr/design.md`).
The reader knows compilers.  This page states decisions, reasons and
rejected alternatives, and marks what is uncertain.  Statements about V8
and PyPy come from memory of their designs and are marked *(memory)*
where a detail matters.

## Changes from rev 2

**The user's comments.**  Root numbered three of the eight (1, 7 and
8).  The other five are named here by their anchor.

| Comment (anchor) | Question | Rev 3 answer | Where |
|---|---|---|---|
| 1 (§3.1, "Entering") | Is this the best design?  What does V8 do?  How do traces relate to the method JIT? | Recording moves into the observing evaluator: one more test in its existing per-word check, as upstream's dual dispatch does (gh-139109).  Recording produces a path log; the trace is compiled afterwards from IR words, templates, per-word feedback and the log, which is V8's input (bytecode plus feedback) plus a path.  Traces are built from the same `.rop` source as the baseline, never from its stencils.  The baseline gives an entry counter and exit targets. | §3.1-§3.3, §10.1, §10.2 |
| 7 (§4.1, the IR's form) | Aren't getattr and setattr instructions critical, to lift hidden-class and slot lookups? | Yes, as field operations: `LOADF`, `STOREF` and `ALLOC` keyed on declared field ids, plus guards over them.  Generic attribute access is one opaque leaf.  §8.5 works a `self.x += 1` loop and raytrace's Vector temporaries through CSE, guard elimination, store-to-load forwarding and v1 allocation sinking. | §4.2, §8.5 |
| 8 (§3.5, "Recursion ... aborts") | Are we holding on this for complexity? | Mostly yes, and the abort list was too broad.  All 25 frame-entering sites now inline by one rule.  Recursion, calls deeper than 8 and callees that aborted become **residual calls** in v0.  A sample of the 29 kernels backs this (§1.4). | §3.5, §1.4 |
| §8.3, helpers to decompose | Many helpers are opaque; should the DSL change, or move to an embedded Python DSL? | DR D7 and D8: helpers are visible macros by default, and opaque leaves are declared.  The parsed language stays, extended with layouts, field operations, `alloc` and `each`, plus a reference evaluator.  The tracer's helper-decomposition unit is gone (absorbed by M7). | §8.1, §8.3 |
| §5.1, three guard forms | Unify them? | DR D6: one speculation construct.  The trace has one `GUARD` kind, whose resume class the verifier has already labelled. | §5 |
| §1.2, object deaths | Finalization and GC add complexity; model them explicitly? | DR D3: Python never runs inside a release.  The release epoch, `EPOCH_GUARD`, the leaf/reentrant split and the kill mode are deleted.  A CLOSE is a decrement plus a cold C call. | §1.2, §6.4, §7 |
| §1.2, range deaths join the leaf list | Model allocation so the right thing is easy? | DR D4: declared layouts with destructor classes, and `alloc` with initialising stores.  These feed allocation sinking (v1) and the cost model, not correctness. | §4.2, §7.1, §8.5 |
| §1.2, `f_locals` writes | Is writing a running frame's locals ever useful?  Make it read-only? | DR D1 option P: a write to a waiting frame parks the old owner and marks the frame `disturbed`.  Anchors and the frame-locals epoch are gone.  Traces test `disturbed` after each opaque call.  Option R (read-only) would remove that test and about 100 lines of parking code, at the cost of 17 upstream tests and one pdb case. | §6.4 |

**Root's reviews.**  Rev 2's fixes stay: the tail-calling convention in
§9.3, and FLUSH before calls.  The rev 2 additions on the frame-locals
epoch and the JIT gates of a recording evaluator are no longer needed.
D1 parks writes and D3 queues finalizers, and recording now runs in the
observing evaluator, which never hands frames to compiled code.

**Mechanisms removed**: the release epoch and `EPOCH_GUARD`, the
speculate-or-kill choice per site, the leaf/reentrant release split and
leaf list, anchors, redirect guards after calls, the hand-written alias
classes, the recording evaluator, record-and-emit, the helper
decomposition unit (U2), and `HLOAD`/`HSTORE`/`FPUSH`/`FPOP` as separate
operation kinds.

**Mechanisms added**:
- the recording bit in the observing evaluator, and the path log with
  case trails;
- the log-to-SSA compiler;
- field operations;
- the `disturbed` guard;
- residual calls with a C-stack guard;
- the one inlining rule for frame-entering sites;
- a finalizer-queue check on the zero path of CLOSE.

## 0. Summary

The v0 tracing JIT records hot loops as path logs, compiles them to
x86-64 through SSA, and exits into the baseline JIT or the interpreter at
a word.  Five decisions shape it:

1. **Recording is a mode of the observing evaluator, and it writes a
   path log.**
   - The observing evaluator already tests every word for observation.
     A recording bit joins that test, so the normal evaluator does not
     change.
   - For each word, the hook logs the word, the edge taken, frame
     changes, and the tag class, type version and shape of the operands
     the arm's guards test.  A few leaf cases are logged by the arm
     itself, in the observing compilation only.
   - The trace compiler expands each word's template, which the
     generator prints from the arm's `.rop` graph.  It settles every
     case from the log, the edge and the per-word feedback, which it
     reads as constants.
   - This is V8's input (bytecode plus feedback) with a path added, and
     the shape upstream CPython moved to in gh-139109.
2. **The trace IR is one level of SSA over declared fields.**
   - Operations: `LOADF`/`STOREF`/`ALLOC` on field ids (frame homes are
     `Frame.slots`), primitive rows, calls to declared leaves, one
     `GUARD` kind, `DUP`/`CLOSE`, `ENTER`/`LEAVE`, and loop control.
   - Visible helpers are expanded, so hidden-class checks, slot loads,
     list steps and frame pushes are ordinary loads, stores and guards
     that CSE, forwarding and v1's allocation sinking act on.
3. **Exits restore the frame slots from snapshots.**
   - The slots are the one stack all tiers share.
   - A guard resumes before its word when the verifier labelled its edge
     restartable.  Otherwise it resumes at the word's declared point, or
     at a raise point with the exception pending.
   - One generic C handler writes the homes, with the right ownership.
   - Inlined frames are real in v0, and virtual in v1, as allocation
     sinking of `ALLOC Frame`.
4. **Effects come from declarations, and only calls into Python are
   reentry.**
   - Alias classes are fields.
   - A CLOSE never runs Python (D3).  A queued finalizer makes the trace
     leave at the word's point, where the interpreter drains it.
   - Before an opaque `runs_python` call the trace flushes its dirty
     homes.  Homes survive the call (D1); a parked `f_locals` write sets
     `disturbed`, which the trace tests.  Heap facts die at the call in
     v0, and watchers keep them in v1.
   - Python that v0 does not inline runs as a residual call in a nested
     activation.
5. **The backend is a direct x86-64 emitter.**  It uses linear-scan
   allocation and machine lowerings only for the closed primitive
   catalog, and shares the baseline's code memory, support image, unwind
   registration and entry tables.

v0 has eight units (§12).  Four start now, before DR's migration
reaches layouts: the recording hook and log, the counter and trace
manager, the backend scaffolding, and log replay.  Templates and the
optimizer start after M6, and inlining after M7.

Expected v0 effect:
- large on nbody and spectral_norm;
- some on float, fannkuch, richards, deltablue and go;
- about neutral on raytrace and chaos, whose operator dunders stay
  opaque calls until those arms enter frames in place;
- none on generators.

## 1. Evidence gathered for this design

All measurements are on `rir90-release` (`3.16.0a1+dev`, gcc 15.2; §1.1-§1.2 at
`09079f91568`, §1.4 at `1b22f7f63c7`), single process, `nice`, CPUs 3-5.  Scripts were scratch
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
  trace that ends at a call is useless there: v0 must inline Python calls.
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
  leave the trace every iteration.  Rev 2 answered with a release epoch;
  rev 3 needs none, because after D3 no release runs Python (§6.4).
- No class in these kernels defines `__del__`, and none creates weak
  references.  So the queue check on CLOSE's zero path (§6.4) never
  exits on them.
- range and range_iterator deaths are inner loops ending.  Rev 2 put
  them on a hand-kept leaf list.  Under DR D4 a layout declares its
  destructor class (`RangeIter ... dealloc leaf`), and the generator
  checks it against the layout's fields.  After D3 the class sets only
  the cost, not correctness.
- Floats and small ints cost no refcount traffic at all: they are inline
  words (`pyvalue.md`).  nbody, spectral_norm and float need no allocation
  sinking to gain.

### 1.3 The code facts the design rests on

| Fact | Where | Consequence |
|---|---|---|
| A miss restarts the word: the checker refuses a miss after any action, with any owner outstanding, or with a home changed | `rop_verify.py`, rule `restart` | Every DSL guard is a safe trace guard that resumes before its word |
| Each normal and raise edge of an arm ends at a declared `point`: frame role, pc role, exception role, kept, spent and defined homes (206 points) | `point` declarations, `Program.exit_points` | These are the snapshot shapes of post-word and raise exits |
| Heap facts (`type_version`, `has_values`, `in_bounds`) die at writes and reentry; value facts live as long as the value | `rop_verify.py`, `HEAP_FACTS`, `KILLS`, `REENTRY`; after M6, kills derived from each fact's field definition (DR §3.2) | The optimizer's fact lattice is defined and checked once, for every tier |
| Allocation only schedules a collection (`_Py_ScheduleGC` sets an eval-breaker bit); collection runs at polls | `Python/gc.c:2006`, `ceval_gil.c:1405` | Allocation is not reentry |
| 98 primitive rows, 300 helper rows, 3 transfer rows, 56 macros, 258 arms (21 observing) | `Python/register_ops/*.rop` | Most arms are graphs of guards, primitives and SysV helper calls; after M7-M8, 141 helpers are visible macros and 159 stay leaves (DR §3.4) |
| 131 of the 398 rows declare `runs_python` | same | After D3 these are the only reentry; the protocol is FLUSH, the call, the `disturbed` guard |
| The observing evaluator tests every word (`_PyFrame_Observed`) and binds every hand-off to compiled code to nothing | `ceval_macros.h` `DISPATCH()`, the `!IR_OBSERVING` blocks | Recording can live there at no cost to the normal path (§3.1) |
| 25 `exit enter(` sites: guards, a `push_*` that returns a `NewFrame`, `exit enter` | `calls.rop`, `getattr.rop`, `items.rop`, `iteration.rop`, `suspend.rop` | One inlining rule covers every frame entry (§3.5) |
| Compiled copies of `Jump.Warm` run no warm-up event | `jit_stencils.c:249` | The baseline has no loop counter yet: v0 adds one |
| The monitoring walk rewrites a waiting caller's `return_pc` to the switch word | `ceval.c`, `redirect_thread()` | An inlined return must guard the caller's continuation (debugger jumps of waiting callers go, D2; this walk stays) |
| A frame switch reads the target code's entries (`exec->jit_entries`) | `jit.c`, `publish()` | Exits find the baseline copy of any word at exit time |
| The leaf-IR models of 74 primitives survive in `rop_primitives.py`, tested by `test_ir_leaf` | `Tools/cases_generator/rop_primitives.py` | A Python model per primitive already exists for differential tests |
| `SsaArm` and the templates were deleted in J4 | STATUS, J4 | The tracer needs a new lowering from the families: the trace templates |

### 1.4 Where the time sits relative to hot loops (rev 3)

**Method.**
- A SIGPROF sampler at 1 ms ran in-process over five `run(loops)` calls
  per kernel, after one warm call, for all 29 kernels at `run.py`'s loop
  counts and variants.
- A loop counts as hot if it took 50 or more backedges in the warm call
  (`sys.monitoring` JUMP events).
- Each sample walks outward from the innermost Python frame to the first
  frame in a hot loop.
- Each frame boundary on that walk is classified by the caller's
  instruction at `f_lasti`, outermost first, which is the order in which
  recording meets them.

**Limits.**
- Python runs signal handlers only at polls, so samples are biased toward
  backedges and frame starts.
- C time is charged to the Python frame that polls next.
- A Python function called from C through a plain `CALL` (a `sorted` key)
  counts as inlinable.
- Trace length limits are not modelled; inline depth is capped at 8.

**Columns.**
- *Covered* means the sample is in a hot loop, or under one through
  plain calls (rev 2's rule).
- *Generic entry*: `CALL_KW`, `CALL_FUNCTION_EX`, or a property,
  `__getattr__` or `__getitem__` frame.
- *Recursion*: a callee's code is already between the loop frame and
  itself.
- *Operator dunder*: `__add__` and similar, run by `Binary.Generic` in a
  nested activation.
- *Repeated*: any code that appears twice on the stack, wherever it sits.

| Kernel | Samples | Covered | Recursion | Generic entry | Operator dunder | Generator | No hot loop | Repeated |
|---|---|---|---|---|---|---|---|---|
| richards | 350 | 1.00 | 0 | 0 | 0 | 0 | 0 | 0 |
| go | 598 | 0.85 | 0.09 | 0.07 | 0 | 0 | 0 | 0.15 |
| nbody | 283 | 1.00 | 0 | 0 | 0 | 0 | 0 | 0 |
| float | 232 | 0.97 | 0 | 0 | 0 | 0 | 0.03 | 0 |
| spectral_norm | 254 | 1.00 | 0 | 0 | 0 | 0 | 0 | 0 |
| raytrace | 1340 | 0.69 | 0.03 | 0.04 | 0.24 | 0 | 0 | 0.26 |
| deltablue | 512 | 0.99 | 0 | 0 | 0 | 0 | 0.01 | 0 |
| chaos | 529 | 0.95 | 0 | 0 | 0.05 | 0 | 0.01 | 0 |
| nqueens | 515 | 0.64 | 0 | 0 | 0 | 0.36 | 0 | 0 |
| fannkuch | 1953 | 1.00 | 0 | 0 | 0 | 0 | 0 | 0 |
| generators | 276 | 0.43 | 0 | 0 | 0 | 0.57 | 0 | 0.57 |
| comprehensions | 607 | 0.88 | 0 | 0 | 0 | 0.12 | 0 | 0 |
| coroutines | 490 | 0 | 0 | 0 | 0 | 0 | 1.00 | 1.00 |
| unpack_sequence | 536 | 1.00 | 0 | 0 | 0 | 0 | 0 | 0 |
| deepcopy | 532 | 0.84 | 0.02 | 0.14 | 0 | 0 | 0 | 0.65 |
| deepcopy_reduce | 429 | 0.44 | 0 | 0.56 | 0 | 0 | 0 | 0.40 |
| deepcopy_memo | 776 | 1.00 | 0 | 0 | 0 | 0 | 0 | 0.96 |
| json_dumps | 536 | 0.23 | 0 | 0.77 | 0 | 0 | 0 | 0 |
| json_loads | 547 | 0.16 | 0 | 0.84 | 0 | 0 | 0 | 0 |
| pickle | 554 | 1.00 | 0 | 0 | 0 | 0 | 0 | 0 |
| unpickle | 518 | 1.00 | 0 | 0 | 0 | 0 | 0 | 0 |
| regex_compile | 972 | 0.78 | 0.04 | 0.06 | 0.04 | 0.06 | 0 | 0.38 |
| logging_format | 489 | 0.46 | 0 | 0.53 | 0 | 0 | 0 | 0 |
| logging_silent | 315 | 1.00 | 0 | 0 | 0 | 0 | 0 | 0 |
| logging_simple | 365 | 0.44 | 0 | 0.55 | 0 | 0 | 0.01 | 0 |
| xml_etree_generate | 588 | 0.35 | 0.63 | 0 | 0 | 0 | 0.02 | 0.66 |
| xml_etree_iterparse | 514 | 0.92 | 0 | 0 | 0 | 0 | 0.08 | 0 |
| xml_etree_parse | 448 | 0.04 | 0.17 | 0 | 0 | 0 | 0.80 | 0.17 |
| xml_etree_process | 446 | 0.34 | 0.65 | 0 | 0 | 0 | 0.01 | 0.79 |
| **mean of 29** | | **0.70** | **0.06** | **0.12** | **0.01** | **0.04** | **0.07** | **0.21** |

What follows:
- **Generic entries are the largest gap, at 0.12.**  They are keyword
  and star calls on the way from a loop to the work, in json, logging
  and deepcopy.  The one inlining rule of §3.5 covers them.  In json and
  logging most of the time below is C, so the gain is smaller than the
  share.
- **Recursion below a hot loop is 0.06.**  Most of it is ElementTree's
  Python serializer (`_serialize_xml` recurses inside its loop over
  children), plus go, regex_compile and raytrace.  Residual calls cover
  it (§3.5).
- **Recursion above the loop frame needs no support.**  deepcopy_memo is
  0.96 repeated and fully covered, because each level runs its own hot
  loop.
- **No hot loop is 0.07.**  It is coroutines (recursive async code,
  which is out with generators) and C parser time in xml_etree_parse.
  Function-entry traces would gain almost nothing on this set, so they
  wait.
- **A residual call costs about 430 instructions more than an in-place
  call.**
  - `perf stat` per loop iteration, differenced over 1M and 3M
    iterations, with the JIT in its default mode:
    - a direct Python call: 379 instructions;
    - `operator.call` to builtin `abs`: 412;
    - `operator.call` to a Python function, which starts a nested
      activation: 844.
  - That is far cheaper than losing the loop to an abort.

## 2. Scope of v0

### 2.1 What is traced

| | v0 | Later |
|---|---|---|
| Root traces | Loops: a trace starts at the target of a hot interruptible backedge (`Jump.Warm`) and must close there | Function-entry traces for hot non-loop code (v2, if measurements show a gap; §1.4 finds 0.07 of samples outside hot loops) |
| Calls | Every site that enters a frame in place (the 25 `exit enter(` sites: exact, bound, class, keyword, star and generic calls, properties, `__getattribute__`, `__getitem__`, generic iteration) and the `Return.*` arms, inlined by one rule with **real frames**, depth at most 8.  **Residual calls** (a nested activation) for recursion, depth over 8, and callees whose inlining aborted | Virtual frames (v1); recursion unrolled a bounded number of times, if measured worthwhile |
| Native calls | Arms that call C (`Call.BuiltinO`, `Call.Len`, `Call.ListAppend`, descriptors) are guards plus leaf calls | — |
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
  B -->|backedge counter reaches T_loop| R[Observing evaluator, recording a path log]
  R -->|loop closes| C[Compile from the log]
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
  starts recording (sets the recording bit and resumes the frame in the
  observing evaluator), or does nothing (blacklisted, penalty, no memory).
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
loop (raytrace's vectors); register-passing side-trace links; unrolling
of short inner loops.  Each is a separate
unit on the same IR.

## 3. Collecting traces

### 3.1 Where recording runs: the observing evaluator

Recording is a mode of the observing evaluator.  The facts it rests on
(`ceval_macros.h`, `ceval_evaluator.h`, `pycore_interpframe.h`):

- **The test already exists.**  The observing evaluator's `DISPATCH()`
  tests every word:
  `if (opcode != IR_H_SWITCH && _PyFrame_Observed(frame, next_instr))
  JUMP_TO_LABEL(observe_word)`.  Rev 3 adds one thread-state bit to that
  test.  `observe_word` calls the recorder when the bit is set, then goes
  on with the word as usual.  The normal evaluator does not change.
- **It never leaves for compiled code.**  Every macro that hands a frame
  to a unit (`IR_JIT_SWITCH`, `IR_JIT_ENTER`, `IR_JIT_REJOIN`,
  `IR_JIT_EVENT_AT`) is already bound to nothing under `IR_OBSERVING`.
  So a recorded frame, its callees and their returns stay in the
  recorder's evaluator.
- **It runs the same arms.**  Its arms are compiled from the same `.rop`
  graphs.  The differences are in the evaluator:
  - `IR_PUBLISH_IP_ENTRY`;
  - `_PyRop_StartSkips` returning false, so `Resume` runs rather than
    being skipped;
  - observer completions, used only where a tool observes the word.

  The trace is compiled from templates, not from this machine code, so
  none of this reaches a trace.
- **What changes:**
  - `_PyEval_SwitchesLoop` keeps the frames of the *recording activation*
    in the observing evaluator while the bit is set.  A nested activation
    started from C runs normally and is not recorded.
  - Closing or aborting a recording clears the bit, and the frame goes
    back to the normal evaluator at its next switch word, or at once by
    tail-calling `_PyEval_EnterNormal` from `observe_word`.
  - Code that a tool observes is never recorded.
- **Cost**: one extra load and OR per word in monitored execution, which
  the user ranks second.  T1 measures it.

Upstream CPython landed on the same shape.  In gh-139109 (commit
`4fa80ce74c6`, 2025-11-14), the tail-calling interpreter swaps to a
second dispatch table, whose entries go through `TRACE_RECORD` and then
the normal handler; upstream calls this *dual dispatch*.  Their commit
message says "the actual cost of tracing is only a function call and
writes to memory", and that with the JIT disabled the normal interpreter
does not slow down.  In our build the observing evaluator is the second
table, already compiled.

Rejected:
- **A third compilation of the evaluator** (rev 2): about 370 KB of text
  (`ceval_normal.o` is 378 KB and `ceval_observing.o` 371 KB), its
  compile time, and a third set of JIT gates, to save one test per word
  in monitored code.
- **A dispatch table read from the thread state** in the normal
  evaluator: a load on every normal dispatch.  Our tables are static
  arrays referenced by address.
- **Recording from baseline code** (a recording unit): a second
  recorder, and units would need recompiling to record.

### 3.2 What recording produces: the path log

Recording does not build the trace.  It writes a compact path log, and
the trace compiler (§3.3) builds the trace from the log afterwards.

A log entry per word:

| Field | Source at the hook | Used for |
|---|---|---|
| word index, arm id | `next_instr`, the word's handler | which template to expand; the compiler refuses an entry whose word now holds a different arm |
| edge | the next entry's word | branch directions, `list_step`'s item or end, settling cases |
| frame event | the frame pointer against the previous entry's | enter (with the callee's code and function version), return, or none |
| operand facts | for each operand that the arm's guards test: the tag class; for an object, `ob_type`, the type version and, where the arm has a shape guard, `InlineValues.shape` | the facts that settle guards; type-specialized loads |
| case trail | written by the arm itself, only in the observing compilation (below) | leaf cases that the edge and facts cannot recover |

**Case trails.**  Most cases inside an arm can be recovered from the
edge, the facts or the feedback (§3.3).  For a leaf with several non-raise
cases whose outcome leaves no trace in either, the generator emits
`IR_LOG_CASE(k)` at each case edge.  The macro expands to nothing in the
normal evaluator, and to a test of the recording bit plus a log write in
the observing one.  The normal path pays nothing.

The log is bounded: 2,000 entries, a few tens of bytes each.  It lives in
the thread state while recording runs.

Rejected: **record and emit** (rev 2, LuaJIT's `lj_record.c`).  It runs
the SSA builder inside the evaluator's hook and ties the front end to
live execution.  With a log, the front end can be tested on saved logs
without running programs.  Aborts and cuts become compile-time choices
made with the whole path in view.  And the same front end serves a
method tier, with a CFG in place of the path.

### 3.3 Compiling from the log

The trace compiler runs right after recording, synchronously, under the
GIL.  It walks the log and expands each word's template (§8.2) with
abstract values, keeping a slot map (`Frame.slots` → SSA value, with a
dirty bit) per inlined frame.  The first read of a home becomes a
`LOADF Frame.slots[k]` with a guard on the logged tag class, as LuaJIT's
`SLOAD` with a type check.

How each kind of row is settled:

| Row or edge | Settled by |
|---|---|
| tag tests (`both_inline_int`, `is_object`) | the logged tag classes |
| type, shape and version guards (`type_is`, `shape_is`, `function_version`) | the logged type version and shape, and the feedback recipe |
| feedback readers (`admitted_shape`, `admitted_*`, `poly_shape`) | the feedback, read now as constants; the recipe the arm used is the one installed, since the log records the arm id |
| bounds and branch directions (`list_step`, `BranchTruth.*`) | the edge |
| cold cases (overflow, NaN) | the next entry's tag class of the destination: expected when it matches the likely case |
| leaf cases not recoverable otherwise | the case trail |
| `each` with a constant bound | unrolled (cap 16) |
| visible macros | expanded in place |

Every edge not taken becomes a `GUARD` (§5).  DR's §3.5 turns this into a
generator rule: every edge must be recoverable from {logged facts, edge,
feedback}, or covered by a case trail, or declared `cold` (§7.4).

**Trace-local specialization.**  When a word held its family's generic
arm, the compiler can expand instead the candidate arm whose guards the
logged facts satisfy, in the admission order the family's adaptation
macro states (`Add.Int`, `Add.Float`, `Add.Text`).  v0 does this for
families whose admission tests are tag tests (numeric, comparison, truth
and branch families).

Adaptation is never compiled: feedback writes are not language-visible.

**Replay.**  A test can save a log with `-X trace_log`, then compile it
again, perturbed (edges flipped, kinds changed), against the same
process state.  The exit fuzzer and the compiler's unit tests use this
(§11).  Replay across processes is not a goal.

### 3.4 Branches

A branch word becomes a `GUARD` on the logged edge, as TraceMonkey and
LuaJIT do.  The edge is restartable (the branch is effect-free up to its
decision), so its exit resumes before the branch word.

### 3.5 Calls: inlining, residual calls, opaque calls

**Inlined: every site that enters a frame in place, by one rule.**
- The 25 `exit enter(` sites cover the `Call`, `CallKw` and `CallEx`
  families, `GetAttr.Property`, `GetattributeOverridden` and `Generic`,
  `GetItem.Getitem` and `Generic`, and `ForIter.Generic`, among others.
- After M7 and M8 each site has one form: guards, a `push_*` macro that
  is an `ALLOC Frame` in the thread's arena with initialising stores (and
  binding leaves for keywords and star arguments), then `exit enter`.
- The compiler expands it, emits `ENTER`, and goes on with the callee's
  entries from the log.
- The callee is fixed by a function-version guard.  The version comes
  from feedback at exact sites, from D9's generic-site feedback at
  `Call.Generic` and `CallKw.Generic`, or from the log's frame event.
- `Return.*` arms are visible:
  - closes of the callee's locals (never reentrant, D3);
  - a `STOREF` of the caller's destination slot;
  - `LEAVE`;
  - a guard that the caller's continuation is the expected word, because
    the monitoring walk can still rewrite a waiting caller's
    `return_pc`.
- The inline depth is at most 8.
- The generator and observed arms (`ForIter.Gen`, `Send.*`,
  `Call.Generator`, `*.Observed`) are excluded.

**Residual calls (v0)**, PyPy's `call_assembler` *(memory)*.  A call
that would enter Python but is not inlined becomes a call of the leaf
`_PyTrace_CallResidual(fn, args)`, which goes through the ordinary
vectorcall path.  That starts a nested activation, where the callee runs
in its own unit or the evaluator, with its own loop traces.  It is used
for:
- recursion: a callee whose code is already on the inline stack;
- calls past inline depth 8;
- callees whose inlined recording aborted before.  PyPy marks a function
  that made a trace too long and calls it residually from then on
  *(memory)*; v0 keeps a per-code "residual" bit that the trace manager
  sets after two aborts inside that callee.

In the trace a residual call is a `runs_python` leaf call:
- FLUSH before it;
- a C-stack guard before it, because nested activations use C stack.
  When the remaining stack is below a margin, the trace exits before
  the word, and the interpreter makes the call in place;
- the `disturbed` guard after it (§6.4);
- heap facts die at it.

The measured extra cost is about 430 instructions per call (§1.4).

**Opaque calls.**  Native callables and generic protocols are leaf calls
with their declared effects, and Python they run is not recorded.  This
includes user operators reached through type slots: `a - b` on two
`Vector`s runs `Binary.Generic`, whose leaf calls `__sub__` in a nested
activation.  Making the operator arms enter frames in place (a family
change after M8) would bring them under the inlining rule; that is the
largest v1 item for raytrace.

**Function-entry traces** (LuaJIT's hot-call traces) wait.  §1.4 finds
0.07 of samples outside hot loops, almost all in coroutines and C.

### 3.6 When recording ends

| Condition | Outcome |
|---|---|
| The root frame reaches the trace's header again at depth 0 | **Close**: loop trace, with phis for loop-carried homes |
| The header of another loop that has a trace, at depth 0 | **Close with a link** to that trace through the homes |
| The root frame returns, or an exception unwinds out of it | Abort |
| A raise in any recorded word | Abort |
| A frame switch into or out of a generator, coroutine or delegation chain | Abort |
| Recursion, depth over 8, or a callee marked residual | Not an end: the hook logs the call as residual, then logs nothing until the callee returns (the callee runs in place while recording; the trace will call it residually) |
| An arm with no template (`observes`, transfer rows) | Abort |
| More than 2,000 entries | Abort; the trace manager marks the deepest callee residual if one dominates the log |
| A monitoring change, a GIL drop request or a signal during recording | Abort at the next hook |

A side trace records the same way, starting at its parent exit's word.
Its slot map is seeded from the parent's snapshot, and it ends at a loop
header with a trace, normally its parent's, where it links.

## 4. The trace IR

### 4.1 Form

The trace is a linear array of SSA instructions, as in LuaJIT: an array,
references by index, constants below a bias and instructions above.  It
has:
- an **entry block**: the loads and guards for the homes the loop reads
  before writing them; these run once per entry;
- a `LOOP` marker, followed by the loop body;
- `PHI`s at `LOOP` for loop-carried values (entry value, backedge value);
- **snapshots** attached to guards and exits (§6.2).

Side traces are linear, with no `LOOP`.

### 4.2 Operations

The IR has one level, as DR D5 decides and as LuaJIT's IR is: memory
operations know the object model through declared field ids.

| Class | Operations | From |
|---|---|---|
| Constants | int, double, value word, static or immortal object, code (strong reference held by the trace), feedback fields | constants, `fb_load` at compile time, folding |
| Fields | `LOADF field obj [index]`, `STOREF field obj [index] v` | `load`/`store` in arms and visible macros.  A field id carries its layout, offset, kind (`V`, `B`, `Ptr<L>`, scalar), mutability (`init`, `mutable`, `atomic`) and alias class, which is the field itself.  Frame homes are `Frame.slots[k]` of a frame value. |
| Allocation | `ALLOC layout [arena n]`, then `STOREF` initialisers | `alloc L { ... }`; frames are `ALLOC Frame in arena` |
| Primitives | tag tests, untag and tag (`int_scaled`, `from_int_scaled`, `number_as_double`, `float_word`), checked integer and double arithmetic, compares, address computations (`inline_values`) | primitive rows; each has a fold function and a machine lowering or an out-of-line copy |
| Leaf calls | `CALL leaf(args)` with the leaf's declared effects, ownership (`borrows`, `spends`, owned results), facts and cases | rows declared `leaf`; `pure` leaves fold on constants |
| Guards | `GUARD cond -> snapshot`, one kind | every edge not taken (§5) |
| Ownership | `DUP v`, `CLOSE v` (never reentrant) | `dup`, `take`, `publish ... retire` |
| Frames | `ENTER frame`, `LEAVE` | `exit enter` after an `ALLOC Frame`; `Return.*` |
| Calls into Python | `FLUSH snapshot` before a `runs_python` leaf; the `disturbed` guard after it; `CALL _PyTrace_CallResidual` | §6.4, §3.5 |
| Control | `LOOP`, `PHI`, `POLL_GUARD` (eval breaker), `LINK target`, `EXIT` | backedges, inlined frame starts, ends |

**The user's comment 7: are getattr and setattr instructions?**  They
are, at the level where optimizations act on them.
- An attribute load with a recipe becomes a short sequence: a type
  version check (`LOADF Object.type`, `LOADF Type.version`, a compare
  and a `GUARD`), a shape check (`LOADF InlineValues.shape`, a compare
  and a `GUARD`), then `LOADF InlineValues.values[k]`.  An attribute
  store is the same checks followed by `STOREF InlineValues.values[k]`.
  These are V8's `CheckMaps` and `LoadField`/`StoreField`, and LuaJIT's
  `FLOAD` and `HREFK`.
- CSE, guard elimination, store-to-load forwarding, invariant code
  motion (v1) and allocation sinking (v1) all act on these operations,
  keyed on field ids.  §8.5 works two examples.
- Generic attribute access, where feedback holds no recipe, is one
  opaque leaf (`GetAttr.Generic`'s protocol leaf, V8's `LoadNamedGeneric`)
  with `runs_python`.
- Why not a `GETATTR` operation that lowers later: V8 has two levels and
  lowers `JSLoadNamed` to simplified operators.  We would then need that
  lowering written once more, beside the macros that already state it.
  D5 keeps one level: the macro is the instruction's definition, and the
  compiler sees its expansion.

### 4.3 Value kinds

The PyValue encoding (`pyvalue.md`) gives the lattice directly:

| Kind | Bits | Counted | Machine form in a trace |
|---|---|---|---|
| NULL | 0 | no | constant |
| inline int | top bits `0xFFF8...` | no | GPR, as the word or as `Scaled51` (`word << 13`) |
| inline float | IEEE bits + 2^49 | no | XMM as a double; boxed back by one subtraction |
| tagged index | `0x0001` top | no | GPR as `i64` |
| immortal object | pointer with bit 0 set | no | GPR |
| object, exact builtin type T | pointer, bits 1..0 = 00 | yes, unless immortal | GPR, fact `exact<T>`, layout `L(T)` |
| object, heap type with version V | pointer | yes | GPR, fact `type_version` |
| object, unknown | pointer | maybe | GPR |

Two consequences matter:
- **Inline numbers need no boxing or unboxing pass.**
  - An inline float is a double plus a constant offset, and an inline
    int is a shifted word.
  - The optimizer keeps doubles in XMM registers across iterations and
    converts only at exits and at leaf calls, where the conversion cannot
    fail.
  - NaN results are boxed objects (`box_float`), so a float result
    carries a cold case, which is a guard.
- **Feedback is compile-time input.**
  - As in V8, where TurboFan reads the feedback vector while compiling
    and its map checks keep the code sound, a recipe read from feedback
    is a constant in the trace.
  - The guards on the object (type version, shape) keep the trace
    correct if the feedback later changes.
  - A guarded constant (a descriptor, a class value) may be used only
    where its guard's fact is live, which the rows already state with
    `requires(type_version(o, r))`.

### 4.4 Ownership

Each object value carries an ownership state, a refinement of the DSL's
`B` and `O`:

| State | Meaning | At an exit that stores it in a home |
|---|---|---|
| owned | the trace holds one count | stored as is |
| borrowed(k) | uncounted; keeper k (a home, a container slot, an interior field) holds it alive | DUP, then store |
| uncounted | inline number, NULL, immortal: no count exists | stored as is |

- A `LOADF` of a `V` field gives an *interior* borrow of its object.  It
  dies at any write to that field, as DR §3.2 states for the DSL.
- A borrow of a home survives an opaque call: under D1 a writer parks
  the old owner on the frame, so the value stays alive until the frame
  retires.
- Refcount operations are explicit SSA ops, because the families state
  them explicitly.  The refcount pass (§9.1, pass 5) removes operations
  on uncounted values and cancels pairs.
- Rejected: Cinder-style late insertion.  It would discard ownership the
  DSL checker has already verified, and derive it again.

## 5. Guards

### 5.1 One construct, one guard kind

DR D6 makes every speculation in the families one construct: a
`branch` over a row's cases.  Each case edge has the facts its row
declares, a frequency (`likely`, normal or `cold`) and a target (a block,
or `miss`).  `guard p else miss` and `cold` cases are sugar for it.

The verifier labels each edge with a resume class:
- **restartable**: no action, no outstanding owner and no home changed
  before it (today's `restart` rule);
- **post-action**: anything else.

The trace has one `GUARD` kind, and its snapshot follows from the
edge's label:

| Edge in the arm | In the trace | Resumes |
|---|---|---|
| restartable (every `miss`, tag and version guards, branch words, `list_step`'s end) | `GUARD` | before the word (V8's eager deopt) |
| post-action, whose path reaches a declared point (a publish or a raise point) with no further action | `GUARD` | at that point: after the word, or at the raise point with the exception pending |
| post-action, otherwise | no guard: the path is compiled out of line in the trace and rejoins or exits at its point | — |

The last row exists because no interpreter state exists in the middle of
a word.  The verifier marks those edges, so the compiler never has to
discover one.

On success a guard adds its edge's facts.  **Guard elimination is CSE.**
A guard is a compare over field loads (`type_is` is
`LOADF Object.type`, `LOADF Type.version` and an `eq` against the
recipe).  A later identical compare with no write to those fields in
between is the same value, so its guard goes.  Facts are named predicates
over fields, with kills derived from their definitions (DR §3.2): a
`STOREF InlineValues.values[k]` kills no type version or shape fact.

### 5.2 The guard kinds

| Kind | Example (family) | v0 | v1 | Fact | Survives an opaque call |
|---|---|---|---|---|---|
| Tag: inline int, inline float, inline number, tagged index, object, NULL | `both_inline_int` (Add), `float_operands`, `is_object`, `cursor_is_index` | check | check | `inline_int`, `inline_float`, `inline_number`, `tagged_index`, `object`, `nonnull` | yes (value) |
| Exact builtin type | `exact_list_iter`, `both_exact_str`, `is_module` | check | check | `exact<T>`, layout `L(T)` | yes: builtin types refuse `__class__` assignment |
| Type version (heap type) | `type_is` (GetAttr), `class_current`, `method_version` | check | check, or watcher to hoist | `type_version(o, r)` | no in v0 (heap); yes with watchers in v1 |
| Shape | `shape_is` | check | check | `has_values(o)` | no in v0 |
| Function version | `function_version`, `method_version` (Call), generic-site feedback (D9) | check | function watcher | `exact<function>` and the version | no (`__code__` and defaults are mutable) |
| Code identity of an inlined callee | follows from the function version | — | — | constant code | yes |
| Global and builtin dict keys versions | the global-read macros | check | dict watcher; the value becomes a constant | keys version | no in v0 |
| Identity of a constant object | an `eq` against a trace constant (a static type, an immortal object) | check | check | value identity | yes, if the trace holds the constant |
| Length and bounds | `list_step`: index below `List.size` | check | check; LICM where no write to `List.size` | `in_bounds(i, o)` | no (heap) |
| Integer overflow | `add_checked_scaled` `cold overflow` | check (`jo`) | check | `inline_int` of the result | yes |
| Float NaN result | `float_word` `absent` | check | check | `inline_float` of the result | yes |
| Eval breaker (signals, GC, queued finalizers, drop request, monitoring, loop switch) | `events_pending` (Jump.Warm, Resume.Poll) | check at every backedge and inlined frame start | same | — | — |
| Instrumentation current | `instrumentation_current` (Resume) | check per inlined call | code watcher | — | — |
| PEP 523 hook absent | `default_eval_frame` | check | interpreter watcher | — | — |
| Frame space and recursion budget | `frame_space`, `recursion_budget` | check per inlined call | check | — | — |
| Caller continuation after an inlined return | the caller's `return_pc` against the expected word | check | check | — | — |
| Frame disturbed (D1 option P) | after each opaque `runs_python` call, per frame whose homes the trace caches | check | same | — | — |
| C stack margin | before each residual call | check | same | — | — |
| Finalizer queue empty | on the zero path of a CLOSE | check (cold path only) | same | — | — |
| Branch direction | `BranchTruth.*`, `TestBranch`, fused compares | check | check | the tested fact on each side | yes |
| Logged case | `list_step` `item`, `poly_shape` `hit`, case trails | check | check | the case's facts | per fact |
| Loop-carried kind | a phi whose backedge value lacks the entry guard's fact | check before the backedge | same | the phi's kind | — |

Rev 2's reentry epoch, pending-redirect and `no_weakrefs` guards are
gone (D3, D2).

**Watchers wait for v1.**  v0 has no use for them that checks do not
serve: it does not hoist across calls (no LICM), and heap facts are
re-checked after opaque calls anyway.
- CPython's tier 2 uses dict and type watchers to fold globals to
  constants.
- PyPy uses quasi-immutable fields with `guard_not_invalidated`.
- V8 records code dependencies and deoptimizes the dependent code
  *(memory)*.

v1 takes the PyPy form.  A watcher sets the trace's invalidation flag,
and one check after each opaque call (and at entry) tests it, so heap
facts can survive calls.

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

A snapshot is the interpreter state at a resume point, stored as a delta
from the trace's view:

```
snapshot := resume (before word X | at word X's declared point | at raise point w, exception pending)
            frames:   [(frame depth, code, word)]                -- v0: all real
            homes:    [(depth, slot) -> ref, ownership]          -- dirty homes only
            releases: [ref]                                      -- owners to close after publishing
```

- *homes* lists only homes that are dirty at that point (written in the
  trace since the last flush).  Clean homes already hold the right value
  in memory.  LuaJIT likewise records only modified slots.
- *ownership* is owned, borrowed (DUP at exit) or uncounted (§4.4).
- *releases* lists owners that the trace holds and the interpreter state
  does not: an owned value whose publication the optimizer delayed, or a
  CLOSE it sank.  They are closed after the homes are written, in the
  `publish ... retire` order.
- Snapshots are shared between guards with no intervening home write,
  and stored compactly.  LuaJIT does this with `SnapShot`/`SnapEntry`,
  and PyPy shares resume data between guards.

**Where resume points sit.**
- Before every word whose arm has a restartable guard.
- At the declared point of a word with an opaque `runs_python` call, or
  a guarded post-action edge.
- At the site of every raise edge.

The families' `point` declarations give the shape of each state: which
homes are defined, kept and spent, the frame role and the exception role.
For example, the snapshot of `Add.BoxFailed` keeps `x` and `y`.

### 6.3 Exits

| Exit | Snapshot | Resumes |
|---|---|---|
| Restartable guard (V8's eager deopt) | before word X, the guarded word | X, in the baseline unit if published, else in the evaluator |
| Post-action (V8's lazy deopt): `disturbed` set after an opaque call, a result guard after a call, a queued finalizer after a CLOSE | at word X's declared point, homes already flushed | X's successor |
| Raise | the declared raise point; `instr_ptr` is the site | the error routine (`_PyEval_JitProcessError`) at w |
| Link | before the target loop's header | the target trace's entry |
| Side trace | the exit's snapshot | the side trace (homes written first in v0) |

**The exit path.**
- Each guard jumps to a small per-exit stub, which loads the exit number
  and jumps to one generic handler.
- The handler saves every GPR and XMM to an `ExitState` on the stack and
  calls

  ```c
  const void *_PyTrace_Exit(PyThreadState *, _PyInterpreterFrame *,
                            _PyTrace *, uint32_t exit, ExitState *);
  ```

- `_PyTrace_Exit` reads the snapshot and writes each dirty home from its
  register or spill slot, boxing inline numbers back into words and
  DUPing borrowed values.  It sets `instr_ptr` and the thread's current
  frame, closes the snapshot's releases and bumps the exit's counter.
  It returns `exec->jit_entries[X]` if the code's unit is published,
  else the evaluator's dispatch entry.
- The stub restores the stack pointer and the callee-saved registers
  where the convention needs them (§9.3).  It then tail-calls the target
  with `(tstate, frame, next_instr, word)`.
- This is LuaJIT's `lj_snap_restore` path: slow, general and correct.
  Hot exits become side traces rather than faster exits.

**Ownership at exits.**  Three things must agree: the interpreter state
the snapshot names, the counts the trace actually holds, and the order of
retirement.
- **Snapshots are per point, not per word.**
  `publish [dst = z] retire [spent(y), spent(x), old(dst)] at Add.Done`
  writes the destination, then closes the operands and the old value.
  Suppose a trace keeps `z` in a register and elided the close of
  `old(dst)` because it was an inline int.  An exit after this word must
  store `z` and close nothing.  An exit before this word must keep
  `old(dst)` in the home and not store `z`.
- **No snapshot sits inside an inlined return.**  `Return.*` closes each
  local of the callee.  After D3 none of those closes is reentrant, but
  a point inside the return is still not a word boundary, so the return
  acts as a whole.
- **Anchors are gone (D1).**  A borrowed home operand crosses an opaque
  call, because a writer parks the old owner rather than freeing it.

The IR verifier (§9.1, pass 10) checks at every snapshot that each
home's interpreter owner can be rebuilt from the snapshot entry.  It
also checks that every count the trace holds is either stored or listed
in releases.

**Inlined frames in v1.**
- Virtual frames are allocation sinking of `ALLOC Frame` (DR §3.3).  The
  frame's header stores are not executed, and a snapshot carries them as
  the field values of an unmaterialized `Frame`.
- The exit handler materializes the frames bottom-up with the same
  `alloc`, links them, and sets the thread's current frame before it
  writes homes.
- The arena space for the deepest inline level is reserved at trace
  entry, so an exit cannot fail for lack of space.  This follows the rule
  that inlined frame storage is reserved before any irrevocable effect
  (`jit-tracing-research-20261101.md`).
- V8's deoptimizer and LuaJIT's `lj_snap_restore` rebuild frames the same
  way *(memory)*.

### 6.4 Calls into Python and releases

After D1 and D3 only a call into Python is reentry, and the protocol is
short.

**Opaque `runs_python` calls** (generic protocols, operator dunders
through slots, residual calls):
1. **`FLUSH snap`**: store every dirty home with its owner, and set
   `instr_ptr` to the word's site.  Readers of a waiting frame need
   coherent homes: `f_locals` reads, tracebacks, `inspect`, and the
   monitoring walk.
2. **`CALL leaf`.**  Under D3 the leaf drains the finalizer queue before
   it returns, as its contract states.
3. **`GUARD not disturbed`**, for each frame whose homes the trace keeps
   across the call: the root frame and the inlined frames up to the
   current depth.  This is one load and one branch per frame, beside a
   call of 100 or more instructions.
   - When a bit is set, the trace takes a post-action exit at the word's
     point.  The homes were flushed, so the exit writes only the call's
     result.
   - The exit clears the bits it saw.  The interpreter rereads the homes.

What survives the call:

| Item | After an opaque call | Why |
|---|---|---|
| Frame homes and their forwarding | **survive** | A running frame's homes change only by its own code, or by a parked write, which sets `disturbed` (D1).  Debugger jumps of a waiting frame are refused (D2).  Every frame-local writer, including the `PyFrame_*` C API, takes the parking path (M2). |
| Value facts | survive | values are immutable |
| Heap facts | **die** in v0; kept by watchers in v1 | the callee may write any field |
| Feedback constants | survive | guarded by the facts that use them |

Rev 2's reentry epoch had three sources: evaluator activations, GIL
reacquisition and type modification.  It protected homes, now covered by
D1 and `disturbed`, and heap facts, which now die at the call.  It is
deleted, together with the speculate-or-kill choice per site.

**Releases.**  A CLOSE is a decrement.  At zero, the trace makes a cold
call to the deallocator, which runs no Python (D3).  It frees, cascades,
and queues `tp_finalize` objects and weakref callbacks.
- No FLUSH is needed: a deallocator neither reads homes nor runs Python.
- Heap facts survive: a deallocator writes only unreachable objects and
  weakref objects, whose fields no fact names.
- **The queue check.**  On the same cold path, the trace tests the
  thread's finalizer queue.  If a finalizer was queued, the trace exits
  at the word's point.  The interpreter then drains it in
  `close_dispatch`, exactly where it would have drained had the word run
  in the interpreter.  So finalizer timing in a trace matches the
  interpreter's.  On the kernels this exit never fires: none of their
  classes has `__del__` or uses weakref callbacks (§1.2).
- A finalizer queued by a leaf that does not run Python sets the
  eval-breaker bit.  The next `POLL_GUARD` exits, and the interpreter
  drains.

This replaces rev 2's release epoch.  The numbers in §1.2 still matter
for cost: raytrace and chaos take the cold dealloc path about 1.4 times
per iteration.  But they no longer shape the design.

### 6.5 Exit counters, side traces, linking, invalidation

- **Counters.**  Each exit has a counter in its snapshot record, bumped
  by the exit handler.
- **Side traces (v0).**
  - At `T_side` exits the handler does not dispatch.  It sets the
    recording bit and resumes at the exit's word in the observing
    evaluator, with the parent's exit as the side trace's origin.
  - When the side trace compiles, the exit stub is patched to jump to it.
  - In v0 the link goes through memory.  The generic handler writes the
    homes first, and the side trace begins with `LOADF`s.  Their guards
    can often be proved away from the parent's facts, which the side
    trace inherits as the facts of the snapshot's values.
  - LuaJIT passes the parent's registers and spill slots straight to the
    side trace (`asm_head_side`); that is v1.
- **Limits.**  At most 100 side traces per root (LuaJIT's `maxside` is
  100), and a side-trace depth of 8.  An exit whose side trace aborts 4
  times is blacklisted: it keeps exiting.
- **Nested loops.**  An inner loop's trace exits at the loop's end.  That
  exit becomes hot, and its side trace runs the rest of the outer
  iteration and links back to the inner trace at its header, forming a
  trace tree.  For nbody's inner loops of 10 and 5 trips, this keeps the
  whole outer loop in traces.
- **References.**  A v0 trace holds strong references only to the code
  objects it inlines.  Every other constant is static, immortal, or kept
  by those codes' constants.
- **Invalidation (v0).**  All guards are checks, so no running trace can
  become unsound.  A trace is unlinked when:
  - its root code dies;
  - any code it inlines becomes observed;
  - its unit is superseded (the new unit's backedge copy is patched
    afresh);
  - it is retired for exiting too often.

  Its memory is reclaimed by the baseline's departure-window protocol
  (J1).
- **Invalidation (v1).**  Watchers set the trace's invalidation flag.
  The check after each opaque call, and at entry, tests it, and entries
  are unlinked at once.

## 7. Visible effects

### 7.1 Effects from declarations, alias classes from fields

The families declare effects from a closed set: `reads`, `writes`,
`allocates`, `raises`, `releases`, `runs_python`, `polls` and
`switches_frame`.  After M4 and M6 (DR D3, D4):
- **`reads(F...)` and `writes(F...)` name fields** or whole layouts
  (`writes(List.*)`).  A bare `reads` or `writes` means all fields.
- **The alias classes are the fields.**  Rev 2's ten hand-written
  classes map onto field sets:

  | Rev 2 class | Field set |
  |---|---|
  | `homes` | `Frame.slots` |
  | `type` | `Type.version` and the type dict |
  | `shape` | `InlineValues.shape` |
  | `values` | `InlineValues.values` |
  | `list` | `List.*` |
  | `iter` | `RangeIter.*` |
  | `thread` | `Thread.*` |
  | `feedback` | the `Fb` layouts |

  Load CSE, store-to-load forwarding and fact kills key on field ids.
- **`allocates(L)`** is an `ALLOC` with initialising stores.  It is not
  reentry, because collection is only scheduled (`gc.c:2006`) and runs
  at polls.
- **`releases` is not reentry** (D3).  It names closes whose zero path
  calls a deallocator.
- **Reentry is `runs_python`**, plus `polls` and `switches_frame`, which
  a trace never performs inline: its `POLL_GUARD` exits, and frame
  switches are inlined `ENTER`/`LEAVE` or end recording.
- **Destructor classes** (`dealloc leaf`, `owns(...)`, `custom`) are
  declared on layouts and checked.  They tell the trace and v1's
  allocation sinking what a release costs and how to free an
  unmaterialized object.  They no longer decide correctness.

### 7.2 Classification for the optimizer

| Effect | May reorder | May remove | May sink | Resume point | Kills |
|---|---|---|---|---|---|
| none (pure) | freely, after the guards whose facts it `requires` | if unused | yes | — | — |
| `reads(F)` (`LOADF`) | across anything that does not write F and is not `runs_python` | if unused; CSE with an equal load | yes | — | — |
| `writes(F)` (`STOREF`) | not across reads or writes of F, `runs_python`, or snapshots that name F's state (homes) | no (v0) | no (v0) | — | facts defined over F; forwarded loads of F |
| `allocates(L)` (`ALLOC`) | like a pure op, but not across `runs_python` while unescaped | if it never escapes (v1 sinking) | v1 | — | — |
| `raises` | not across other visible effects | no | no | a raise point | — |
| `releases` (`CLOSE`) | within the word's publish | if its DUP pair cancels | v1, with sinking | none, unless a finalizer was queued: then the word's point | nothing |
| `runs_python` (opaque leaf, residual call) | never | no | no | the word's point | all heap facts; homes survive (D1) |
| `polls` | — | — | — | before the word: a trace never polls; its poll guard exits | — |
| `switches_frame` | — | — | — | inlined `ENTER`/`LEAVE` only; otherwise recording ends | — |

### 7.3 Particular effects

- **Decrefs.**  A CLOSE is a decrement, plus a cold C call at zero that
  runs no Python (D3).  The queue check on the zero path keeps
  finalizer timing equal to the interpreter's (§6.4).
- **Calls into unknown code.**  `runs_python`: FLUSH before, `disturbed`
  after, heap facts dead.  Under D3 the leaf drains finalizers before it
  returns.
- **Descriptors, `__eq__`, `__hash__`.**  These hide inside leaves that
  declare `runs_python`: generic attribute lookup, dict lookup with a
  non-str key, generic compare.  The visible macros for exact-str dict
  lookup and slot reads declare field reads only, so the trace gains
  exactly where the families already distinguish the cases.
- **GC and finalizers.**  Collection is scheduled at allocation and runs
  at polls.  A queued finalizer sets the eval-breaker bit.  A trace's
  poll guard exits to the interpreter, which runs both.
- **`f_locals` writes** park the old owner and set `disturbed` (D1).
- **Debugger jumps** of a frame with a call in flight are refused (D2).
  The monitoring walk still rewrites a waiting caller's `return_pc` to
  the switch word, hence the continuation guard after inlined returns.
- **Feedback writes** (adaptation) are not language-visible, and are not
  compiled.
- **Line and instruction events** exist only in the observing evaluator.
  A monitoring change reaches a trace at its next poll, the same switch
  point the interpreter has.

### 7.4 What the generator verifies for traces

- Every arm has a template, or is declared untraceable with a reason
  (`observes`, transfer rows).
- **The log contract**: every case edge in a traceable arm can be
  recovered from {logged facts, edge, feedback}, or carries a generated
  case trail (`IR_LOG_CASE`), or is `cold`.
- Every primitive used in a template has a fold function, and a machine
  lowering or an out-of-line copy.
- Every field named in `reads`, `writes`, `load` and `store` exists in
  its layout (DR §3.1's rules).
- Every `exit enter(` site matches the inlining rule (guards, a `push_*`
  macro whose body is an `alloc Frame` with stores and leaf calls, then
  `exit enter`), or is declared not inlinable with a reason.
- Every post-action edge is labelled: either it reaches a declared point
  with no further action, or it is compiled out of line (§5.1).

## 8. What the tracer takes from the DSL

### 8.1 What DR's decisions give

| Needed by the tracer | Construct (DR) | Lands in |
|---|---|---|
| Blocks as SSA templates | arms and macros are typed block graphs with single assignment (`rop_model.Graph`) | today |
| One speculation construct, with resume classes | `branch` with case edges: facts, frequency, target; restartable or post-action labels (D6) | M5 |
| Field loads, stores and their alias classes | layouts, `load`/`store`, `Obj<L>`, `as<L>`, facts as field predicates with derived kills (D4, D5) | M6 |
| Allocation with initialising stores | `alloc L { ... }`, `alloc Frame in arena` | M7 |
| Bounded loops (argument moves, poly tables) | `each k in lo .. hi` | M7 |
| Visible hot helpers (`list_step`, `push_exact`, `retire_frame_empty`, `deliver`, `admitted_*`, guard helpers) | macros (D7) | M7 |
| The other visible helpers and every `push_*` | macros, with binding leaves (D7) | M8 |
| Opaque leaves with contracts; `pure` leaves foldable | `leaf`, `pure` (D7) | M8 |
| Homes that survive calls | parked writes and `disturbed` (D1) | M2, M3 |
| Releases that never run Python | the finalizer queue (D3) | M4 |
| The target at generic call sites | generic-site call feedback (D9) | M10 |
| A reference evaluator for differential tests | Python evaluator over `rop_model` graphs (D8) | M9 |
| Resume states | `point` declarations, 206 of them | today |
| Ownership | `B`/`O`, `dup`, `take`, `publish ... retire`, `borrows`, `spends` | today |

### 8.2 The trace templates

For each arm the generator prints a compact, read-only template.  This
is PyPy's jitcode idea applied to our families.  Visible macros are
expanded in place, so a template contains only primitives, field
operations, `alloc`, leaf calls, branches with labelled edges,
`publish ... retire`, and exits:

```
template Add.Int_TLL
  operands: dst=A:temp  x=B:local  y=C:local
  b0:  v0 = use x ; v1 = use y
       branch both_inline_int(v0, v1) { true -> b0a [facts inline_int(v0), inline_int(v1)] ; false miss [restartable] }
  b0a: v2 = int_scaled(v0) ; v3 = int_scaled(v1)
       case add_checked_scaled(v2, v3): fits(s) -> b1 ; cold overflow(w) -> b2 [restartable]
  b1(s): v4 = from_int_scaled(s)                  facts inline_int(v4)
       goto b3(v4)
  b2(w): case box_i64(w): ok(z) -> b3 ; cold err(e) -> raise Add.BoxFailed [post-action, raise point]
  b3(z): publish dst=z ; retire spent(y), spent(x), old(dst) ; point Add.Done
       exit next
```

Each instruction names a row or field by id, its operands, the facts it
adds, and its edges with their targets, frequencies and resume classes.

The trace compiler (§3.3) walks templates with abstract values.  The same
walker in an *evaluation mode* runs a template concretely: primitives
through their fold functions, leaves through their C bodies, field
operations on real objects, and publishes into a scratch frame.  That is
the C leg of the differential test (§11).  DR's Python reference
evaluator (M9) is the other.

Rejected: *generated C recorder functions per arm*, about 250 functions
of generated C that each emit IR.  They would be a second printed form of
every arm, and harder to run concretely for tests.

### 8.3 What the tracer still needs from the generator

Rev 2's U1 shrinks and U2 is gone.  M5-M8 supply the language, and M7
writes `list_step` and its kind visible once, for the interpreter, the
stencils and the templates together.  What remains for tracing (unit
T5, §12):
- the template product;
- the fold and machine-lowering table of the primitives;
- the log contract check and the `IR_LOG_CASE` emission for the
  observing compilation;
- the inlining-rule check on `exit enter(` sites.

### 8.4 Worked examples

The arms are written in DR's extended `.rop` (DR §2.2, §3).  Each is
followed by the trace IR the compiler builds from one log, before
optimization.  Notation: `%n` are SSA values, `[s k]` are snapshots,
`f0` is the root frame and `f1` an inlined frame.

#### `Add.Int` (member TLL: temporary destination, local operands)

```
arm Add.Int inline over(locals: TLL, TTL; rest)
  effects(writes(Frame.slots), allocates, raises, releases on (dst))
  exits(next, miss, raise)
  ensures(next.exact<int>(dst))
{
  entry():
    let l:B = use(x);
    let r:B = use(y);
    guard both_inline_int(l, r) else miss;
    let a:Scaled51 = int_scaled(l);
    let b:Scaled51 = int_scaled(r);
    call add_checked_scaled(a, b) {
      fits -> Fits();
      cold overflow -> Overflow();
    }
  Fits(s:Scaled51):
    goto Finish(from_int_scaled(s));
  Overflow(full:I64):
    call box_i64(full) { ok -> Finish(); cold err -> Failed(); }
  Failed(e:Err):
    exit raise(Add.BoxFailed, e);
  Finish(z:O):
    publish [dst = z] retire [spent(y), spent(x), old(dst)] at Add.Done;
    exit next();
}
```

Log entry: `x`, `y` and the old `dst` are all inline int; the edge is
next.

```
%1 = LOADF Frame.slots[x] f0                 ; first read in the trace
     GUARD inline_int(%1)       [s0: before this word]
%2 = LOADF Frame.slots[y] f0
     GUARD inline_int(%2)       [s0]
                                             ; both_inline_int: implied, no guard
%3 = int_scaled %1
%4 = int_scaled %2
%5 = add_checked_scaled.fits %3, %4 [s0]     ; cold overflow, restartable: jo
%6 = from_int_scaled %5                      ; fact inline_int(%6)
     slot f0.dst := %6 (dirty)               ; publish: no store until an exit or FLUSH
     CLOSE old(dst)                          ; removed: inline int, uncounted
```

After optimization the loop body holds `shl`, `shl`, `add`, `jo`, `shr`
and `or`, or just the scaled sum carried to the next numeric consumer,
and no memory access.

#### `GetAttr.Shape` (member TL)

The arm and its macros are DR's (§2.2 there): `admitted_shape` reads
feedback, `type_is` and `shape_is` state the facts' definitions as loads
and compares.

```
arm GetAttr.Shape inline over(locals: TL; rest) entry(shape)
  effects(reads(Type.version, InlineValues.shape, InlineValues.values),
          writes(Frame.slots), releases on (dst))
  feedback(read(entry.kind), read(entry.type_version), read(entry.shape), read(entry.offset))
  exits(next, miss)
{
  entry():
    call admitted_shape(fb) { hit -> Check(); absent -> Miss(); }
  Check(r:Recipe<Attr>):
    let v:B = use(obj);
    guard is_object(v) else miss;
    let o:Obj = as_object(v);
    guard type_is(o, r) else miss;
    guard shape_is(o, r) else miss;
    let iv:Obj<InlineValues> = inline_values(o, r);
    let result:O = dup(load(iv, InlineValues.values[r.offset]));
    publish [dst = result] retire [spent(obj), old(dst)] at GetAttr.Done;
    exit next();
  Miss():
    exit miss();
}
```

The feedback gives the recipe {type version 1234, shape 3, offset 2}.
The log says `obj` is an object of that version and shape, and the next
entry that reads `dst` logs an inline float.

```
%1 = LOADF Frame.slots[obj] f0
     GUARD object(%1)                 [s1: before this word]
%2 = as_object %1
%3 = LOADF Object.type %2
%4 = LOADF Type.version %3
     GUARD eq(%4, 1234)               [s1]   ; fact type_version(%2, r)
%5 = inline_values %2, r                     ; address, requires the fact
%6 = LOADF InlineValues.shape %5
     GUARD eq(%6, 3)                  [s1]   ; fact has_values(%2)
%7 = LOADF InlineValues.values[2] %5         ; interior borrow of %2
     GUARD inline_float(%7)           [s1]   ; from the next entry's logged kind
%8 = DUP %7                                  ; removed: uncounted
     slot f0.dst := %8 (dirty)
     CLOSE old(dst)                          ; per its logged kind
```

The `inline_float` guard is the trace's own.  The arm does not test the
slot's kind, but its consumer will, and testing at the load turns the
DUP and the later CLOSE into nothing (TraceMonkey's type-specialized
loads).  Nothing visible has happened before it, so it restarts the
word.

#### `Call.Exact` with `push_exact`, inlined

The arm is DR's (§2.2 there).  `push_exact` is a macro over
`alloc Frame in arena(...)` and an `each` over the arguments, whose
bound is a feedback constant.

```
arm Call.Exact split
  effects(runs_python, switches_frame)
  feedback(read(entry.func_version), read(entry.callee))
  exits(enter, miss)
{
  entry() outline:
    guard default_eval_frame(thread) else miss;
    guard function_version(use(fn), fb) else miss;
    guard exact_positional(frame, args, fb) else miss;
    guard frame_space(thread, fb) else miss;
    let c:NewFrame = push_exact(thread, frame, fn, args, fb);
    exit enter(c) resume Call.Returned;
}
```

Log: `eval_A(i, j)` from spectral_norm, with a frame event (enter
`eval_A`, version 77), then the callee's entries, then a return event.

```
%10 = LOADF Frame.slots[fn] f0               ; or forwarded from the global load
%11 = LOADF Interp.eval_frame
      GUARD eq(%11, NULL)              [s3]  ; default_eval_frame
      GUARD exact<function>(%10)       [s3]
%12 = LOADF Function.version %10
      GUARD eq(%12, 77)                [s3]
                                             ; exact_positional: folded (feedback: 2 args, no self)
%13 = LOADF Thread.datastack_top
%14 = LOADF Thread.datastack_limit
      GUARD space(%13, %14, 0x60)      [s3]  ; frame_space
%15 = ALLOC Frame in arena(%13, nslots)      ; alloc Frame
      STOREF Frame.executable %15, code(eval_A)   ; ... about ten header stores
      STOREF Frame.previous %15, f0
      STOREF Frame.funcobj %15, %10
      STOREF Frame.slots[0] %15, slot f0.tmp1   ; each: 2 moves, unrolled
      STOREF Frame.slots[1] %15, slot f0.tmp2
      STOREF Thread.datastack_top %13 + 0x60
      ENTER %15                              ; f1 = %15
      ; the callee's Resume.Poll
%16 = LOADF Code.instrumentation_version code(eval_A)  ; folds against the thread's version
      POLL_GUARD                       [s4: before f1's Resume]
      ... eval_A's body, from its own templates ...
      ; Return.Empty
%20 = <the return value>                     ; an inline float
      CLOSE f1.i ; CLOSE f1.j                ; removed: inline ints
      LEAVE                                  ; Thread.datastack_top restored
%21 = LOADF Frame.return_pc f0
      GUARD eq(%21, f0.next_word)      [s5: before f0's next word]
      slot f0.dst := %20 (dirty)
```

The function-version guard keeps the callee's code constant, so the
compiler inlines its templates.  In v0, `ALLOC Frame` and its stores
run, which is about ten stores and the arena pointer.  v1 sinks them into
snapshots (virtual frames), so an inlined call costs only its guards.
Every other `exit enter(` site compiles the same way; its `push_*` may
add a leaf call for keyword binding.

#### `ForIter.List` with `list_step`

```
macro list_step(it:Obj<List>, c:B) cases(item(v:O, next:O), end(v:O))
  effects(reads(List.size, List.items))
  requires(tagged_index(c))
{
  entry():
    let i:Size = untag_index(c);
    branch below(i, load(it, List.size)) { true -> Item(); false -> End(); }
  Item():
    let v:O = dup(published_item(load(it, List.items[i])));
    exit item(v, tag_index(add(i, 1)));
  End():
    exit end(none());
}

arm ForIter.List inline
  effects(reads(List.size, List.items), writes(Frame.slots), allocates, releases on (item))
  exits(next, branch, miss)
{
  entry():
    let r:B = use(pair.receiver);
    guard exact_list_iter(r) else miss;
    call list_step(as<List>(r), use(pair.cursor)) { item -> Item(); end -> Exhausted(); }
  Item(iv:O, nc:O):
    publish [item = iv, pair.cursor = nc] retire [old(item), old(pair.cursor)] at ForIter.Stepped;
    exit next();
  Exhausted(ev:O):
    publish [] retire [spent(pair), owned(ev)] at ForIter.Exhausted;
    exit branch(done);
}
```

Log: the edge is next (the item case), and the receiver is an exact
list.

```
; entry block (once per entry)
%1 = LOADF Frame.slots[pair.receiver] f0
     GUARD exact<list>(%1)            [s6]   ; value fact: hoisted to the entry
%2 = LOADF Frame.slots[pair.cursor] f0
     GUARD tagged_index(%2)           [s6]
LOOP
%3 = PHI %2, %10                             ; the cursor, loop-carried
%4 = untag_index %3
%5 = LOADF List.size %1
     GUARD below(%4, %5)              [s6]   ; logged edge: item; restartable
%6 = LOADF List.items %1
%7 = LOADF Array.items[%4] %6                ; interior borrow of %1
     GUARD object(%7), type_version(...) ... ; as the body's consumers need
%8 = DUP %7                                  ; owned item
     slot f0.item := %8 (dirty)
     CLOSE old(item)                         ; the previous iteration's item
%9 = add %4, 1
%10 = tag_index %9
     slot f0.pair.cursor := %10 (dirty)
... loop body ...
```

The `end` edge is the loop exit.  Its guard restarts the `ForIter` word
in baseline code, which runs the exhaustion.  `List.size` and
`List.items` are loaded each iteration in v0.  In v1, LICM hoists them
when nothing in the body writes `List.*` or calls Python.  The DUP of an
item and the next iteration's CLOSE of it form a pair across the
backedge; v1 can cancel it under the same condition.

#### A residual call (xml_etree's serializer)

`_serialize_xml(write, elem, ...)` loops over `elem`'s children and calls
itself for each.  The loop's log shows a `Call.Exact` whose callee is the
root frame's own code.  The compiler emits:

```
      FLUSH                            [s7: Call.Exact's point]
      GUARD cstack_margin              [s8: before the word]
%30 = CALL _PyTrace_CallResidual(%fn, slot f0.tmp1 .. tmp6)   ; runs_python
      GUARD not disturbed(f0)          [s7]
      slot f0.dst := %30 (dirty)              ; heap facts dropped here
```

### 8.5 Object-model operations at work (user comment 7)

**A `self.x += 1` loop.**

```python
for i in range(n):
    self.x += 1
```

The words are `ForIter.Range`, `GetAttr.Shape` (`self.x`), `Add.Int`
and `AttrWrite.Shape` (`self.x = ...`, a visible store macro with the
same two checks).  One iteration before optimization:

```
%a = LOADF Object.type %self ; %b = LOADF Type.version %a ; GUARD eq(%b, V)   ; load's type_is
%c = LOADF InlineValues.shape %iv ; GUARD eq(%c, S)                            ; load's shape_is
%x = LOADF InlineValues.values[k] %iv ; GUARD inline_int(%x)
%y = add_checked(%x, 1) ; GUARD no overflow
%a2 = LOADF Object.type %self ; %b2 = LOADF Type.version %a2 ; GUARD eq(%b2, V) ; store's type_is
%c2 = LOADF InlineValues.shape %iv ; GUARD eq(%c2, S)                            ; store's shape_is
%old = STOREF InlineValues.values[k] %iv, %y ; CLOSE %old
```

What each pass does:

| Pass | Effect | Why it is sound |
|---|---|---|
| CSE and guard elimination (v0) | the store's `%a2`, `%b2` and `%c2` are the load's values, so the store's three guards go | no write to `Object.type`, `Type.version` or `InlineValues.shape` lies between them; the only write, `STOREF InlineValues.values[k]`, kills facts over that field only |
| Refcount elision (v0) | `CLOSE %old` goes | `%old` is `%x`, an inline int |
| Store-to-load forwarding (v0, within an iteration) | nothing more in one iteration | — |
| Peeling and LICM (v1) | the type and shape guards move out of the loop | `self` is loop-invariant and the body writes neither field; v1 peels one iteration, as LuaJIT's copy-substitution does |
| Store-to-load forwarding across the backedge (v1, after peeling) | `%x` of the next iteration is `%y`: a phi | no other write to `InlineValues.values[k]` and no `runs_python` in the body |

The v0 body is two type-version loads and a compare, one shape load and a
compare, the slot load with its kind test, the checked add, the store,
and the range step.  The v1 body is the checked add, the store, and the
range step.  The store stays: a later reader can see the object, and v0
and v1 do not sink heap stores.  Rev 2's coarse classes (`writes(values)`)
would have reached the same result here.  What field ids add is
precision everywhere else: a `List.items` store no longer kills a type
version, and `List.size` and `List.items` are separate classes.

**raytrace's Vector temporaries.**  `Vector.scale` and `Vector.dot` are
method calls (inlined); `-` and `+` are operators (opaque in v0, §3.5).
Take `reflectThrough`'s `d = normal.scale(self.dot(normal))` followed by
`d.scale(2)`:

```
; normal.scale(k), inlined: Call.BoundExact, then Call.Init for Vector(...)
%v  = ALLOC Object(Vector) + InlineValues               ; Call.Init's allocation
      STOREF InlineValues.values[0] %v, %kx              ; __init__: self.x = initx
      STOREF InlineValues.values[1] %v, %ky
      STOREF InlineValues.values[2] %v, %kz
      ; Return.Empty of __init__; Return.Ordinary of scale; d = %v
; d.scale(2), inlined
%dx = LOADF InlineValues.values[0] %v                    ; forwarded: %kx
...
%w  = ALLOC Object(Vector) + InlineValues ; STOREF ... %w, 2*%kx, 2*%ky, 2*%kz
      CLOSE %v                                           ; d dies at the frame's Return.Empty
```

| Pass | Effect |
|---|---|
| Guard elimination (v0) | `d`'s type guard goes: `ALLOC` makes the type the constant class.  Its shape guard goes if the store macros that add slots in `__init__` are visible after M8, since the trace then knows the shape they leave.  If that store stays a leaf, the shape is checked again (uncertain until M8). |
| Store-to-load forwarding (v0) | `d.x`, `d.y` and `d.z` are the values just stored, so the loads go (no `runs_python` and no other write in between) |
| Refcount (v0) | `CLOSE %v` reaches zero on the cold path: a C dealloc, no Python (D3), one per temporary |
| Allocation sinking (v1) | `%v` never escapes: it is stored nowhere and dies at `CLOSE`.  The `ALLOC`, its three stores and its `CLOSE` are removed.  A snapshot that needs `d` carries {layout Vector, fields %kx %ky %kz}, and the exit handler materializes it with the same `alloc`. |

In v0 each temporary still costs an allocation, three stores and a
dealloc.  v1's sinking removes those for temporaries that stay inside the
trace.  The temporaries made inside `Vector.__sub__` and `__add__` stay
invisible until the operator arms enter frames in place.  §1.4 counts
those at 0.24 of raytrace's samples.

## 9. Compile passes and the backend

### 9.1 The pipeline

| # | Pass | v0 | Notes |
|---|---|---|---|
| 1 | Log to SSA, with on-the-fly folding | yes | Expands templates along the log (§3.3).  It folds and CSEs as it emits, as LuaJIT does (`lj_opt_fold.c`), through a fold engine keyed by row id that runs fold functions on constant inputs. |
| 2 | Slot forwarding over `Frame.slots` | yes | The slot map is the forwarding: a `LOADF` only for the first read, and a `STOREF` of a home only at `FLUSH` and exits.  A parked write sets `disturbed`, which the guard after each call catches (§6.4). |
| 3 | Load CSE and guard elimination, keyed on field ids | yes | A load is killed by stores to its field and by `runs_python`; facts by writes of the fields in their definitions (DR §3.2). |
| 4 | Store-to-load forwarding on fields | yes, within the trace's straight line | A load after a store to the same field and object, with no `runs_python` in between, takes the stored value.  Objects from different `ALLOC`s never alias. |
| 5 | Refcount elision | yes | (a) No op on uncounted values.  (b) DUP/CLOSE pairs on a value whose keeper is not written (by field) between them.  (c) Exits restore owners (§6.3).  Releases no longer block (D3). |
| 6 | Dead code elimination | yes | Keeps guards, effects, and everything a snapshot references. |
| 7 | Loop peeling and invariant code motion | v1 | LuaJIT's copy-substitution (`lj_opt_loop.c`): emit the body twice and CSE the second copy against the first, so invariant loads and guards sit in the first copy. |
| 8 | Allocation sinking | v1 | `ALLOC` plus `STOREF` that do not escape (LuaJIT's `lj_opt_sink.c`, PyPy's virtuals).  Snapshots carry the fields, and exits materialize the object.  `ALLOC Frame` gives virtual frames. |
| 9 | Register allocation | yes | Linear scan over the linear trace.  Snapshot references keep values live, and the phis at `LOOP` constrain the backedge. |
| 10 | IR verifier | yes | Ownership at every snapshot (§6.3).  Facts used by removed guards are live.  No interior borrow is used after a write to its field. |
| 11 | Code generation | yes | Direct x86-64 (§9.3). |

Range analysis, narrowing (LuaJIT's `lj_opt_narrow.c`), heap store
sinking and dead store elimination wait for evidence.

### 9.2 Unboxing

No pass: the compiler emits the scaled and double forms because the
templates already compute in them (`int_scaled`, `number_as_double`), and
the boxing primitives (`from_int_scaled`, `float_word`) are cheap pure
operations that DCE removes when their only users are other numeric
operations.  A double that must enter a home at an exit or a leaf's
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
- **Calls.**  Leaves are called with the SysV convention, through the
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

**How traces relate to baseline code** (user comment 1):
- **Built from the same source.**  Traces are compiled from the same
  `.rop` families through templates.  They never copy stencils or
  baseline machine code, and share only the out-of-line leaves in the
  support image.
- **What a trace needs from a unit**: the `Jump.Warm` copy's counter and
  its patchable backedge jump (the entry), and the unit's word entries
  (the exit targets).  Nothing else.  Superseding the unit leaves the
  trace valid.
- **One profile.**  Both tiers fill the same per-word feedback, and the
  trace compiler reads it as TurboFan reads the feedback vector
  *(memory)*.  The path log carries only what feedback lacks: the path,
  the operand kinds along it, and callees.
- **What a V8 engineer would change.**  Read feedback rather than
  re-derive it: done by the log design.  Fill the call-target gap at
  generic sites in the feedback rather than the log: D9, M10.  Exit into
  the baseline: done, and cheaper than V8's frame translation, because
  frames are uniform.  Add dependencies with lazy invalidation: the v1
  watchers.  They would also ask why not a method tier from IR plus
  feedback.  Our answers: the path gives context-sensitive inlining
  cheaply, and v0 is smaller than a method compiler.  Short inner loops
  (nbody's 10 and 5 trips) are the honest case for a method tier.  The
  log-to-SSA front end is the front end such a tier would use, with a
  CFG in place of the path.

### 10.3 Observation (design B)

- Observed code never runs in the normal evaluator.  It is never
  recorded (the recording bit applies only to unobserved code of the
  recording activation) and never runs a trace.
- When a code becomes observed, every trace that has it as root or inlines
  it is unlinked.
- A trace that is running when monitoring turns on: the change sets the
  eval breaker (`_PY_EVAL_LOOP_SWITCH_BIT` from the redirect walk), and the
  trace exits at its next backedge or inlined frame start, at a word, where
  the interpreter switches evaluators.  An inlined callee's return guards
  its caller's continuation, so a caller whose `return_pc` the walk sent to
  the switch word exits there.
- The normal path pays nothing: traces live behind the baseline's
  backedge copies, and recording runs in the observing evaluator.
  Monitored code pays one extra load and OR per word (§3.1).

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
  (`runtime-architecture.md`), and the arguments of §6.4 (homes change
  only through parked writes; heap facts die at calls) assume another
  thread runs only when this one drops the GIL inside a call.  This is a
  whole-tier position, not a dropped lock in a port: every arm a trace
  copies keeps its locks, because the templates are the arms.

## 11. Validation

| Check | What it catches | When |
|---|---|---|
| Template evaluation against the interpreter arm, every traceable arm, generated operands (values of every tag class, objects of each recorded type) | a template that disagrees with its arm | every generator change (T5); DR's Python reference evaluator (M9) is the second leg |
| Primitive lowerings against their C bodies on generated values | a wrong machine lowering | every backend change (T3) |
| Log replay with perturbations: saved logs recompiled with edges flipped and kinds changed, then run | compiler errors on paths not seen | every compiler change (T4, T5) |
| Differential runs: each kernel and the smoke set with `PYTHON_TRACE=off` and `always`, comparing outputs | wrong traces | every unit from T5 |
| `PYTHON_TRACE=exits`: every guard fails on a pseudo-random schedule (seeded) | wrong snapshots and owners at exits | every unit from T3 |
| `PYTHON_TRACE=deopt`: exit at every snapshot point | the same, exhaustively for the traced paths | T6, T7 |
| Exit fuzzing: a fuzzer of loop bodies (types switching mid-loop, lists mutated by callees, `__del__` and weakref callbacks in loops, `f_locals` writes from Python callbacks and from native code that starts no activation (parked, `disturbed`), deep recursion through residual sites, `sys.settrace` turned on mid-loop) | reentry, parking and invalidation errors | T6, T7 |
| Finalizer timing: the upstream tests that read a finalizer's effect in the next statement (DR §4.3), run with `PYTHON_TRACE=always` | a trace draining later than the interpreter | T6 on |
| Heap-fact audit (assert builds): after each CLOSE's zero path, recheck the live heap facts the trace relies on | a deallocator that changes reachable state, against D3's contract | T6 on |
| Refleak runs (`-R 3:3`) of the trace tests and the suites' loop-heavy modules | ownership errors at exits | T6, T7 |
| Full suites, release and assert, `PYTHON_TRACE=on` and `always`, JIT `on` | everything | at each wave join |

The full suites gate the join (release and assert, `on` and `always`),
with the regrtest timeouts of the standing rules.  The smoke set gates each
unit.  Timing is recorded, not gated.

## 12. Plan

### 12.1 v0 units on DR's migration

DR's migration (M1-M11, `dsl-ir-design` §7) changes the language and the
runtime model.  The tracing units below build on it.  Sizes: S is about
2-4 agent-hours, M 4-8, L 8-16; all are guesses.

| Unit | Goal | Size, model | Needs | Can start |
|---|---|---|---|---|
| **T1** Recording hook and path log | The recording bit in the observing evaluator's per-word test; `observe_word` calling the recorder; `_PyEval_SwitchesLoop` keeping the recording activation in that evaluator; the log format (§3.2); `IR_LOG_CASE` emitted in the observing compilation only; `-X trace_dump` and `-X trace_log`; the monitored-speed cost measured | M, Opus | — | **now** |
| **T2** Counter and trace manager | The counter hole in the baseline's `Jump.Warm` copy; the cold call; thresholds, penalties, blacklisting, the per-code residual bit; the trace table; patching and unpatching backedge copies; unlinking and J1 reclamation | M, Sonnet (Opus review) | — | **now** |
| **T3** Backend scaffolding | The x86-64 emitter, linear scan, exit stubs, the generic exit handler `_PyTrace_Exit` with snapshots, entry through patched backedge copies, the callee-saved handling of §9.3, code memory, unwind and the perf map.  Tested on hand-built IR (integer loops over homes) and on the primitive lowerings against their C bodies.  Includes the `exits` and `deopt` stress modes. | L, Opus | — | **now** |
| **T4** Log replay | Saving logs and compiling them again in-process, perturbed (edges flipped, kinds changed), for the compiler's tests and the exit fuzzer.  Format work now; full use once T5 compiles. | S, Sonnet | T1 | **now** |
| **T5** Templates and log-to-SSA | The template product; the fold and lowering table; the log contract check; the compiler of §3.3 (abstract walk, settling cases, trace-local specialization); the template evaluation mode as the C leg of the differential test | L, Opus | M5, M6; M9 for the Python leg | after **M6** |
| **T6** Optimizer and snapshots | Passes 2-6 and 10 of §9.1 on field ids; snapshots with ownership and resume classes from M5's labels; the queue check on CLOSE's zero path | L, Opus | T5; M4 (releases run no Python) and M3 (homes cross calls) before any trace runs program code | after **M6** (with T5) |
| **T7** Calls | The inlining rule for `exit enter(` sites with real frames: `Call.Exact`, `Call.BoundExact`, `Call.Init` and `Return.*` after M7, the other sites as M8 converts their `push_*`; the continuation guard; residual calls with the C-stack guard; `FLUSH` and the `disturbed` guard after opaque calls; generic-site targets from M10 | L, Opus | T6; M7 (M8 for the rest); M2; M10 | after **M7** |
| **T8** Side traces and linking | Side traces from hot exits, linked through homes; nested-loop trace trees; link-to-trace at loop headers | M, Opus | T6, T3 | after **M6** (with T6) |

**Before M6, four units can start**: T1 (hook and path log), T2 (counter
and trace manager), T3 (backend scaffolding) and T4 (replay).  None of
them depends on the DSL's form: the log records words, edges, frames and
operand facts, and the backend consumes the IR of §4.2, which T3 can
build by hand.

**After M6**: T5 (templates and log-to-SSA), T6 (optimizer) and T8 (side
traces).  The templates are printed over field operations, and guard
elimination keys on field ids, so starting before M6 would mean writing
both against the old form and again.

**After M7**: T7, which needs `push_exact` and its kind as `alloc Frame`
macros.  The remaining `exit enter(` sites follow M8 family by family.

**Ordering and concurrency.**  At most two Opus units at once:
- (T1, T3) now, with T2 and T4 on Sonnet alongside;
- then (T5, T6) once M6 lands, which DR pairs with M4;
- then T7 and T8.

DR's own units take Opus slots too (M2, M4, M5, M6, M7), so the
coordinator interleaves the two plans.

Rev 2's U1 is now T5's template product; rev 2's U2 is absorbed by M7.

**First gains**: integer and float loops without calls (nbody,
spectral_norm's inner loop) as soon as T6 and T3 meet; call-carrying
loops after T7; branchy loops after T8.

### 12.2 Expected effect per kernel (v0 against the interpreter)

These are estimates from §1, not measurements, and their error is
large.  The changes from rev 2 come from inlining every frame-entering
site, residual calls, homes that survive calls (D1), and releases with
no epoch (D3).

| Kernel | v0 | Why | v1 |
|---|---|---|---|
| nbody | 0.3-0.6 | float arithmetic on inline words in registers; inner loops kept in a trace tree | peeling, register-passing links |
| spectral_norm | 0.4-0.7 | one inlined exact call per iteration, inline ints and floats | virtual frames |
| fannkuch | 0.7-0.9 | list loops in a hot leaf loop; slicing stays leaf calls | LICM of `List.*` loads |
| float | 0.7-0.9 | all three loops trace with `Call.Init` inlined; `sin`, `cos`, `sqrt` stay leaf calls | virtual frames, allocation sinking of the Points |
| richards | 0.75-0.95 | 4 Python starts and 10 branches per iteration: inlining and side traces carry it; homes survive its calls (D1) | watchers keep facts across calls; LICM |
| deltablue | 0.85-1.0 | short loop bodies with calls | virtual frames |
| go | 0.85-1.0 | branchy (16% biased); its recursion (0.09) and generic entries (0.07) now traced through residual calls and inlining | side-trace register links, LICM |
| raytrace | 0.95-1.05 | method-call temporaries visible but allocated; operator dunders (0.24) opaque | operator arms that enter frames in place, then allocation sinking and virtual frames: the main gain |
| chaos | 0.95-1.05 | as raytrace, smaller dunder share (0.05) | as raytrace |
| deepcopy, deepcopy_reduce | 0.9-1.0 | generic entries now inlined; most time in dict and copy leaves | — |
| xml_etree_generate, xml_etree_process | 0.95-1.05 | the serializer's loop traced, with its recursion as residual calls (about 430 extra instructions each) | inline recursion one level (LuaJIT-style unrolling) if measured worthwhile |
| json_*, logging_*, pickle, unpickle, xml_etree_parse, xml_etree_iterparse | 0.95-1.0 | the traced loops call C for most of the work | — |
| nqueens, generators, comprehensions, coroutines | 1.0 (nqueens and comprehensions up to 0.9 on their non-generator loops) | generator frames are not traced | v2 |

### 12.3 Risks

| Risk | Evidence | Mitigation |
|---|---|---|
| Exits dominate on branchy loops | richards 37% and go 16% of branch events at biased sites | side traces in v0 (T8); exit-rate blacklisting bounds the loss |
| The log cannot settle some case | not seen; the generator check makes it visible per arm | case trails, or `cold`, per DR's rule |
| Monitored execution slows | one load and OR per word | measure in T1; the user ranks it second |
| Ownership errors at exits | §6.3 | the IR verifier, the `exits` and `deopt` modes, refleak runs |
| Residual calls cost more than estimated, or recurse deep on the C stack | 430 extra instructions measured; deep recursion untested | the C-stack guard; measure in T7; LuaJIT-style recursion unrolling if needed |
| DR's migration slips | M6 and M7 gate T5-T7 | T1-T4 proceed; T3's hand-built IR keeps the backend moving |
| Code size of traces and side traces | unknown | the limits of §6.5; count bytes per kernel |
| Real-frame inlining costs too much on call-heavy loops | J5/CR: an interpreted call and return costs about 249 instructions | measure the inlined call in T7; virtual frames in v1 |

### 12.4 What to measure first

1. **The share of hot loops that are traceable.**  In T1, before any
   compiling, record every hot loop of the 29 kernels and count closes,
   aborts by cause, log lengths, inline depths and residual sites.  §1.4
   gives the upper bound.
2. **Exits per iteration by cause.**  Replay recorded logs against live
   execution in a guard-only check mode (T4 with T5), to see how often
   each guard would fail, before the backend runs traces.
3. **The monitored-speed cost of the recording bit** (T1).
4. **The cold dealloc path's cost** on raytrace and chaos (T6), now
   without an epoch.
5. **The cost of an inlined real-frame call** against 249 instructions,
   and of a residual call against 430 extra (T7).
6. **Cold against warm time** for every kernel, with tracing on, at each
   join, as the standing measurement rules ask.

## 13. Prior art used

| System | What this design takes |
|---|---|
| LuaJIT | one IR level with object-model memory operations (`FLOAD` field ids, `HREFK`, `TNEW`); slot-based snapshots of modified slots only; the generic exit handler; side traces from hot exits and trace trees for nested loops; hot counters, penalties and blacklisting; on-the-fly folding; later, copy-substitution peeling and allocation sinking |
| PyPy | recording by walking the interpreter's own semantic code (jitcodes) with concrete values; guards with resume data shared between guards; `call_assembler` (our residual calls); `guard_not_forced` after residual calls (our `disturbed` guard plays part of its role); `guard_not_invalidated` and quasi-immutables (our v1 watchers); virtuals (v1) |
| V8 | compiling from bytecode plus the feedback vector (our IR words, templates and per-word feedback, plus the path log); `CheckMaps`/`LoadField` as the model of our field guards and loads; feedback as compile-time input with checks keeping code sound; FrameState and translations (our snapshots); eager deopts before an operation and lazy deopts after a call; code dependencies (v1 watchers); Sparkplug's baseline as the exit target |
| TraceMonkey | type-specialized traces with guards at loads; trace trees for nested loops; blacklisting of loops that abort |
| HotSpot | uncommon traps as the model for guards that leave optimized code for the interpreter at a bytecode with a rebuilt frame |
| CPython gh-139109 (3.15 development) | the move from trace projection to trace recording (`4fa80ce74c6`): dual dispatch, the model for our recording bit in the observing evaluator; value recording (`141fd8b8943`), the counterpart of our logged operand facts |
| CPython tier 2 | traces of micro-operations with side exits and warm exits; watchers for globals and types; and, as a warning, a hand-written abstract interpreter (`optimizer_bytecodes.c`) that restates every operation, which declared facts replace here; a copy-and-patch backend that keeps values in memory |
| Cinder | refcount insertion from declared borrow and steal behaviour (considered, §4.4) |
| DR (`dsl-ir-design`) | the decisions D1-D9 this revision builds on |

Where this page describes another system from memory rather than from its
source, the detail (parameter values, file names) may be off; the
decisions do not depend on those details.
