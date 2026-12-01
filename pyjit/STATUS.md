# Project status

## Live state

**Selected: `pyjit/golden` at `da295629781`, 2026-12-01** (tag
`pyjit-golden-20261201-traceon94`).  This is round tj94, visible
arithmetic (`4a4b68f335d`, tag `pyjit-golden-20261201-arith94`), with
`PYTHON_TRACE` on by default; `PYTHON_TRACE=off` or the baseline's off
mode turns tracing off.  The numeric, compare and truth fast paths are
`.rop` over declared machine primitives, one statement per operator; ints
and doubles stay unboxed in traces; trace contracts are checked (no
unchecked facts); frame transitions are stated once in the `.rop`.
`pyjit/golden` is the one running golden branch; earlier goldens are
tags, the last before this round `3d6f305aa59`
(`pyjit-golden-20261130-calls93`).  Against it in the same session
(all-29, two rounds, CPU 15): the interpreter 1.007, the default mode
with tracing off 1.001, with tracing on 0.978 of the previous golden's
default mode.  The interpreter's outliers over 5% are within 0.7% by
instruction count; nbody and spectral_norm execute 0.787 and 0.830 of
the previous golden's instructions.  97 loops compile on the 29 kernels
(92 before), 24 are refused (34).  Full suites (176,612 tests) pass at
`4a4b68f335d` (release off, on and always; assert always; clang on) and,
with tracing on by default, at `da295629781` (release, clang and assert
on).  Readouts: loom artifacts `tj94-readout` and `tracing-perf-tj94`.

**Next: tj95, trace quality and coverage.**  The tracing analysis
(`tracing-perf-tj94`) finds nbody's trace at about 1,700 instructions
per pair against about 150 for a good trace (boxing, refcounts, leaf
calls for list and tuple access), and the call-heavy kernels barely
traced (the thrash rule, aborts at the root frame's return and at calls).
Proposed order: the thrash rule; visible GIL-build list, tuple and
iteration primitives; facts through `own.Dup` and refcounts by facts; a
direct float path; recordings past the root frame's return.

**Timing control: golden87, 2026-11-23.** `684a98eb30e` (`pyjit/round87-golden`,
tag `pyjit-golden-20261123-contract87`, pushed) is
[contract87](issues/register-semantics59/contract87.md)'s integration, the
first phase of the [tiers87](design/proposals/tiers87.md) plan: golden86
plus ten units:
- the operation record (CR);
- VM routines and a function form for every handler (TR);
- the leaf subset (LS);
- stack bytecode in `co_code` and `.pyc`, with the register IR lowered at
  first call (SB, with ST's lowering cost fixes);
- one native call adapter (NV), raise and catch (EH), one exec pointer per
  frame (FR), attribute misses (AT) and XP's iteration change.

It runs **1.001 of golden86's time and 0.876 of upstream's** on the timed
all-29 geomean, measured before ST, and executes 0.9935 of golden86's
instructions. The allocator product is 42.57M. richards runs 0.789 of
golden86's time; logging_silent, coroutines, float and five more are 2–33%
slower at equal instructions, from op-cache placement and, for float, one
shared native-call site. Startup is 79.0M instructions for `-I -S -c pass`
(golden86 37.5M): the cost of first-call lowering, which the user accepts.
The full suites show known failures only.

**tj93, calls in traces, 2026-11-30 (promoted as `3d6f305aa59`).**  Round tj93 cleans the
trace IR's representation, then brings calls into traces by inlining
([JIT design](design/jit.md) §6.6).  Integration branch `pyjit/tj93`.  The representation review is loom artifact
`trace-ir-walkthrough`.
- Landed (`456c444c6fa`, pushed; merge checks green):
  - one compile zone: a compilation's memory comes from one arena that the
    recorder keeps per thread and resets after the trace is installed; the
    analyses' `Fini` functions and their frees went, and raw allocation
    calls in the trace files fell from 187 to 26.  The compiled trace and
    its exit data are one block (ZN);
  - named operands and immediates: every trace op names its operands from
    its `.rop` signature, and passes and the backend read generated views
    (`v.a`, `v.ncase`) and emit through generated builders; indexed
    operand reads fell from 101 to 14, the rest in code that treats every
    op alike; `trace.CallResidual` is gone.  Every kernel's trace is
    unchanged (NM).
- Landed (`d796007513d`, pushed; merge checks green): calls in traces.
  - Snapshots describe a stack of frames, each named by its frame
    pointer's trace value, with an explicit restore action per slot.  An
    exit rebuilds every frame, and the verifier checks ownership per frame
    (RC).  A return's retirement of a frame is read from the declared
    `DeadFrame` operand (RC).
  - Exact, bound-method, plan and `__init__` calls inline with real frames
    and their returns, to depth 8.  The default mode records through the
    calls it can inline (IN).  A default-mode rule drops a trace that calls
    the binary arithmetic leaves out of line, which costs more than the
    interpreter's inline bodies, until those leaves are visible
    (§8.1 item 1).
  - The arms that refused call-carrying loops once they inline: the
    generator copies rows with struct operands, second payload words and
    named parameters (88 rows without a copy fell to 13).  Attribute
    writes no longer leave owners, and leaf cases settle past a cold raise
    (AC).
  - Over the 29 kernels the compiler builds 92 loops (tj92: 36) and
    refuses 34; recordings ended by a call fell from 307 to 110.
    Instructions per loop, tracing on over off: geomean 0.991, no kernel
    above 1.008, float 0.958.
- Landed (`3d6f305aa59`, pushed): the checkpoint.
  - A generic arm in a trace keeps its word's adaptation counter, so a
    traced word still adapts (AC).
  - The Makefile lists every evaluator header an object includes, checked
    by a test; the debug-build leaks are the bounded feedback tables,
    which `-R 6:3` accepts (FU).
  - `test(...)` facts are necessary by default; only a row declared
    `test(...) decides` folds to true or serves as a kind guard (39 of 54
    declarations).  An unsound fold of `compact_ascii_str` had crashed
    release builds with tracing `always` (IN, TF).
  - A trace candidate fixes, or reads, every immediate its adaptation
    chooses it by, checked by the generator.  The membership arm
    `TestBranch.Set` had stood in for set `==` and `<=` (WR).
- **Checkpoint, 2026-11-30.**  Full suites at `72ff17ccfde` (176,512
  tests: release off, on and always; assert always; clang on) fail only
  `test_ir`, which named the renamed arms; `3d6f305aa59` fixes the test
  and it passes in all five.  Timing against `3e5affd9dde` (all-29, two
  rounds, CPU 15, same session): the interpreter 0.997, the default mode
  0.980 (0.992 without golden's nbody outlier), the default mode with
  tracing on 0.991 of golden's default mode and 1.000 of golden's with
  tracing on.  Kernels over 5% are within 0.6% by instruction count.
  Tracing on costs 1.010 of tracing off: the arithmetic rule and the
  refusals keep the hot loops untraced.  Readout: loom artifact
  `tj93-readout`.  Awaiting the user's call on promotion and on
  `PYTHON_TRACE`'s default (recommended: promote; tracing stays off).

Plan, rules and briefs: `E59/tj93`.

**Closed: tj92, the first tracing JIT, 2026-11-29 to 2026-11-30.**  Round
tj92 built the [JIT design](design/jit.md)'s first tracing JIT on the
ir91 golden; it is the selected runtime at `3e5affd9dde`.
- Landed:
  - the frame push writes the thread's stack pair as two scalar stores
    (SV; spectral_norm −12% cycles);
  - the backedge counter in the `py.Jump.Warm` copy and the trace manager:
    thresholds, penalties, blacklisting, the trace table, patching and
    reclamation (TM);
  - recording into a path log in the observing evaluator, `-X trace_dump`
    and `-X trace_log`; the normal evaluator's arms are unchanged (TR);
  - the backend: an SSA trace IR with its verifier, a generated op table
    (47 ops in machine code, 205 called out of line), linear scan,
    x86-64 emission, exits that write the frame's homes, unwind and perf
    map (BK);
  - the join of recording, manager and backend into one path: a hot
    backedge starts a recording, and a closed log is compiled and
    installed (JN);
  - templates from the register families and compilation from the log:
    142 of 364 arms are traceable, and closed logs compile, install and
    run (TP);
  - effects name the fields they write; a bare `writes` is refused
    outside rows that run Python (EF);
  - reference-evaluator coverage: 275 arms covered, 77 uncovered and 12
    mismatching on release, the mismatches from arms that read operands
    their declarations do not state (RX);
  - the optimizer: CSE of pure ops, loads and guards, store-to-load
    forwarding, refcount elision, dead-code removal and snapshot sharing,
    with verifier checks of ownership at every snapshot and of every
    removed guard. Traces with and without it give the same results and
    object counts under thousands of forced exits. On the test loops it
    removes a few instructions (attribute_read 68 → 64) and halves the
    snapshots; most of the reduction comes from folding as the log is
    compiled (OS);
  - named, typed operands: an arm names the elements of a family's list
    operand in its signature (`arm py.Call.Len(args: [obj: Src])`), so a
    leaf cannot read an element the arm does not declare; types state what
    the translator guarantees (`Src<list>`, `Index`, `Exception`, enum
    subsets) and are asserted in assert builds. A generated
    `_PyRop_ArmAdmits` replaces the specializer's hand-written count tests.
    The reference evaluator's mismatches fall from 12 to 1 (OP);
  - log replay: tests save a loop's log and recompile it in-process, with
    perturbed facts, cases or length; no perturbation crashes the compiler
    (LP);
  - trace-compiler coverage of loops without calls: spans whose length is
    a constant of the word (`Unpack.Tuple`, `Build.Tuple`), feedback
    fields read at compile time, and the list store's lock edge (TX).
    16 of the kernels' loops compile (13 before): fannkuch,
    unpack_sequence and regex_compile are new. unpack_sequence's trace
    runs 0.61 of the baseline copy's instructions;
  - the optimizer's passes are linear in trace length: the refcount pass
    that took 3.6 G instructions to compile unpack_sequence's 400-word
    trace now uses a write index and per-value naming lists (OS);
  - leaves take values, never homes: a leaf reads a value the arm passes,
    returns a value the arm publishes, or takes a value span; the generator
    refuses a leaf parameter that names a home (FA);
  - side traces: an exit taken often records from its word, compiles with
    the root's templates and links back to the root's header; an inner
    loop's end exit grows the rest of the outer iteration, so nested loops
    form trees; 100 side traces per root, depth 8, blacklisting and
    unlinking of a whole tree. A linked transition goes through memory
    (about 326 instructions), which costs more than an exit to the copy on
    a branch that alternates, so side traces move kernels by under 0.1%
    until a compiled transfer replaces it (SL);
  - the review's local defects: a use after realloc, a borrowed result
    taken as uncounted, compare/guard fusion blind to snapshots, quadratic
    fact lookup, a proof check that dropped work, an unbounded spill frame
    (now one page, with spill slots reused) (CX);
  - calls in traces: a row that runs Python flushes the frame's dirty
    homes first (they become committed), drains finalizers after, and
    checks that the callee did not disturb the frame; a call the log
    entered or ran is a residual call from the trace; continuation exits
    finish a word in the template evaluator; one visitor walks every
    reference a snapshot holds. Call leaves take the callable as a value,
    and the call helpers take it as a borrow. 70 kernel loops compile
    (16 before). No inlining yet (CL, CV).
- Tracing `on` against `off`, instructions per loop over the 29 kernels:
  1.13 geomean (spectral_norm 1.58, regex_compile 1.49, float 1.27,
  generators 1.99, unpack_sequence 0.83). A residual call is a nested C
  activation of the evaluator, dearer than the interpreter's own frame
  push; generators pay in recording even without calls; a plain int
  loop's trace calls six leaves per iteration.
- Tracing `on` at parity (TO): three rules of the default mode stop
  losing traces: a recording ends at a call into Python (until inlining);
  a generator abort returns the frames below to their evaluator (they had
  stayed in the observing evaluator: generators' 2x) and blacklists the
  loop; a tree that exits more than once per four header passes is
  unlinked and its loop blacklisted. Instructions on/off: 0.993 geomean,
  no kernel above 1.004; unpack_sequence keeps 0.81. Most kernels now run
  no trace in their hot loops, so tracing gains little until inlining.
- The trace compiler's pass framework (PF; loom artifact
  `tj92-pass-framework`): one walker over every reference an instruction
  holds; cached analyses (roots, facts, uses, writes, the alias query
  bounded) with declared invalidation; a rewriter whose edits commit in
  one compaction; rules at emission in LuaJIT's FOLD form, which now hold
  the log compiler's folds; a static registry with a mask bit per
  optional pass (mask 0 is optimization-free), dumps and verification
  after each pass, and a scaling test over every pass and the allocator
  (each grows 3.9-4.1x per 4x step; a forced quadratic path fails at 12x).
  `trace_opt.c` became one file per pass; `InternalDocs/trace_passes.md`
  is the guide, with a template and a checklist for adding a pass. Every
  kernel's trace is unchanged.
- One authority for facts (FX; loom artifact `tj92-fact-authority`): the
  op table's rows carry the facts they require of their operands, the
  facts they guarantee of their results and the facts a guard establishes,
  generated from the `.rop`; one positional analysis replaces the three
  that overlapped; assert builds prove every required fact, phi class and
  uncounted claim. A raw float reaches an exit only when it cannot be a
  NaN, so exits never allocate. The assert-only refusal of
  `AddElement.Append` logs was a snapshot closing spent operands twice.
- A crash in debug builds only, in a traced `getattr(sys.flags, ...)`
  loop: the backend's counted-reference dup reread a caller-saved register
  after its call; the call now returns the word (RB).
- Before calls in traces, the full suites passed with
  `PYTHON_JIT=always PYTHON_TRACE=always` on release (176,221 tests) and
  assert.
- The join at `ed48f9c1853`: release and clang with `PYTHON_JIT=on
  PYTHON_TRACE=on`, and release with the JIT off, pass (176,397 tests
  each). Release and assert with JIT and tracing `always` fail one test,
  `test_external_inspection`'s popped-frame check: in tracing's test modes
  a recursive call in a trace runs as a nested activation of the
  evaluator, which the remote unwinder rightly marks `<native>`. The
  test's child now runs tracing's default mode (`3e5affd9dde`); the module
  passes on release and assert in every mode.
- Timing on CPU 15 against the golden in one session (all-29 geomean,
  tj92 / golden): the interpreter 1.001, the default mode 1.003, the
  default mode with tracing on 1.001; tracing on against off 0.998.
  unpack_sequence (1.13-1.19 in every mode) and logging_silent (1.12 in
  the default mode) run the same instructions as the golden: their cycles
  move with code placement across the round's builds.
- Calls refuse most of the remaining loops (frame events in 94 loops;
  rows that run Python in about 30 more).
- An independent review of the trace compiler (loom artifact
  `tj92-tc-review`) found the structure sound and named what to fix before
  more optimization: one walker over every reference a snapshot holds,
  one authority for facts that the verifier proves, folding behind the
  optimizer's emission interface, bounds on alias queries, and six local
  defects.
- The user promoted `3e5affd9dde` on 2026-11-30 (loom artifact
  `tj92-readout`), with `PYTHON_TRACE` off by default until timing of the
  default mode shows tracing pays.

Plan, rules, briefs, reports and evidence: `E59/tj92`.

**Closed: ir91, the JIT design's preparation work, 2026-11-28 to
2026-11-29.** The user
approved the [JIT design](design/jit.md) and asked for all of its
preparation (§8.1, the DSL on JIT-visible primitives; §8.2, the runtime
model) before any tracing work, then a golden checkpoint if the
interpreter and the default `on` mode are within a few percent of the
golden (otherwise fix the regressions first).  Frame-locals writes park
the old value (not read-only); the finalizer queue goes ahead.  A unit
designs the source layout first, so new code does not grow god files.
- Base `pyjit/golden` `1b22f7f63c7`; integration branch `pyjit/ir91`
  (worktree `BASE/worktrees/ir91`, builds `BASE/ir91-*`); evidence, plan,
  unit rules and unit table in `E59/ir91` (`plan.md`, `common.md`,
  `int/agents.tsv`, `coordinator.md`).
- Landed in `pyjit/ir91` (`32c618f03d7`, pushed; promoted as the golden):
  - the source layout (FL's design);
  - debuggers refuse to jump a caller with a call in flight, and the
    redirect machinery is gone (RJ);
  - frame-locals writes park the old owner and set a `disturbed` byte (PK);
  - the f_lineno jump analysis moves to `Objects/frame_jump.c` (MV);
  - `.rop` bodies are written in namespaced SSA, and shared rows move to
    `register_ops/lib` (SS);
  - generic call sites record their callable and a count (CF);
  - the call anchors are gone, and home borrows cross `runs_python`, polls
    and releases (PK): interpreter arms shrink by about 9,800 instructions;
    dynamic instructions per loop fall 0.4-0.8%, with deltablue up 0.2%;
  - every speculation edge carries a frequency and a resume label, and cold
    placement comes from declared frequencies (SC);
  - layouts with C binding checks, field operations, feedback entries as
    layouts, and facts defined in `lib/facts.rop` with kills derived from
    their fields (LF);
  - allocation failure is implicit: generated cold edges and raise points
    replace 19 error edges, 6 points and the `raises` of 16 arms (AF);
  - the finalizer queue: Python never runs inside a release, and finalizers
    drain at defined points; hot arms pay one compare and branch at drained
    exits; dynamic instructions per run within +0.3% (FQ); full suites
    green on release `on` and assert `off` and `always`;
  - the contract documents and the language reference describe this
    runtime (DC, first pass);
  - `obj.Allocate`, `obj.InitField`, `frame.Allocate` and the bounded loop
    `cf.Each`; 20 hot helpers become macros over layouts (iteration steps,
    feedback readers, boolean checks, exact frame pushes) and their C goes;
    facts are written as the tests that compute them (AE); the exact
    pushes move their operands as one range, `frame.Deliver` and the
    call-word readers are macros, and dynamic instructions per run stay
    within 0.5% (JIT off, five benchmarks);
  - 18 more helpers become macros (VH, three groups), with a `Maybe<V>`
    field kind for cells; about 45 more wait for constructs the language
    lacks;
  - named C constants, `I8` scalars, acquire fields, field casts, view
    layouts, macros that run under an object's lock (`locked(v) else`),
    allocator-set fields; eight more helpers become macros, among them
    `Build.Tuple` and the locked list store (VX1);
  - inline-values, slot, dict-keys and managed-dict views, a type view
    fact, guarded words, locked slot stores and possibly vacant homes; 25
    more helpers become macros, and dynamic instructions stay within 0.15%
    (VX2);
  - a reference evaluator runs arms from the checked program against the
    build, through a generated table of every leaf: 124 arms covered with
    no mismatches (RE);
  - a release that may drain the finalizer queue is a reentry for the
    verifier, and non-draining releases say `releases(nodrain)` with
    evidence; this fixes a return that read its head before a draining
    close (a fatal error when a finalizer turned tracing off), exit drains
    that preceded pending closes, and specialized attribute stores that
    never drained (FX);
  - parked frame-locals owners live in a private array that Python cannot
    reach and close at the frame's next poll; thread-state clear drains in
    upstream's order and hands waiting entries on; the jump setter refuses
    another thread's frame first; queue entries carry a state; legacy
    `tp_del` and Python-running watchers go through the queue; list items
    and cells follow upstream's free-threaded protocols, not yet compiled in
    a free-threaded build (FR);
  - the call protocol and the leaf bodies move out of `ceval.c` and
    `ceval_shared.h` into `ceval_call.{h,c}` and `ceval_leaves.{h,c}`;
    `gc_trace` becomes `gc_verify` (MVL);
  - one flat SSA model for every generator pass; the C lowering reads the
    verifier's facts at each point, so a fact killed by Python is not used;
    facts, their arities and implications are declared once; operand range
    moves are a declared operation, `own.TakeRange`; the generator shrinks
    by 547 lines (FM);
  - the design and contract documents describe these landings (DC, second
    pass);
  - `leaf` and `pure leaf` declarations replace `extern helper` (289
    leaves, 16 pure, checked by the verifier), and the primitives that
    bind opaque C are classified as leaves, field operations or macros
    (LR);
  - the reference evaluator models critical sections and the build's
    shared feedback header, so all 129 swept arms agree with the build on
    release and assert, where 67 had aborted on harness faults;
    `ShapesBuilt` is a named constant; the getattr frame leaves declare
    `releases(nodrain)` (RF);
  - the documents describe the flat model, the declared facts,
    `own.TakeRange` and the leaf declarations (DC, third pass).
- Early full suites at `c5e913978e1` pass on release `always`, assert
  `off` and clang `on`.
- A whole-round review (one Opus unit; codex was at its usage limit) is in
  loom artifact `ir91-review`.  It found three drain-order defects in rows
  and the generator, runtime defects in frame parking, thread-state clear
  and the jump setter, free-threaded protocol gaps, and design debts: a
  nested model under the SSA text, a second fact engine without kills, a
  recognised loop idiom, facts declared twice, and 76 primitives that bind
  opaque C.  Each is assigned to a fix unit before the checkpoint.
- Interim timing at `8ddfec25959` (all-29, two rounds, CPU 15): the
  interpreter runs 0.982 of the golden's time and the default `on` mode
  0.983 warm (1.016 cold).  spectral_norm (1.28 with the JIT off) and
  coroutines (1.10) run the same instructions with more back-end stalls in
  three reshaped arms; the join re-measures them with four rounds.
- The checkpoint: full suites and timing as above; the round's summary is
  `E59/ir91/readout.md`.

**Closed: rir90, 2026-11-24 to 2026-11-28**
([plan](design/proposals/rir90.md)). The user decided that semantics move
from the stack uops to a register instruction set designed as V8 would
design one:
- stack bytecode becomes transport, lowered at first call;
- register instruction families carry all behavior, defined in a typed
  language that generates the interpreter, function forms, templates,
  stubs and the tracer's SSA.

Astra's [design](design/proposals/rir90-astra-design.md) and
[addendum](design/proposals/rir90-astra-addendum.md) back the plan. By
the end condition agreed with the user, the register IR and the
interpreter hold no reference to the stack at step D, and tests check it.

`pyjit/rir90` at `1b22f7f63c7` (pushed; OB, JX, TI, EP, LR, CO, GN, FP, OM, LY, JT, J1, HS, J2, J3, J4, TR, J5, CR, JC, HT, CL, MS and GF merged, below) holds:
- the foundation: F0, the language; F1, its checker; F2, the generated
  products; F3, the stack-op translator; P0, per-arm tables;
- the pilot families: locals, constants and `Move` (P1), `Add` (P2),
  `GetAttr` and `GetMethod` (P3), `Call`, `InitResult` and `Return` (P4),
  and truth, branches and jumps (P5);
- the freeze: PT, TT, EC, SSA, the frozen language (LF), CA, HN, IL and TM
  ([plan](design/proposals/rir90.md));
- W1: global loads (GR), namespaces and imports (NS), items and slices (IT),
  functions and intrinsics (FN), displays and unpacking (DP), comparisons,
  containment and test-and-branch (CP), cells (CE), attribute writes, super
  and special lookups (AW), numeric operators (BN), text, length and
  patterns (TP);
- W2: keyword and expanded calls (KC), iteration (FI), exceptions (EX),
  resume and polls (RS), send, yield, awaitables and async iteration (SY),
  throw completion, async-for end and context exit (TC);
- LO, the last inherited handlers:
  - IR_JUMP becomes `Jump.Trailing`, an arm declared to belong to the
    instruction before it;
  - a word that is never emitted, such as NOP, takes no handler;
  - line and instruction events are `displacing` arms with a `dispatch`
    exit, which the checker refuses in any other arm;
- the known failures fixed once: settrace jumps refused by design and raw
  value bits gone (KF), tests that deletions cannot break, with STACK_ONLY
  derived (TS);
- PS:
  - stack opcode numbers are pinned to upstream's table, so ports no longer
    bump the pyc magic number (64451);
  - register handler ids are dense and independent of stack numbers, with
    generated maps between the two spaces and range asserts;
  - an assert build with every id shifted (`PYJIT_IR_ID_BASE`) runs the smoke
    set at integration points;
- D's steps so far:
  - the stack-op schema is a Python table (`stack_ops.py`) that the opcode
    generators read, and the `.rop` externs are the one declaration of each
    C row;
  - `bytecodes.c`, the stack-semantic generator and their tests are deleted;
    the arms are dense from id 1 (294 handlers);
  - specialization statistics are kept by register family and arm;
  - instrumentation was stated by handler (replaced by OB, below): a word's monitoring state was its
    handler, its observed twin, or a line or instruction wrapper over either,
    and the opcode-indexed event tables are deleted;
- WF1-WF3: the `.rop` language declares each family's homes, vacant parts
  and per-edge states (`vacant(...)`, `Out<G>`), and the generator emits
  them as a homes view of the word format.  The verifier, the `f_lineno`
  planner and the outcome readers read that view; the stack-shaped outcome
  tables and the verifier's dead owner-program paths are deleted.  This
  fixes three classes of wrong answers in the old planner: a completed
  value reported NULL, an IterClose cursor never named, and a keep-mode
  BranchTruth jump reported as retired;
- D's commit A: the planner and the verifier find a word's fall-through
  edge in its declared normal edges, not in stack scope-exit and
  jump-always tests;
- WF4: the register format keeps no stack field; the translator reads its
  own stack format, generated from `stack_ops.py` into a header only the
  translator includes, and derives an arm's stack row from its word format;
- D's step 6, first part: `test_ir_no_stack` scans every runtime source
  under `Python/`, `Objects/` and `Include/internal/`, less the compiler,
  translator and opcode schema, and fails on a stack op name, a
  handler-to-opcode map or a stack-shaped field; its exceptions name a file,
  its functions and a reason, and fail when stale.  The handler-to-opcode
  maps and the `shadow` field are deleted, and the `.rop` sources have no
  `ops(...)` clause;
- PAR: the tests that expected stack specialization names (`test_embed`,
  `test_type_cache`, `test_pyvalue`) ask which register arm a word runs;
- D's correction of a root error: item 6 had moved the `.rop` `ops(...)`
  clauses into `stack_ops.py` as a static stack-op-to-family table, which
  the user had ruled out (no fixed lowering per stack op).  The table is
  deleted; the stack-op schema keeps encoding facts only, every stack op
  the compiler emits has a translator rule, an op without one is refused,
  and a test checks that a translator rule emits every family;
- D's item 7: the test disassembler (`test.support.ir_dis`) yields one
  record per word, with the arm, its operands by declared name, kind and
  role, its edges and its origin offset, decoded from declared exports;
  its 26 test modules check arms, and `test_ir_no_stack` scans it;
- D's item 8: the checker refuses an arm that switches frames without
  declaring that it runs Python (ten definitions had lost that fact in
  their ports), and tests read the IR's declared enums by name.

D is closed: the register IR and the interpreter hold no reference to the
stack, which is transport only.

Interpreter-performance wave 1 is merged:
- DBG: the Py_DEBUG and Py_STATS builds run again.  A home store is checked
  by the declared type of the part it writes, so a loop cursor's tagged
  index no longer aborts the debug build at bootstrap, and a nested
  activation starts with a defined handler for the statistics;
- TB: the generator emits tighter arm bodies.  A guard's facts hold for
  the rest of its block, so a value a guard proves inline or immortal is
  not closed; the poll tests its flag inline; the integer and float arms
  decode each operand once; call anchors are scalar locals;
- INL: `ceval.c` holds the interpreter, the function forms and stubs
  compile in their own unit, and the hot helpers are declared always
  inline, with no global compiler flag.

From wave 2, SP's first part is merged: `Call.PyGeneral` and `ForIter.Gen`
are the ports of CALL_PY_GENERAL and FOR_ITER_GEN (a `for` over a generator
enters its frame in the same activation), and SP's coverage list names the
arm that covers each of golden87's specializations.  Twenty have no arm, a
breach of the port rule; SP's item 4 ports them, except floats' power, which
AR ports.  The id-shifted guard build had stopped importing
`test.support.ir_dis`, because the handler-name export assumed that every
id below the shift had a name; an id with no handler now has the name None.

PL is merged.  Each span arm's word length and element positions are
constants of its declared layout, so no hot path decodes span geometry.
Unpack writes its items straight into its homes, in target order: the
heap owner buffer, its reversal and its second pass are deleted.  A tuple
unpack cannot fail; a list is checked again under its lock before any
write; the generic and starred forms stage their items in a tuple, so a
wrong length or a raising iterator leaves every home unchanged.  The arm
publishes through a C park of 16 homes and holds a longer source by a
count; frame temporaries reserved at lowering would replace it, which
needs a language change (on the freeze list).  Measured on CPU 1 (cycles
of golden87's): unpack_sequence 2.91 to 1.83, nbody 1.91 to 1.53,
spectral_norm 1.87 to 1.28.

MV is merged: no parallel move is solved at run time.  A retirement is its
own family (`Retire.Close`), which closes its sources and moves nothing;
the translator orders a move's pairs at lowering so each destination is
vacant when its pair runs, and each cycle becomes a `Rotate.Cycle` word;
the unwinder's ingress recipes are sequenced the same way.  The run-time
solver (`_PyFrame_ParallelMove`) is deleted.  Generators run 2% fewer
instructions and about 7% fewer cycles; IP's estimate for this cause was
five times too high, and generators' excess (1.62 of golden87's
instructions) is still inside `ir_evaluate`.

AR is merged: a mode operand selects its arm.  The `.rop` language states
an arm over the members of an enum operand (`over(...)`), and the checker
expands it into one arm per member, so every product sees ordinary arms.
BranchTruth has an arm per sense, Binary.Float one per operator (power
among them, admitted for a positive finite base and a normal result),
Binary.Int one per hot operator and a rest arm, and Compare and TestBranch
one per relation.  The generator emits a C enum for every declared `.rop`
enum, and the hand-written duplicates are deleted.  There are 366
handler ids; the id-shifted guard build passes at base 96.  Measured on
CPU 0 (cycles of golden87's): nbody 1.90 to 1.76, spectral_norm 1.83 to
1.67; the float and branch micro-loops run 7-12% fewer instructions.
nbody still takes 1.58M branch misses per run against golden87's 1.08M,
from some other cause.

A refleak run (`-R 3:3`, 16 modules) finds no reference leak, and the same
memory-block growth before and after TB (a backlog item).

No word runs an inherited handler. The last merge check passed the smoke set
on release and assert, and the verifier reports no error over 108,927 code
objects. The full suites at `0a81f42d9bf` (release and assert, JIT off)
failed only the three stale specialization tests PAR then fixed, and the
id-shifted guard build passes at `d8cb2109192`. Ports keep the old
handlers' object locks and turn every old specialization into an arm.

Interpreter first (user, 2026-11-25): port every op, reach test parity, then
interpreter performance parity with golden87 (within 5% on the timed
geomean, JIT off); only then the JIT. Units run the tests their branch
touches; root runs the smoke set at each merge and full suites at the wave
join.

Interpreter timing at `d8cb2109192` (measure.py, both JIT off, all-29, two
rounds, CPU 15): rir90 runs **1.559 of golden87's time**.  C-heavy work is
near parity (pickle, unpickle and xml_etree_parse 1.04, json 1.08-1.10);
pure-Python kernels are far off (nbody 3.18, unpack_sequence 3.01,
spectral_norm 2.01, generators 1.88, chaos 1.86, nqueens 1.85).  nbody
executes 2.05 times golden87's instructions at an IPC of 2.06 against 3.08;
`ir_evaluate` takes 60% of its time and out-of-line routines most of the
rest.

IP's [diagnosis](issues/register-semantics59/rir90-interp-diagnosis.md)
(1.563 of golden87's cycles, 1.407 of its instructions): rir90 executes as
many words as golden87 or fewer, with the same dispatch, so the excess is
in the handler bodies.  The causes, by expected gain:
1. GCC outlines `static inline` helpers because `ceval.c` holds the loop,
   the function forms and the stubs (about 35k generated lines); raising
   the inlining budget for that unit alone gives 1.396.  Blanket inlining
   is worse (1.467).
2. Arm bodies are heavier even when inlined (7-22 cycles per hot arm):
   closes of operands a guard proved inline, address-taken aggregates,
   values kept live for cold exits, mode operands read at run time;
   10-15%, up to 19%.
3. Unpack goes through a heap buffer with span geometry decoded at run
   time: about 5%.
4. Missing arms (CALL_PY_GENERAL, FOR_ITER_GEN, BINARY_OP_POWER) and a
   parallel move solved at run time: 1.5-2.5%.

First-call lowering costs nothing in steady state.

Interpreter timing after wave 1 (`c2071606f67`, measure.py, both JIT off,
all-29, two rounds, CPU 15): **1.340 of golden87's time**, from 1.559.
nbody 3.18 to 1.85, chaos 1.86 to 1.37, float 1.79 to 1.34; unpack_sequence
(2.96) and generators (1.82) wait for wave 2.

SP's item 4 is merged except its last group.  Fourteen native calls
(`isinstance`, `len`, `list.append`, the builtin and method-descriptor
forms and the type, str and tuple constructors), the general bound method,
the generator-function form of `Call.PyGeneral`, and the property,
overridden `__getattribute__` and Python `__getitem__` frames each have an
arm, selected by adaptation where golden87's specializer chose them.  Over
the all-29 kernels, `Call.Generic` runs 1.3M words where it ran 13.2M.
`FOR_ITER_DICT_ITEMS` is held: golden87's form skips the unpack word that
follows it, and the port wrote that word's homes without declaring them
and added a verifier exception for its computed jump.  Its register form
is a fused for-loop step with both destinations declared at lowering (on
the freeze list); it is the one golden87 specialization without an arm.
There are 401 handler ids; the id-shifted guard build passes at base 96.

Interpreter timing after wave 2 (`25e88d21f6e`, measure.py, both JIT off,
all-29, two rounds, CPU 15): **1.191 of golden87's time**, from 1.340.
unpack_sequence 2.96 to 1.85, nbody 1.85 to 1.37, generators 1.82 to 1.39,
spectral_norm 1.79 to 1.41, comprehensions 1.47 to 1.16, nqueens 1.49 to
1.12.  Eight benchmarks are within 10% of golden87; json_dumps (1.03 to
1.13) and logging_simple (1.15 to 1.20) are slower than after wave 1.
The join's full suites (`25e88d21f6e`, release and assert, JIT off and
always) found two faults.  `test_value_slots` asserted that a plain
attribute read goes through the type's getattro slot, which SP's
`GetAttr.Generic` no longer does (behaviour unchanged; the test reads
through `getattr()`, `6b74f9f0cd6`).  With the JIT on, four modules
segfaulted: SP left `GetItem.ListSlice` compiled as a stub whose miss
calls a generic stub that its split family no longer has (JX, below).

**OB, merged at `58712a90555`, 2026-11-26** (user decision): observation is
a mode, not IR.  Every arm of an event family had an observed twin with
its own id, and line and instruction hooks displaced words in the
executing copy: upstream's in-place instrumentation restated per arm.  Now
an observed code object's frames run in a second compilation of the
evaluator (`Python/ceval_observing.c`), which sends each event family to
its observer and reads line, instruction and event bits per word from the
code's observe table.  The words, the handler ids (401 to 302) and every
reader carry no monitoring; `DISABLE` clears a bit and rewrites no word,
and specialization survives a tool's coming and going.  Frames switch at
RESUME (the observed mark fails the existing version test), at the poll
after a change, and by the stop-the-world walk that redirects each
running frame's resume point.  The normal path's instructions are within
0.3% of before; coverage-style monitoring runs 1.2 times the old cost and
`settrace` line tracing 0.7 times.  A change made by a finalizer or a
native call in the middle of straight-line code reaches the running frame
at its next switch point, not at the next instruction (`674dc7aff6b`
states it in `test_pyvalue_release`).

**TI, merged at `605de9c1891`, 2026-11-26** (user approval; gcc 15 or
clang required): the interpreter is tail-calling.  Each generated arm is
its own function and dispatch is a guaranteed tail call through the
table, so each arm gets its own register allocation in place of one
computed-goto function with a 6,920-byte frame that spilled hot values.
The normal and the observing evaluator are two tables of tail functions
from one template (`Python/ceval_evaluator.h`).  The computed-goto
evaluator is deleted, and configure refuses a compiler without `musttail`.
GCC's tail functions save no callee-saved register; frame pointers are
kept for profilers.

Interpreter timing with OB, JX and TI (`605de9c1891`, all-29, CPU 15, JIT
off): **1.126 of golden87's time**, from 1.191 after wave 2.  Five
benchmarks are within 5% and thirteen within 10%.  Generators (1.39 to
1.20), nbody (1.37 to 1.12), raytrace (1.28 to 1.07) and coroutines (0.98)
gained most; unpack_sequence (1.57), logging_simple (1.27) and the
deepcopy family (1.10 to 1.21) are furthest.  spectral_norm and the
logging benchmarks move by up to 20% between builds that run the same
instructions: code layout, which comes last as one rule.  On seven kernels
the interpreter runs 1.23 times golden87's instructions, so the next work
is the instructions the arms run (LR, below).

**JX, merged at `29f34da48fb`**: SP's `edb30efc8e3` left
`GetItem.ListSlice` planned for the JIT with no generic stub to miss to,
so a miss jumped to address 0.  Every arm that can miss is now unplanned
when its family's generic is split, and the generator refuses a planned
miss with no generic stub.  `test_rop_ssa` judges a declared jump by its
target, which removes a JIT-always failure that predated SP.

**EP, merged at `4e30a01dc66`**: the frame entry and generator send do
only what the design needs.  A gdb trace of each path against golden87
found the C entry and `Return.Empty` at parity; the excess was elsewhere:
- frame start was a separate tail function, so it is now inline in each
  arm that enters a frame, from one shared body;
- the recursion budget was checked twice per call, so it is now checked
  once, in the frame start, with an identical `RecursionError`;
- `Send.Gen` entered its generator through an out-of-line routine, so it
  now enters in place;
- `Call.PyGeneral` repeated the binder's fit test, so it now takes the
  binder's refusal.
generators runs 1.353 of golden87's instructions (from 1.469) and
logging_silent 1.132 (from 1.187).

**LR, merged at `cc9cebf5e6a`**: lowering rules for the arms' fast
paths, each stated once in the generator and applied to every arm it fits:
- a span publish is written straight through the arm's constant layout;
  a displaced count that reaches zero hands the rest to an out-of-line
  routine, so no code runs before the publish is complete;
- a close whose count reaches zero before a dispatching exit leaves the
  arm by a tail call to one routine, so 53 hot arms have no call frame;
- a signed branch target is decoded by two shifts.
On seven kernels the interpreter runs 1.144 of golden87's instructions
(from 1.233); unpack_sequence runs 0.96 (from 1.47).  A fourth rule, in
which a rare constructor fallback leaves by re-running the word, cost
instructions (GCC moved the interpreter state around the call) and was
dropped.

Interpreter timing with EP and LR (`cc9cebf5e6a`, all-29, CPU 15, JIT
off): **1.086 of golden87's time**, from 1.126.  Ten benchmarks are within
5% and seventeen within 10%.  unpack_sequence runs 0.93 (from 1.57),
nbody 1.01, float 1.09 and spectral_norm 1.10; generators (1.20 to 1.29)
and deepcopy_memo (1.10 to 1.18) are slower at fewer instructions
(generators runs 1.33 of golden87's instructions), as layout moved them
before.  The logging benchmarks (1.22) and the deepcopy family (1.16 to
1.18) are furthest.

**CO, merged at `06d904c0305`**: generic attribute sites cost what
golden87's do.  A module function called as a method adapts
(`GetMethod.Module`, golden87's LOAD_ATTR_MODULE).  The other generic
sites in the logging, deepcopy and chaos benchmarks run generically in
golden87 too, but an unadapted attribute read ran the specializer's
descriptor analysis on every execution, about 700 instructions, to decide
whether to enter a getter's frame.  A cheap necessary condition now comes
first (the type's getattro and its cached lookup of the name), and a build
with assertions checks that the full analysis agrees whenever it refuses.
`fr.f_back` takes 543 instructions (from 1113; golden87 389);
logging_simple runs 628M instructions per run (from 690M).

**GN, merged at `05acd1caa12`**: a delegation chain moves in one
transfer.  A send to a generator that delegates by `yield from` or `await`
enters the deepest plain level directly, and a yield from it suspends every
plain consumer above it, as golden87's `gen_resume` and `gen_yield` did.
`Send.Gen` and `YieldFrom.Delegated` declare their chain roles and the
checker verifies them; the language still states one frame switch per
exit.  The walk stops at a level the evaluator would not skip into:
observed code, stale instrumentation, a pending event, a JIT level.  The
free-threaded build keeps one level per transfer, as golden87 did.
generators runs 1.197 of golden87's instructions (from 1.326) and
coroutines 1.015.  Closing a suspended chain 5,000 levels deep recurses in
C and overflows a 256 KiB thread's stack, with or without the walk (a
follow-up).

Interpreter timing with CO and GN (`05acd1caa12`, all-29, CPU 15, JIT
off): **1.106 of golden87's time**, against 1.086 before them.
generators runs 0.98 (from 1.29) and logging_format 1.09 (from 1.23), but
deltablue (+21%), logging_silent (+25%), coroutines, spectral_norm,
comprehensions and go (+10-12%) are slower at unchanged instructions.
The cause is not the code: logging_silent takes 29M L1 instruction-fetch
misses per run in the timed binary, and 0.9M in each of four bit-identical
copies of it (golden87 0.9M).  About one binary file in ten to fifteen
lands on physical pages that make its hot code miss, deterministically
per file, and runs 10-25% slower on call-heavy kernels.  The hot loop
touches only about 7 KB of code, but on 169 pages spread over several
megabytes of `.text`.  So single-binary timings carry this lottery, and the
1.086 and 1.106 above are not comparable.  The layout rule, planned last,
now decides what timings mean: LY designs it now (pack the hot code onto
few pages, judged over many copies of each binary), and it lands after OM
and FP.  Until then root times several copies of each binary.

**FP, merged at `8624ee9d7b5`**: the arms set up no frame.  Each arm's
tail function pushed and restored a frame pointer, because the build keeps
frame pointers for native profilers.  The normal evaluator and the C rows
its arms inline now live in `Python/ceval_normal.c`, and both evaluator
units are compiled without frame pointers and with the frame-pointer
register reserved, so an arm reached by a tail call leaves it holding the
driver's frame.  perf, gdb and faulthandler stacks still reach every
activation's caller; frame-pointer walkers lose the three-instruction
driver, and the arm below a row the compiler left out of line.  Seven
kernels: 1.095 to 1.080 of golden87's instructions.

**OM, merged at `9db88900b0d`**: operand modes as member arms.  An arm may
state members over the slot classes of its home operands
(`over(locals: ...)`, temporary or local per operand); a member has the
flags as constants, so it drops the run-time flag tests and, for a
temporary destination, the load and close of a value that is vacant by
construction.  The handler writer picks the member from a generated row
by the word's flags, as V8 picks a handler per operand scale.  61 members
on the hot arms (365 handlers).  Seven kernels on OM's branch: 1.11 to
1.069 of golden87's instructions; nbody runs 0.92.

**LY, merged at `599ed3be25d`**: one layout rule.  Nineteen families
declare `hot`; their arms come first in each evaluator's section, in an
order the generator states once, so an arm added later moves none of
them.  On four copies of each binary logging_silent runs 19% fewer
cycles than before.  About one binary file in twenty to thirty still lands
on unlucky pages; only a startup remap of the hot code onto huge pages
removes that (described, not built).

Three tests compared the raw handler name a word runs, which OM's members
qualify (`Add.Int_TLL`); they now compare the declared arm
(`6f54a4f5c04`).

Interpreter timing with FP, OM and LY (`599ed3be25d`, all-29, CPU 15, JIT
off): **1.021 of golden87's time**, so the interpreter meets its goal of
parity within 5%.  21 benchmarks are within 5% and 26 within 10%.
xml_etree_process (1.17), deepcopy_reduce and deepcopy (1.10-1.11) and
chaos (1.09) are furthest; nbody (0.86) and deltablue (0.90) are fastest.
The timed binary drew a good page placement: logging_silent takes 0.91M
instruction-fetch misses, as golden87 does (0.9M).

Baseline JIT timing on the same code (`6f54a4f5c04`, all-29, CPU 15,
against golden87 with its JIT off): `always` runs 1.338 cold / 1.326 warm
and `on` 1.326 / 1.319, so the JIT runs **1.30 times the time of rir90's
own interpreter**.  Call- and attribute-heavy kernels run 1.35-1.6 times
the interpreter (unpack_sequence 1.62, raytrace 1.58, deltablue 1.57,
nbody 1.56) and generators 2.42; C-bound cases run 1.0-1.05.  At the pilot
join the JIT ran 1.04 of that day's interpreter: the interpreter's gains
since then have not reached the forms and stubs most compiled words call.

The full suites at `6f54a4f5c04` with the JIT off pass on release and
assert (`test_gdb`'s pretty-print failures excluded): test parity at this
join.

**JA, done 2026-11-26** (`E59/rir90/ja/account.md`, `design.md`): the JIT
executes 1.27 times the interpreter's instructions (nine kernels, exact),
and every cause is a mechanism, not an arm:
- frame transfers: a call and return costs 494 instructions compiled
  against 276 interpreted, with the bodies at parity; the excess is the
  switch routine, the pin, a return store every compiled frame takes, and
  `Resume.Warm` as a form;
- GN's chain walk stops at compiled frames (generators 2.01);
- forms and stubs are SysV functions with frame pointers that call
  outlined copies of rows the interpreter inlines (float multiply 90
  against 56).

The inline templates already beat the arm (`Add.Int` 22 against 54).
Prototypes bound the repairs at 1.075 of the interpreter's instructions,
and even then a form or stub word runs 6-18 instructions over its arm.  JA
recommends stencils: the interpreter's own arms compiled once more with
operand and continuation holes (copy-and-patch), so a compiled word is the
arm without its dispatch and decode, on a frame-transfer protocol that
jumps through the target code's entry table.  It deletes the forms, stubs,
resolver, switch routine and pins, and takes the templates out of the
baseline.  Estimated at 0.75-0.85 of the interpreter's instructions, not
yet measured.  The choice is the user's.

JA also found a crash from plain Python under `PYTHON_JIT=always`: a test
method that sets `sys.settrace`, then `test_patma` in the same process,
enters a compiled frame at a word that is not an entry.  The full suites
with the JIT always then showed the same fault in ten modules (the
debugger, tracing and evaluator-switch tests), each crashing in its own
worker.

**JT, merged at `ef79703336b`**: no compiled unit enters a frame at the
switch word.  Turning tracing or monitoring off redirects every waiting
frame to the switch word, which lies in no executing copy; a compiled
callee that returned to such a frame indexed the caller's entry table by
it.  The transfer now goes to the evaluator's switch handler, with the
frame's `instr_ptr` still the word that ran last.  OB had assumed only
frames that last ran in their unit meet that word.  The ten modules,
`test_remote_pdb` and the same path through `sys.setprofile` and
`sys.monitoring` pass under `always` on release and assert.

**J1, merged at `30e57cf2207`**: the frame-transfer protocol that every
JIT design needs.  A frame switch jumps through the target code's entry
table, published only while the code's newest unit is valid.  The resume
flag, the switch routine and the pins are gone: a dead code's units wait
on a list until no thread is between leaving a compiled frame and its
next switch (three stores per call and return; CPython's quiescent-state
reclamation counts a thread quiescent while it still holds a return
address into the unit).  A compiled code's `Resume.Warm` head reads
`Resume.Poll` while its entries are published, so interpreted callers
enter compiled callees, and delegation chains pass compiled frames.  The
gates found a latent fault: a compiled poll that moved its frame to the
observing evaluator resumed it at the wrong word.  On nine kernels the JIT
runs 1.117 of the interpreter's instructions (from 1.276); generators 1.02
(from 2.04).  A call and return still costs 1.42 of the interpreter's,
and nbody and unpack_sequence do not move: the rest is in the forms and
stubs the compiled words call.

**HS, merged at `f9b6d112cb6`**: three generator rules shrink the hot
arms.  A name operand is read without a release-build check; a B
operand's object test is its pointer-space test, through one helper that
asserts the full test in assert and debug builds; a span publish hands
its rest values, so the unpack arms keep no stack protector or frame.  All
29 benchmarks run 1.055 of golden87's instructions (from 1.083); every
benchmark falls but pickle and unpickle (+0.1-0.3%).  Left: the admitted-
entry tests (about 75M on 18 kernels), which need a change to how
adaptation installs an arm, and the call and return protocol.

Timing at `f9b6d112cb6` (all-29, CPU 15, against golden87 with its JIT
off; the binary drew a good page placement): the interpreter runs 1.026,
level with 1.021 before HS at 2.6% fewer instructions.  20 benchmarks are
within 5% and 24 within 10%; single benchmarks moved both ways by 5-12%
(nbody and logging_simple slower, richards, go and logging_silent faster),
as layout moves them.  The JIT under `always` runs 1.187 cold / 1.174
warm (from 1.338 / 1.326), so **1.14 of the interpreter's time** (from
1.30); generators runs 1.05 of the interpreter (from 2.42), and
unpack_sequence (1.55) and nbody (1.30) are furthest.

**The user's decision, 2026-11-27**: the baseline JIT is copy-and-patch
from the interpreter's own arms ("let's keep it clean and simple"), and the
templates leave the baseline, so each arm has one form.  The register
families stay the one statement of semantics; the generator and the build
produce the interpreter's arms and the stencils from them.  Small changes
to the interpreter's code are acceptable where they keep the design clean;
a unit records the per-arm instruction change instead of requiring
identical bytes.  The admitted-entry tests stay until the emitter settles
how a stale compiled copy meets a rewritten entry.

**J2, merged at `a620c74c5a0`**: stencils for the baseline JIT.
`Python/jit_stencils.c` compiles `generated_rop_cases.c.h` a second time
under stencil bindings: operand fields become holes, the dispatch becomes a
continuation, branches become targets, and exits become holes that are
marked cold.  `Tools/jit/stencils.py`, stdlib only, reads the object and
writes `generated_jit_stencils.h` in the build tree: each arm's hot, cold
and jump-table parts, its holes and its CFA rows.  The table also carries a
support image of the local helpers and constants.  Relocations are a
closed, declared set, and a refusal fails the build.  All 364 arms have a
stencil.  Their hot parts total 0.71 of the interpreter arms' static
instructions (`Add.Int_TLL` 31 against 41, `Binary.Float` multiply 31
against 55, `Jump.Poll` 14 against 18).  The interpreter's object is
unchanged.

**J3, merged at `592f194f11f`**: the baseline JIT compiles only by copying
stencils.  A unit is its words' stencils in order, with the holes patched
from one binding table.  Compiled code runs on the evaluator's own frame:
the evaluator enters a unit by a tail call through the code's entries, and
compiled code leaves by tail-calling the evaluator's routines (the miss to
the family's generic arm, errors to `process_error`).  The JIT's driver
loop, prologue and exit are deleted.  Calls to libc functions out of rel32
reach go through a generated PLT in the support image, and each unit has
one FDE, so gdb and faulthandler walk through compiled code.  When a word
changes arm, a `jmp` to the evaluator is patched over the start of its
copies in every unit.  The entry checks alone did not keep a stale copy
correct: the assert build caught an old arm reading a newer arm's
feedback.  With the JIT always on, the nine kernels run **0.83-1.00 of the
interpreter's instructions** (nbody 0.828, spectral_norm 0.891, richards
0.939, pickle 0.999), from 1.117.  A compiled word takes about 600 hot
bytes, and unpack_sequence takes 1.63 times the interpreter's cycles from
branch misses.  The forms, stubs and templates are no longer selected
anywhere.  Full suites at the join (175,941 tests each) pass with the JIT
off on release and assert.  With the JIT always on, one test fails on both:
`test_tracemalloc.test_get_traced_memory`, which sees about 1.5 KB
allocated inside its measured window.  It passes before J3.  Unit TR is
finding the cause.

**J4, merged at `36856b2389b`**: the old word kinds are deleted (56,394
lines removed, 988 added).  That removes the function forms and
`-X ir_forms`, the completion stubs and plans, the templates, the
assembler, the lowerings and the generator's SsaArm lowering.  SsaArm was
tested only through the templates, so the tracing tier will need a new
lowering from the families.  The four completion arms that `gen_return`
calls stay, generated into `ceval_steps.c`, and the JIT memory pool keeps
its tests.

**TR, merged at `a05d8391245`**: `test_tracemalloc` warms its assertion
helpers past the JIT's compile, specialise and recompile steps before it
measures.  The recompiles in the measured window were by design.  It found
a JIT follow-up: a superseded unit stays on its code's chain until the code
dies, up to 8 per code, because a changed word is diverted in every unit
that frames may still be running in.

**J5, merged at `caeded6d91c`**: the arms' rare paths are functions the
generator prints.
- A cold region that ends in a declared exit becomes a function that the
  arm tail-calls, shared where identical (171 functions).
- A rare case that rejoins the fast path is declared `cold` in the `.rop`
  language, and the arm continues in an outlined copy of its rest.
  GCC 15's register-preserving convention did not keep fast paths frameless.
- The JIT reaches each such function's one copy in the binary.  A compiled
  frame switch jumps straight to the callee's entry.  Stencils are compiled
  without alignment padding.

Stencil hot bytes fall 14% (195,061 to 167,743).  Per arm:
- `Binary.Float` multiply 302 to 230;
- `Return.Empty` 1,190 to 921;
- `Add.Int_TLL` 169 to 151;
- `Call.Exact` and the unpack arms barely move: what remains in them is
  inlined helper code (frame pop and clear, frame fill, item publish), not
  rare paths.

The interpreter's arms lose 6% of their hot bytes; `add_int` gains 3.3% of
its instructions from register shuffles.  Moving the publish loop's rest
out of line was reverted, because it cost unpack_sequence 7% of its cycles.
The stack protector stays.  Removing its triggers cut the protected arms
from 103 to 58; the rest need span-pointer helper signatures made
by-value.

Timing at `caeded6d91c` (all-29, CPU 15, against golden87 with its JIT
off; good page placement; `bench/rir90-j5-caeded6d91c.md` in the rir90
evidence):
- **interpreter 1.013** (from 1.026); 19 benchmarks within 5%, 26 within
  10%;
- **JIT always 1.024 warm** (1.087 cold), from 1.174; the default mode runs
  1.031;
- the JIT runs **1.011 of the interpreter's time** (from 1.144) and is
  faster on 16 of 29: nbody 0.92, spectral_norm 0.92, deepcopy_memo 0.91,
  comprehensions 0.94, fannkuch 0.94;
- slower under the JIT: unpack_sequence 1.37 (400 copies of large arms),
  logging_format 1.20, logging_simple 1.14, deltablue 1.11.

Full suites at this join (175,851 tests each) pass on release and assert,
with the JIT always on and off.

The user's direction (2026-11-27): only the default warm-up mode's
performance matters.  In that mode the JIT runs 1.018 of the interpreter's
time; unpack_sequence 1.47, logging_format 1.27, logging_simple 1.21 and
deltablue 1.14 are furthest.  Heuristics that skip the method JIT where it
will not help are welcome.  Making the common operations and call and
return fast should pay, and it helps both evaluators.

JP accounted the default mode's losses (`jp/account.md`, `proposals.md` in
the rir90 evidence).  Compiled code runs 0.92-0.98 of the interpreter's
instructions and loses it in the front end: 4-24 times the L1i fills from
beyond L2.  Three causes:
- copies of words that never ran: 20-67% of the hot units' bytes;
- `Call.Exact` and `Return.Empty`, copied whole at every call site (1,359
  and 921 bytes);
- words that flip between arms, so the whole code recompiles up to the
  cap of 8 (unpack_sequence, raytrace, regex_compile).

The user's direction (2026-11-27): fix the basic, obvious issues, as a V8
engineer would: tight generated code and the right compile and fallback
heuristics, preferring fixes that also help the interpreter.  Then one
performance sweep.  No 2 MB pages or other workarounds for code size.

**CR, merged at `94fccfcb111`**: call and return, in both evaluators.
- A call site's feedback caches its callee's slot count, start word,
  argument count and closure flag.
- A return clears a frame's fixed slots by the code's layout.
- The `.rop` language gains `outline` blocks.  `Call.Exact`,
  `Call.BoundExact` and `Return.Empty` run whole in one shared generated
  function each.  The interpreter's arm and every compiled copy tail-call
  it, as V8's interpreter and baseline code share the Call builtin.  The
  copies are 23 bytes, down from 921-1,709.
- Adaptation samples (`tick`'s due case) are cold, so every adaptive
  generic arm loses a third to a half of its hot bytes.

Results:
- A call and return takes 249 instructions with the JIT off, down from 278.
- A compiled call loop runs at the interpreter's speed: 80 cycles a call,
  down from 108.5.
- With the JIT off, the call-heavy kernels run 0.974-0.996 of their
  instructions.

**JC, merged at `a342fadb645`**: the default mode compiles what pays.
- A word that has not run compiles as a 9-byte stub.
- Feedback moves only toward generic, as in V8's ICs.  A word that would
  reinstall an arm it held before takes the family's generic arm for good,
  in both evaluators.  `Unpack.Generic` and `Binary.Generic` compute
  tuples, lists, ints and floats inline.
- A stale unit recompiles only after another warm-up, at most twice
  outside `always`.
- A code whose loop body would exceed 256 KB of hot copies is declined.
  Of the kernels, this declines only unpack_sequence.
- The `__init__` shim compiles once per process, and tail closes stay in
  the unit.

Results:
- Live hot bytes fall to 0.35-0.51 of their size before.
- unpack_sequence under `on` runs 207M cycles against 348M (`off` 205M).
- raytrace's 788k diverted exits per run are gone; its shim exits fall from
  865k to 309k.
- chaos's 300k close exits are gone.
- Cost: raytrace runs 2.5% more instructions with the JIT off (8 sites
  now generic).

Left as a design: binding a miss to a compiled generic copy.

**HT, merged at `fdec1631680`**: the per-arm instructions every arm paid.
- An arm publishes its instruction pointer before its first escape point,
  not on entry (357 arms).  The observing evaluator keeps its entry store.
- Stencil field holes carry their range, so no masks follow them.
- The poll's slow path and the int add's overflow are cold.
- `Python/jit_stencils.o` rebuilds when a header changes.

Over the all-29 kernels this saves 0.4% of instructions with the JIT off
and 0.8% under `on`.  Summed instructions: interpreter 34,080M, `on`
32,159M, golden87 32,129M.  The hot arms run at or below golden87's
handlers, except the generator path.  There, resume and yield take about
40 more instructions per item (`ForIter_Gen` 92 against 68, `Yield` 66
against 48), and the register loop body saves 33.

Designs handed back:
- a generator fast frame;
- field holes as load displacements (a new 32S hole kind);
- the calling convention.  Register-to-register moves are 9-16% of the
  arms' instructions under GCC 15 without `preserve_none`.  The levers, in
  order: a clang build, a 16-bit handler id, and CET marking.

Timing at `fdec1631680` (all-29, CPU 15, against golden87 with its JIT
off; `bench/rir90-basics-fdec1631680.md` in the rir90 evidence):
- **JIT `on` (default mode) 0.995** (from 1.031; cold 1.005), **0.976 of
  the interpreter's time** (from 1.017), and faster than the interpreter on
  19 of 29;
- unpack_sequence 1.476 to 1.023 of the interpreter, logging_format 1.273
  to 1.078, logging_simple 1.210 to 1.067, deltablue 1.143 to 1.032,
  chaos 1.044 to 0.942, regex_compile 1.066 to 0.971, coroutines 0.792,
  fannkuch 0.827, nbody 0.936;
- slower under `on`: generators 1.071 and raytrace 1.063, as well as the logging
  cases above; logging_silent reads 1.270 because the interpreter ran
  0.764 of golden87 (`on` 0.970);
- **interpreter 1.019** (from 1.013).  spectral_norm (0.911 to 1.018) moves
  by code placement: its instructions are level from J5 on, and its cycles
  move 0.835-1.038 between builds whose float arms are the same bytes.
  fannkuch (1.051 to 1.207 timed; 1.097 by `perf stat`) runs 2.8% more
  instructions since JC.

Full suites at this join (175,873 tests each, no re-runs) pass on release
and assert, with the JIT `on`, `always` and off.

The user's direction (2026-11-28): checkpoint `fdec1631680` as the golden,
then finish the method JIT's basic fixes and cleanups, then design the v0
tracing JIT (design only).

**CL, merged at `0c32579875b`**: the compiler and the code model.
- clang-21 builds and passes, with `preserve_none` on the evaluator's
  tail-call convention (`Py_IR_TAIL_CC`, `ceval_tail.h`); gcc keeps
  `no_callee_saved_registers`.  The stencil reader handles clang's output,
  and clang lays the arms out in `IR_TARGET_LAYOUT` order.
- Field holes are load displacements: a home access is one
  `movq _JIT_HOME_X+8*I(%base)` (`IR_HOME_LOAD`, `IR_HOME_WRITE`,
  `IR_HOME_TAKE`).
- No aggregate over 16 bytes crosses an arm's out-of-line call, which
  removes stack-protector triggers.

Results: under gcc, `on` runs 0.980 of its instructions from the
displacement holes.  clang's top-20 arms run 3,026 instructions against
gcc's 3,940, with 298 register moves against 578, but its whole program
runs 7% more instructions with the JIT off and 9% more under `on`.  The
causes are tag-range tests, helpers left out of line, and no cold split;
raytrace's L1i misses are 63M against 44M.  gcc stays the golden's
compiler.

**MS, merged at `09079f91568`**: misses stay compiled, generic copies
shrink, dead units go.
- A specialised word whose entry has missed gets a copy of its family's
  generic stencil, and its miss binds there.  A word has missed if its
  entry is POLY or MEGA, its counter is off cooldown, or `jit_missed` is
  set.  A word that first misses in compiled code asks for one recompile.
- A superseded unit is freed once no activation runs it.
- Generic slow paths run in shared functions: the binary operator dispatch,
  `AttrWrite.Generic`'s store and delete, and `Call.Generic`'s native
  call.  Outlined regions rejoin the unit.

Results:
- Miss exits per run fall from 107k to 18 on deltablue, from 76k to 0 on
  richards and from 39k to 0 on chaos.
- regex_compile's JIT memory falls from 10.4 MB to 3.57 MB.
- `Call.Generic`'s copy falls from 2,368 to 746 bytes.
- fannkuch runs 4,255M instructions with the JIT off, from 4,385M.

**GF, merged at `1b22f7f63c7`**: generators.
- `ForIter.Gen`, `Send.Gen`, `Yield.Ordinary` and `YieldFrom.Delegated`
  run in one shared generated function each, as `Call.Exact` does.  Their
  compiled copies are 19 bytes, from 561-1,005, so a compiled switch is the
  interpreter's switch plus one direct jump.
- The assembler checks a delegation loop's shape once
  (`check_delegation_loops`), so the chain walks no longer test it at
  every level of every resume.

Results:
- The generators kernel runs 552M instructions with the JIT off, from 665M
  (golden87 572M).
- Under `on` it ran up to 1.078 of the interpreter's cycles because its
  code no longer fitted the op cache.  It now runs 0.966, paired, in
  steady state, with MS merged.
- A depth-8 delegation chain runs 975 instructions per item, from 1,280
  (golden87 1,199).

The user asked whether a per-code sum of instructions against the
interpreter could decline such codes.  It could not.  Under `on`, every
kernel ran at most 1.001 of the interpreter's instructions: generators
0.966, raytrace 0.918, logging_format 0.933.  Yet five kernels ran
1.03-1.08 of the interpreter's time at `fdec1631680`.  The losses were
front-end footprint, which an instruction count does not see.

Timing at `1b22f7f63c7` (all-29, CPU 15, against golden87 with its JIT
off; `bench/rir90-final-1b22f7f63c7.table.md` in the rir90 evidence; a
first pass that overlapped the suites is kept and not used):
- **JIT `on` 0.982** (from 0.995; cold 0.989, from 1.005), **0.969 of
  the interpreter's time** (from 0.976).  `on` is faster than the
  interpreter on 23 of 29 kernels (from 19), and at or below golden87 on
  19 (from 15);
- generators fall from 1.071 to 0.983 of the interpreter, raytrace from
  1.063 to 1.014, logging_format from 1.078 to 1.029, deltablue from 1.032
  to 0.978;
- still slower under `on`: unpack_sequence 1.052, logging_simple 1.036,
  richards 1.035, pickle 1.021.  unpack_sequence's codes are declined (no
  unit).  On a quiet core it runs 1.001 of the interpreter's instructions
  and 1.047 of its cycles under `on`, for a cause not yet found;
- **interpreter 1.013** (from 1.019);
- **clang-21, `on`: 1.049** (cold 1.057).  It is faster than gcc on only
  3 of 29 kernels.

**TV, the v0 tracing JIT, design done 2026-11-28**
([design](https://github.com/rjpower/cpython/blob/bccf595591d/pyjit/design/proposals/tracing-v0.md); loom artifact
`tracing-v0-design`).  The design rests on five decisions:
- a recording evaluator, compiled a third time from the evaluator source,
  which expands each arm from a trace template that the generator prints
  from its `.rop` graph;
- an SSA trace IR over the families' own rows;
- snapshots over the frame slots, which are the one stack all three tiers
  share, with one generic exit handler and real inlined frames in v0;
- alias classes and a reentry epoch, so a release or call that runs no
  Python does not end the trace;
- a direct x86-64 emitter.

The user reviewed rev 2 and asked for a reflection on the DSL and IR before
building tracing on them.

**DR, the DSL and IR an advanced JIT needs, design done 2026-11-28**
([design](https://github.com/rjpower/cpython/blob/a89e0eb7d06/pyjit/design/proposals/dsl-ir.md); loom artifact `dsl-ir-design`).
Tracing's workarounds came from three facts:
- a release could run Python;
- a callee could rewrite a running frame's locals;
- the DSL could not name a field load.

The design fixes each at the source:
- parked `f_locals` writes, so the call anchors go (up to 1.8% of
  instructions);
- a finalizer queue, so Python never runs inside a release;
- declared layouts, with fields as alias classes;
- a one-level field IR;
- one speculation construct;
- visible helpers (141 of 300);
- call targets in the feedback of generic sites.

The parsed `.rop` language stays, extended, with a Python reference
evaluator.  Migration is units M1-M11.

**Tracing v0 rev 3** ([design](https://github.com/rjpower/cpython/blob/8d82353dbe7/pyjit/design/proposals/tracing-v0.md)) builds on
DR:
- recording is a path log written by the observing evaluator, as
  upstream's gh-139109 does;
- traces are compiled afterwards from the IR words, templates, feedback
  and the log;
- the release epoch is gone;
- every frame-entering call site inlines by one rule, and residual calls
  are in v0.

Its units T1-T8 are ordered on DR's migration.  T1-T4 can start now.
Both designs wait for the user's decisions: `f_locals` option P or R,
refusing debugger jumps of waiting callers, the finalizer queue, and the
start of M1-M11 and T1-T4.

**The JIT design, one document, 2026-11-28** ([design](design/jit.md);
loom artifact `jit-design`).  At the user's request the two designs above
became one present-tense design of the runtime model, the DSL, the IR, the
tiers and the tracing JIT, with ordered next steps (its §8).  It replaces
`proposals/tracing-v0.md` and `proposals/dsl-ir.md`.  Allocation failure
is now implicit: every allocation carries a generated cold edge that
raises `MemoryError`, and arms declare only semantic exceptions.  This
removes 15 of 242 raise edges, 6 of 103 raise points and the `raises` of
14 arms, `Add.Int` among them.  The finalizer queue is specified
concretely: its entries, hooks, ordering, drain points, exceptions and the
collector's path.  The first step is the DSL refactor onto JIT-visible
primitives, starting with the speculation construct.  It waits for the
user's go.

**The JIT design names its IR levels, 2026-11-28** ([design](design/jit.md)
§4).  Every operation carries an MLIR-style dialect: `stack` bytecode is
transport only; `py` instructions (`py.GetAttr.Shape`) are what every tier
runs; the body dialects (`val`, `arith`, `obj`, `own`, `frame`, `fb`,
`call`, `cf`) are what arm bodies are written in and what traces are made
of; `trace` and `x64` belong to the tracing JIT.  Bodies are written one
op per statement in SSA form, the trace IR's own text form, and each
primitive op states its C lowering and its trace lowering.  §4.4 lowers
`py.GetAttr.Shape`'s body to its trace line by line.  The source change
is §8's first item: scripted, with the generated C unchanged.

**Closed: regions89, 2026-11-24**
([record](issues/register-semantics59/regions89.md)): declared operation
contracts (V8-style declarations, verified, replacing inference) and shared
stubs with typed completion for the baseline JIT, after Astra's review of
jit88's handlers. Merged into `pyjit/regions89` at `f91d4f80af3`: DV's signed
division templates; G0a and G0a2, the declared-contract notation and a
verifier that fails closed; TA, inline templates tightened from declared
facts; G0a3 and G0a4, the vocabulary the seed needs; G1a, whole-word
completion stubs with 23-byte sites; and G0b's seed, 195 of 351 uops
declared with unchanged generated output. Timed at `a5502da133f` against
golden87 with its JIT off, `on` runs 1.022 of the warm time (jit88: 1.060);
nbody 0.748, spectral_norm 0.792, unpack_sequence 1.380, richards 1.157.
Merged since, at `e0cefcf2df6` (pushed): G0c's eight review batches, G0a5,
G0c9, the four G0d units and G3a's declarations. All 373 uops are
declared, including those of IR-only handlers, and each generated
difference is listed. The inference is deleted, and the verifier fails
closed. G0d1 fixed a settrace regression: 31 `f_lineno` jumps under
`always`, from a wrong frame-push row. The full suites at `d344a3dcd5a`
(release and assert, `always`) and the smoke set at `e0cefcf2df6` show
known failures only.

Closed at `e571a8717e6` (pushed) with G3a's compiled frame transfers:
- execution pins;
- `RESUME_CHECK` as a template;
- calls and returns between compiled frames through the switch routine in
  one native activation (fib(18) under `always`: 16,687 driver turns
  before, 0 after).

The full suites show known failures, plus an intermittent `test_cprofile`
failure. That failure is an upstream `_lsprof` bug: an enabled profiler
finalized by the cyclic GC clears the running thread's `sys.setprofile`
function. Rir90's PF unit fixes it.

Timing is approximate since 2026-11-24, by the user's choice. Against
golden87 with its JIT off, the cold / warm geomean is:
- `always`: 1.070 / 1.048;
- `on` at warm-up 32: 1.051 / 1.025.

G1a's gated figures were 1.038 / 1.030 and 1.024 / 1.022. The `always` run
ran with busy neighbouring cores, so the difference needs a gated run before
any reading (`E59/regions89/bench/g3a-summary.txt`).

G1c, G2, G4 and G6 were held and are replaced by rir90's families. G0d1
fixed two crashes from plain Python, each in golden86 and golden87:
- a specialised in-place str add (`y = s + t`) aborted when `y` held an
  inline number (`cbf27b04cb2`);
- `yield from` a subiterator whose `throw()` raises a `StopIteration`
  made without `__init__` read its NULL value (`64daed03258`; upstream has
  the same bug).

**Jit88, qualified 2026-11-23** at `ea4d023c2b4`
([record](issues/register-semantics59/jit88.md)): the baseline method JIT
with B1 (every word a call of its function form), B2 (inline templates for
74 handlers from the leaf IR), unwind info for units and `ir_evaluate` as
the cold tier. Timed against golden87 with its JIT off, it runs 1.060 of
the warm time and 1.065 of the cold time under `on` (B1: 1.224), at 1.042
of the instructions; nbody 0.96, richards 1.19, unpack_sequence 1.42. The
full suites with `PYTHON_JIT=always` (release and the assert build) and
with the JIT off show known failures only.

**Golden86, 2026-11-22**, now a frozen control: `3cac420ddbf` (`pyjit/round86-golden`,
tag `pyjit-golden-20261122-tight86`, pushed) is
[tight86](issues/register-semantics59/tight86.md)'s IP1: golden85 plus eight
units (the handler skeleton, generator life, Python call and return under one
frame slot contract, native calls, the C-to-Python entry, compare and
membership, the json and pickle cases, and instance attributes). It runs
**0.970 of golden85's time and 0.877 of upstream's** on the timed all-29
geomean and executes 0.969 of golden85's instructions. `ir_evaluate` is
88.3 KB and the allocator product 43.77M. The full suites show known failures
only. Still slower than upstream: comprehensions 1.107, deepcopy_reduce 1.051,
deepcopy 1.049, nqueens 1.041, json_dumps 1.017, pickle 1.017 and
logging_simple 1.015. nbody's 1.016 of golden85 is branch prediction of
unchanged code at new addresses; the user chose no layout rule. Golden85
(`2a9ea8c4f69`, 0.900 of upstream's time) is a frozen control.

The checkpoints between golden73 and gap82, each measured against golden73:

| Checkpoint | Adds | vs golden73 | vs upstream |
| --- | --- | ---: | ---: |
| Round 2 (`f78c3902c1b`) | [handlers75](issues/register-semantics59/handlers75.md): cold slow paths, word flags instead of handler variants | 1.0088 | 1.1383 |
| [76](issues/register-semantics59/checkpoint76.md) (`013fb42c922`) | Round 3 call path ([ledger](issues/register-semantics59/execution76-call-ledger.md)), value rules first pass, frame-chain fix | 1.0067 | 1.1292 |
| [77](issues/register-semantics59/checkpoint77.md) (`3c8abb64776`) | Value rules' remaining rows; borrowing native scope | 0.9915 | 1.1167 |
| [78](issues/register-semantics59/checkpoint78.md) (`99a04733128`) | Value fields paired with object slots; cold out-of-line adapters | 0.9856 | 1.1123 |

What these rounds established:

- **Placement dominates single workloads.** Op-cache placement moves single
  workloads by ±10–15% at a constant instruction count. Round 3 alone runs
  DeltaBlue in 14% fewer cycles than round 2. Reserving `rbp` for the frame
  chain adds 0.5% instructions yet halves op-cache delivery
  ([checkpoint76](issues/register-semantics59/checkpoint76.md#deltablue-placement-not-work)).
  Until hot-code layout is controlled, the geomean is the only reliable
  signal, and per-change attribution needs cycle and op-cache counts.
- **The hot footprint** is about 1.6 times upstream's. 60% of it is runtime
  helpers rather than handlers.
- **Exact calls** execute 1.27–1.36 times upstream's instructions in fewer
  cycles. The remaining call losses are the slow and generic paths. 3,568
  generic calls per DeltaBlue loop are `list.append`/`list.pop` on a list
  subclass; upstream misses them too.
- **The value rules** ([record](issues/register-semantics59/values77.md))
  apply to every value-form function:
  - callers own and callees borrow;
  - public entries validate and internal entries assert;
  - a value's pointer space is tested once.

  An adversarial review found no use-after-free in about 5,400 cases.
- **The instruction gap**
  ([execution79](issues/register-semantics59/execution79-instruction-gap.md)):
  checkpoint78 retires 1.09–1.30 times upstream's instructions. Calls are
  the largest category in every kernel. Two causes cut across all handlers:
  GCC's handler calling convention moves the interpreter state between
  registers in every handler that contains a call (7–9% of upstream's
  instructions in each kernel), and the register operand and result protocol
  makes a specialized handler cost what upstream's whole stack sequence
  costs. Instruction work comes before hot-code layout; instruction counts
  attribute each step independently of placement.
- **Operand-encoded calls**
  ([proposal](design/proposals/operand-calls80.md), 2026-11-19): calls name
  their inputs in trailing operand words instead of a copied window, and the
  child frame starts at the arena top. Estimated, after the handler fix:
  `f(x, y)` from 430 to about 336 instructions (upstream 343); kernels 0.35–0.8%
  fewer instructions, coroutines 5.4%, deepcopy_memo 5%; constant slots
  another 0.3–1.8%. The user chose the child at the arena top, kept the
  snapshot rule and declined borrowed arguments.
- **Handler shape.** Call-free handler bodies under GCC's tail-call convention
  (handlers80, parked) saved only 0.4–2.4% of kernel instructions and grew hot
  handler text by 15%. Our handlers are fat because the generator inlines
  per-execution protocols (operand-kind decoding, publication, re-entrant
  release, native bridge records) that upstream avoids by plain ordering and
  helpers. The [handlers81 proposal](design/proposals/handlers81.md) writes
  every handler in upstream's order (guards, effect, detach, store, release,
  dispatch), deletes those protocols, and compiles the handlers into one
  computed-goto function. A compile probe of 336 labels kept a 40-byte frame,
  no canary and one dispatch jump per site. Estimated −8 to −17% of
  upstream's instructions per kernel before calls80. **Landed**
  (approved 2026-11-19, no performance gate): H0–H4 on
  `pyjit/handlers81`, and calls80 as H5 (`d6d1ed5ac93`). Kernels run
  7.9–10.4% fewer instructions than checkpoint78; against upstream,
  richards runs 0.4% fewer, raytrace 4.5% more, and deltablue, coroutines
  and deepcopy_memo 16–19% more. Operand calls and constant slots cost
  0.5–6.4% more instructions than step 1: after H4 an argument load costs
  about what its operand fill costs. GCC's register-allocator limit bounds
  the evaluator (41.9M of 50M). Timed all-29 geomeans: 0.958 of
  checkpoint78's time, 0.944 of golden73's and 1.065 of upstream's
  (checkpoint78: 1.112). logging_silent is 31% slower than checkpoint78,
  from H4's front-end stalls ([record](issues/register-semantics59/handlers81.md)). The
  [plan](issues/interpreter-performance56/plan.md#previous-rollout-handlers81-then-calls80-landed)
  lists the steps.
- **Gap82** ([record](issues/register-semantics59/gap82.md), approved
  2026-11-20): H5's remaining gap to upstream sits mostly outside the
  evaluator. Twelve library-heavy cases (xml_etree, json, pickle, deepcopy,
  logging_format and logging_simple) hold more log-excess than the whole
  geomean gap; generators and iteration hold about half as much.
  **Integrated** as `pyjit/gap82` at `5194e957c5d`: two analyses and ten
  implementation units. H6 (layout) was parked. Selected as golden82 on
  2026-11-20.
  - Full suites fail exactly H5's counts.
  - Timed all-29 geomeans: 0.992 of upstream's time (H5: 1.065), 0.928 of
    H5's, 0.884 of golden73's and 0.899 of checkpoint78's.
  - Ten cases beat upstream. Generators (1.34), deepcopy (1.20–1.22),
    logging_format, logging_simple and three xml cases (1.10–1.14) remain
    furthest above it.
  - Instructions are 0.912× H5's, and `-c pass` startup runs 63.6M
    instructions against H5's 530M.
  - Code placement now limits small hot sets: logging_silent is 1.15× H5
    and 1.48× checkpoint78.
- **A complete value-slot table**, kept in step with every object-slot write,
  was implemented and reverted: it falls out of step in four ways, two of
  them crashes, and saved no instructions. A value field is now an optional
  native pair of the object slot, which stays the definition.

Execution-boundary73 and its bounded RETURN isolation correction are implemented,
protocol-qualified and measured. On 2026-11-16 the user selected `44f066f5fd5`
as golden73, explicitly accepting the logging regression. Sol 6.1 workers
implemented and cross-reviewed; root
integrated, generated, qualified and measured both candidates.

The complete generator/coroutine path handles yield, resume, return, real HOME
results, direct consumers, observers and callback retirement. A guarded shared
close avoids effect packaging for callback-free completed receivers. The final
correction moves generator routing out of shared RETURN bodies into one private
tail entry. Public IR and frame layout stay unchanged. The native RETURN/EMPTY
bodies shrink from boundary10's 914/1114 bytes to 509/683, below selected57's
596/780; the private route and its cost are counted separately.

Both final builds pass 117 modules/79 shared extensions. The 24-module protocol
passes 803 release and 792 debug methods, eight skips each; debug excludes 11
host parser checks. Six additional retirement methods, eight owner controls,
injected rooted recursion failure and eight native cost controls pass. Arithmetic
and exact-call controls match selected57's counts; unique generator completion
is 722 versus 769, coroutine 700 versus 721, and two-await HOME 2055 versus 2099.
Retained completion costs 11 more instructions and yield ten more. These are
reached-path costs, not throughput predictions or full-system qualification.

The final two-pair hot8 screen has 32 successful rows and stable identities.
Candidate/selected57 GM is **0.985010**. Coroutines improve 8.70%, generators 6.73%,
comprehensions 3.49%, raytrace 2.61%, spectral_norm 2.18% and DeltaBlue 0.87%;
nqueens regresses 0.40%. **Logging regresses 13.73%**, failing protection in both
pairs. Independent review recorded NO-GO under the original protection rules;
the user subsequently accepted this specific tradeoff. The sealed verdict stays
unchanged. Winner confirmation, all29, full suite and a fresh upstream comparison
have not run for this checkpoint; broader qualification remains follow-up work.

The earlier boundary10 candidate `dee619e80ab` is separately preserved, including
its ELF copies: GM 0.962227, but logging +10.44% and raytrace +1.97%. Its natural
snapshots retain all 659/597 warmed logging/raytrace specializations. Its bounded
PMU diagnosis finds logging cycles +10.47% with instructions +0.15%. Those
counters belong to boundary10, not the final return-isolated executable.
Outlining RETURN did not solve logging; neither smaller handlers nor the two
builds establish a hardware cause. Do not combine their best benchmark results.

The complete fast paths remain preserved. The
[trial report](issues/register-semantics59/report.md) owns both results,
qualification and causal limits; the [plan](issues/interpreter-performance56/plan.md)
records the remaining common call/return cycle-cost problem. The older
[diagnosis](issues/register-semantics59/execution73-diagnosis.md) concerns frozen72
and does not reopen its selection decision.

The current stage is [interpreter performance](issues/interpreter-performance56/plan.md).
The active runtime is golden85 at
`2a9ea8c4f69`, branch `pyjit/round85-golden`, tag
`pyjit-golden-20261122-hot85`, pushed to origin. Golden84
`4be2eb5d31f3e06e39d158740b46666a3b8c2810` (`pyjit/round84-golden`, tag
`pyjit-golden-20261121-parity84`), golden82
`5194e957c5d573ef2b6112508a7b0990b7de656d` (`pyjit/round82-golden`), golden73
`44f066f5fd55947edf709bbcf9bf17c607307e4b` (branch `pyjit/round73-golden`, tag
`pyjit-golden-20261116-generator-boundaries`) and selected57
`0dcba75bb3df40c32137db453b001f7e8f101de0` and their refs remain immutable controls.

Execution72 is complete and unselected. Sol 6.1 workers implemented and
cross-reviewed the compiler/validation and runtime/generator changes; root
integrated, generated, built, tested and measured them. The separate cold-layout
unit passed 1,143 related methods per role but lost its screen. It demonstrated
no frame-packing gain and was excluded from the ABI candidate.

The carried-owner ABI is preserved at `c6d54fd3b5d` on
`pyjit/execution72-abi-integrated`. Both final builds pass 117 modules/79 shared
extensions. Across the affected integrations, 768 methods in 19 related modules
pass per role (12 skips), plus eight discarded-result completion methods. Final
coroutine qualification passes all 100 methods per role. Six complete native
paths, six owner-placement probes and an injected native-entry failure pass.
Cold review finds no further structural blocker, while retaining actual branch
coverage and full-suite limits.

The unchanged two-pair hot8 screen rejects selection: **1.067106 GM** versus
selected57. Comprehensions improves 2.7% and spectral_norm 1.2%; DeltaBlue loses
6.8%, coroutines 1.8%, generators 1.6%, logging 21.1%, raytrace 29.0% and nqueens
1.4%. All 32 rows succeed with stable identities. No confirmation, all29, full
suite, fresh upstream measurement or repair follows for this loser.

The ABI retains the 112B frame header, existing reserved homes and initialization.
It adds an 8B executable-header pointer and 2B/word map. Complete native arithmetic
and exact-call paths improve slightly; generic calls and generator completion
add work. Thus carrying a value is demonstrated, but the intended common-case
simplification is not. The [trial report](issues/register-semantics59/report.md)
owns exact results, costs and follow-up constraints; the
[design](design/proposals/execution-state72.md) and
[source contract](issues/register-semantics59/execution72-abi.md) retain the
attempted architecture. Earlier rejected units remain closed. The authorized73
review must price a complete execution boundary and preserve specialization
coverage before broader implementation.

The register interpreter and canonical eight-byte PyValues are implemented.
Reference counting with cyclic collection is selected; extensions are rebuilt
and ported. Native method and tracing JIT tiers remain unfinished. The selected
runtime uses one owning frame stack, explicit recipients and continuations,
overlapping argument homes, and an initialized frontier. Source positions do
not prove ownership or initialization.

This checkout is the canonical documentation authority. Its C source is stale;
do not build it. Use [handoff](HANDOFF.md) for runtime paths and evidence, and
[process](PROCESS.md) for contribution steps.

## Selected57 performance and qualification

The selected change unifies dictionary lookup and result acquisition below
public validation and typed `dict.get`. Arbitrary callbacks retain dictionary
and query pins; results are acquired before input cleanup. Cached exact-string
shortcuts require a Unicode-only table under the GIL because mixed-table
equality can run Python. Both `GetValue` and `ContainsValue` use that rule.

The observed all-29 means are **0.995586/golden56** (16 wins) and
**1.127137/upstream** (six wins). These are two-pair aggregates, not statistically
established speedups; upstream XML iterparse pairs have large opposing outliers.
There is no fresh upstream performance claim for the current checkpoint.

In separate six-pair confirmation versus golden56, comprehensions **0.997484**, DeltaBlue
**1.000239** and logging **0.992049** are near flat with mixed pairs. Richards
**0.991167**, spectral_norm **0.931732** and nqueens **0.987729** improve in
every pair. Root accepts coroutines **1.019635** and raytrace **1.020117** losses
in every pair. Generators **1.024797** remains debt, with a wide
**0.992243–1.119177** range. Matched upstream counters show 36.14% extra native
instructions in DeltaBlue, 43.64% in comprehensions and 30.78% in coroutines;
these counts do not identify a cause or predict throughput.

Both final selected57 builds complete 117 modules and 79 shared extensions;
all 203 methods across three dictionary modules pass per role. The 28 focused
reader methods overlap that coverage. Selected56 supplies the inherited coherent
full-system checkpoint; no fresh full 55k run is claimed for this successor.
Qualification is GIL-only. Six debugger-jump errors remain in the exact
golden54 baseline; GDB PrettyPrintTests remain quarantined. No free-threaded or
arbitrary third-party extension qualification is claimed. The
[selected57 report](issues/comprehensions57/report.md) and
[benchmark tables](issues/comprehensions57/benchmark-tables.md) retain details.

## Round67 closure

Both independent candidates qualified their mechanisms and lost their balanced
screens. A's stable 32-row screen rejects selection: hot8 geometric mean
**1.026137293**, logging **1.210653142**, DeltaBlue **1.022084868** and
spectral_norm **1.053212755**. B's anchor4 builds pass 117/79 and eight focused
methods per role; natural and promotion receipts and two fallback controls
pass. Static native review and an independent comparison pass, but those
structural results do not establish performance cause.

B's stable-identity 32-row screen rejects selection. Its geometric mean is
**1.114220219841174**, and every design67 screen predicate is false:

| Workload | Anchor4 / selected57 |
| --- | ---: |
| comprehensions | 1.0208926125877458 |
| deltablue | 1.141349549410481 |
| coroutines | 1.0279987865402465 |
| generators | 1.0325652873804605 |
| logging_silent | 1.4303733131817118 |
| raytrace | 1.0613165681229204 |
| spectral_norm | 1.149823408700587 |
| nqueens | 1.1003578304681976 |

Root closes round67 without confirmation, all29, PMU, full suite or repair.
Independent screen-peer readback confirms rejection. A and B are rejected;
selected57 remains unchanged. The full account, including earlier failures and
native evidence, is in the [trial report](issues/register-semantics59/report.md).

## Direction and evidence

The [goal](GOAL.md) and [active plan](issues/interpreter-performance56/plan.md)
define the objective and current increment. The [runtime architecture](design/runtime-architecture.md),
[register IR](design/register-ir.md), [interpreter](design/interpreter.md),
[calls and frames](design/call-and-frame-lifetimes.md), and
[activation transfers](design/activation-transfers.md) describe selected
contracts. The [roadmap](ROADMAP.md) records stage outcomes.

The [selected56 report](issues/interpreter-performance56/report.md),
[model55 ledger](issues/call-model55/implementation.md), and linked trial
reports retain historical experiments and unfinished independent gates. They
are evidence, not an automatic dependency list for round68.
Bitmap execution readers, IRSC2 exceptional transfers and full static scratch
authority (M4) remain unfinished independent gates, outside selected57.
