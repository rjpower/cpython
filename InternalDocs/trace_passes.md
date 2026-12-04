# The trace compiler's passes

This guide describes the trace IR that the tracing JIT optimizes, the
framework its passes are written in, and how to add a pass.  The design is
`pyjit/design/jit.md` §4.3 and §6; the IR is declared in
`Include/internal/pycore_trace_ir.h` and the framework in
`Include/internal/pycore_trace_pass.h`.

```mermaid
flowchart LR
    log[path log] --> compile[log compiler<br>trace_loop.c, trace_expand*.c, trace_vframe.c]
    compile -->|_PyTraceEmit| emitter[emitter and rules<br>trace_fold.c, trace_mem.c]
    emitter --> trace[trace]
    trace --> passes[whole-trace passes<br>trace_sink.c, trace_rc.c, trace_dce.c, trace_nan.c, trace_share.c]
    passes --> compact[compact]
    compact --> verify[verifier and pass 7<br>trace_verify.c]
    verify --> backend[allocation and code<br>trace_backend.c, trace_alloc.c, trace_x64.c, trace_x64_lower.c]
```

Pass 7 is the verifier's check of borrows and of the facts that rows require
(`check_borrow()` in `Python/trace_verify.c`).

## The IR's units

**Instructions and values.**  A trace is a sequence of instructions in SSA
order: instruction *k* (`_PyTraceIns`) defines the value `%k`, a 16-bit
`_PyTraceRef`.  An instruction names its op, its operands (a range of
`ir->operands`), an immediate `imm`, a field for field ops, and a snapshot
if it can exit.  A trace has at most one loop, so every earlier
instruction dominates every later one: a pass needs no dominator tree, and
"defined before" means "numbered lower".

**Reps, kinds and ownership.**  Each value has a machine form (its rep: a
PyValue word, a pointer, an integer, a double, ...), what is known of a
word's class (its kind, jit.md 4.6) and an ownership state (jit.md 4.7).
An *owned* word holds one count, which exactly one instruction or exit
gives up: an `own.Close`, an instruction that *takes* the operand, or a
snapshot's release.  A *borrowed* word holds none; its *keeper* is the
value that keeps it alive.  An *uncounted* word is an inline number, NULL
or an immortal.  `own.Dup` makes an owned word of any word.

**Effects and the op table.**  Ops come from the op table
(`Include/internal/pycore_trace_ops.h`, generated from the `.rop` model).
Each op's row (`_PyTrace_Ops[op]`) states its effects (reads, writes,
allocates, raises, releases, runs Python, polls), its operands' reps, its
cases, and the facts it requires of its operands and ensures of its
results.  A pass decides what it may move or remove from these, never from
the op's name.

**Guards and fused cases.**  `trace.Guard` on a Bool leaves through its
snapshot when the Bool is false.  An op with cases (an overflow check, a
row called out of line) follows one case, `imm`; every other case leaves
through the instruction's snapshot: the guard is fused into the op
(jit.md 6.4).

**Snapshots.**  A snapshot (`_PyTraceSnap`) is the interpreter state an
exit restores (jit.md 6.5): the stack of frames from the root to the
innermost, each with its pointer, code and resume word; the homes of those
frames the trace has written since its entry, each with its value and its
restore action, either *dirty* (the exit stores it: as it is, counted for a
borrow, or made a word of a number) or *committed* (`KEEP`: a
`trace.Flush` already stored it); and the
*releases*, owners the trace holds that the interpreter state does not,
which the exit closes after it writes the homes.  Instructions may share a
snapshot.

**Continuations.**  A continuation snapshot (CONT) resumes inside a word:
its exit runs the rest of the word's template in the evaluation mode
(`Python/trace_eval.c`), given the payload of the case taken and the
captured template values.

**The loop.**  `trace.Loop` marks the loop header.  The `trace.Phi`
instructions after it name each carried value's entry value (`entry`)
and its backedge value (`back`, defined after the phi).  A question
about the writes between two positions counts the whole body when the
range crosses the header, since the body runs again before the next use.

## The IR in memory

**Instructions.**  `_PyTraceIns` is 24 bytes: the op, the result's rep
and ownership state, the operand count and the index of the first
operand in the trace's operand pool (`ir->operands`, of 16-bit refs), a
snapshot, a keeper, a field id and one 64-bit immediate.

**Views and builders.**  Every op names its operands and its immediate:
a `.rop` row by its signature, a built-in or `trace` op by its row in
`Tools/cases_generator/rop_trace_ops.py`.  The generator writes
`Include/internal/pycore_trace_views.h` from those names:
- a view, read with `_PyTraceV_<op>_of(ir, k)`, a struct of the
  instruction's named operands and immediate (`v.a`, `v.b`, a constant's
  `value`, a field op's `at`, an op with cases' `ncase`).  A build with
  assertions checks that instruction `k` is that op;
- a builder, `_PyTraceB_<op>(...)`, with one parameter per name, which
  the compiler and the rules pass to the emitter.

Code that handles one op uses its view and its builder, never
`ins->imm` or an operand's position.  Only the walker, the rewriter,
compaction and the dumps treat every op alike, through
`_PyTraceIR_Operands`.

**The compile zone.**  A compilation allocates from one `_PyTraceZone`
(`pycore_trace_zone.h`), held by the thread's recorder: the trace's
arrays, every analysis and pass, the rewriter's tables, and the
verifier's and the backend's scratch.  It is a bump allocator over
64 KiB chunks.  Nothing is freed one by one; `_PyTraceZone_Reset` gives
everything back after the trace is installed or refused.  A growing
vector uses `_PyTraceZone_Grow`, which extends in place when the vector
is the zone's latest allocation.  What outlives the compilation is one
block outside the zone, sized before code generation: the compiled trace
with its exits, frames, homes, releases, continuations and inlined
codes.

## The framework

### The walker

`_PyTraceUses` is the one enumeration of every value an instruction holds:
its operands, its keeper, then its snapshot's frame pointers, homes,
releases, payload and captures.  Each use has a role (`_PyTRACE_USE_ARG`,
`KEEPER`, `FRAME`, `HOME`, `COMMITTED`, `RELEASE`, `PAYLOAD`, `CAPTURE`),
an index, whether the
instruction takes the owner, and `at`, where the trace stores the
reference.

```c
_PyTraceUses it;
_PyTraceUse u;
_PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_ALL);
while (_PyTraceUses_Next(&it, &u)) {
    ...
}
```

`_PyTRACE_USES_OPERANDS` or `_PyTRACE_USES_SNAPSHOT` restricts the walk,
and `_PyTraceUses_Snap()` walks one snapshot.  Naming, refcount pairing,
dead code, compaction, allocation, use counts, the verifier and pass 7 all
use it, so a new kind of reference is added to the walker once and every
consumer sees it.

A pass steps over instructions only with `_PyTracePass_ForIns(p, k)` and
`_PyTracePass_ForInsBackward(p, k)`.

### Analyses

A pass asks analyses rather than scanning the trace.  Each is built on
first request (`_PyTracePass_Roots()`, `_PyTracePass_Facts()`,
`_PyTracePass_DefUse()`, `_PyTracePass_Writes()`), answers each query in
O(1) or O(log n), and is valid until the driver commits the pass's edits.
The registry states which analyses a pass `requires` and which its edits
`preserve`.

| Analysis | Question | Build | Query |
|---|---|---|---|
| ROOTS | the value at the start of a chain of views: the word an `own.Dup` copies, the object a `val.AsObject` views, the pointer a borrowed word views | one walk | O(1) |
| FACTS | what is known of a value at a position: its tag class, exact type, truth, whether it is uncounted (`Python/trace_facts.c`) | one walk | O(1) |
| USES | each value's uses in trace order, with role and take | two walks (count, fill) | O(1) per use |
| WRITES | the first write between two positions that may reach an access | one walk | O(log n), at most `_PyTRACE_WRITES_BUDGET` runs |

Every FACTS query names a position: a fact that instruction *j*
establishes holds at `at` when *j* < `at`.  Facts are of values, never of
memory, so a fact never dies.

WRITES keeps each field's writes in order, cut into runs of one object,
and each object's stores by constant index, by variable index and in all.
A query finds the stores of the access's own object by binary search and
decides each other object's run once.  After `_PyTRACE_WRITES_BUDGET` runs
it stops and answers "may write", the conservative answer for every
caller: no forwarding, no pair cancelled, a refusal in the verifier.

The emitter keeps ROOTS, FACTS and WRITES as it appends (`Begin` or
`Init`, then `Add(k)` for each instruction).

### The rewriter

A whole-trace pass reads a trace that does not change while it runs, and
records its edits in side tables:

- `_PyTraceRw_Replace(p, old, new)`: every use of `old` is a use of `new`;
- `_PyTraceRw_Erase(p, k)`: instruction *k* goes;
- `_PyTraceRw_ShareSnap(p, k, s)`: *k* exits through snapshot *s*;
- `_PyTraceRw_InsertBefore(p, k, proto, args)`: a new instruction before
  *k*, whose value later inserts and `Replace` may use.

`_PyTraceRw_Resolve(p, v)` says what `v` became.  USES stays consistent
with `Replace` and `Erase`: `_PyTracePass_UsesOf(p, &it, v)` walks the
uses of `v` and of every value replaced by it.  After the pass the driver
commits the edits in one compaction (`_PyTraceRw_Commit()`), which drops
the releases of replaced values and the unused snapshots and renumbers the
trace.  Since nothing moves while the pass runs, positions and `at`
pointers stay valid, and no edit costs a shift.

### Rules at emission

Most reductions need only an instruction's operands and what is known
before it.  They are rules, which the emitter runs on each instruction as
the log compiler emits it (`_PyTraceEmit()`), in LuaJIT's FOLD form.  A
rule `fn(em, proto, args)` returns:

- a value: the instruction is that earlier value (a constant, the
  instruction that computes the same, the value a store left);
- `_PyTRACE_DROPPED`: an instruction with no result that need not run (a
  guard the trace has proven);
- `_PyTRACE_RULE_NEXT`: try the next rule;
- `_PyTRACE_RULE_RETRY`, after rewriting `*proto` and `args` in place: run
  the rules again on the new instruction, at most `_PyTRACE_RULE_DEPTH`
  times.

If no rule answers, the emitter appends the instruction.  The rules are
declared in `Python/register_ops/lib/rules.rop`, whose order is the order
the emitter applies them, and `Tools/cases_generator/rop_rules.py` writes
`Python/generated_trace_rules.c.h` from it: the table `_PyTrace_Rules[]`
(a rule's pass bit, whether it is *operands-only*, its function and its
name) and, for each op, the slice of the table that applies to it.  An
operands-only rule does not depend on memory, so the log compiler may ask
it (`_PyTraceEmit_Try()`) before it prepares an impure instruction's flush
or snapshot.  A rule in `mandatory` is lowering that always runs.

A rule is declared in one of two forms.

- An **engine rule** is a C function with the signature above, bound to
  the ops its selector names: `pure` (the op table's pure rows), `tests`
  (the rows with `test(...)` facts), `any`, or one op.

      rule fold_const in fold on pure operands_only c _PyTraceRule_FoldConst;

  The generator cannot check `operands_only` of C; `test_trace_opt` checks
  the rules of each op against the declaration.
- A **pattern rule** rewrites one pure instruction.  The pattern is the
  instruction and the instructions that define its operands (`op.case`
  names the case a producer took), `when` adds facts of the pattern's
  values, constants and same-value tests, and the result is a value of the
  pattern, a constant, or a new instruction of a pure scalar op.

      rule double_of_scale in fold
        val.AsDouble(val.FromIntScaled(%s))
        => arith.IntToDouble(%s);

  The generator checks the ops, their operand and result reps, that every
  `requires(...)` of a built op is stated by a `when` condition or by the
  operand's op, and that no rewrite repeats an earlier one.  A pattern rule
  is operands-only by construction.  An op or row declared `commutative`
  matches in either operand order, and the generator writes both matchers.
  `test_rop_eval` evaluates both sides of every pattern rule on samples
  through the models and the build's rows.

| Rule | Op | Pass | Does |
|---|---|---|---|
| evaluate | pure | mandatory | computes a pure op that has no lowering |
| fold_const | pure | fold | constant operands give a constant |
| fold_test | test rows | fold | false when an operand's test fact fails; true when all hold and the row is declared `test(...) decides` |
| unscale_of_scale, double_of_*, untag_of_tag | pure rows | fold | a row that undoes its operand's producer (the unbox of a box) |
| cse | any | cse | a pure instruction already in the trace |
| guard | `trace.Guard` | guards | a guard repeated or proven by facts |
| init_field | `obj.LoadField` | forward | a load of a field the trace initialized |
| forward | `obj.LoadField` | forward | a load after a store that no write can reach |
| load_cse | `obj.LoadField` | load_cse | a load after a load that no write can reach |

### Loop peeling

With the peel bit, the log compiler emits a root loop's iteration twice
through the same emitter: once before `trace.Loop` (the peeled
iteration, which starts from the entry's loads and kind guards) and once
after it (the loop).  Each loop-carried home's phi takes its value at the
peeled iteration's end, converted to the rep and kind that the backedge
gives its back value, so an unboxed phi stays unboxed.  The emitter's
tables carry across `trace.Loop`, so every rule above may answer an
instruction of the loop with a value of the peeled iteration: that is how
invariant code leaves the loop.

The emitter admits such an answer only if the value is invariant, which
it decides once, when `trace.Loop` is appended, in one forward walk of
the peeled iteration:

- entry values, constants, `trace.Thread` and `trace.Frame` are
  invariant; the loop reaches a loop-carried home only through its phi;
- a pure op is invariant when its operands' word roots are;
- a load that takes no owner is invariant when its operands are and no
  write of the peeled iteration may reach its access (WRITES): the loop is
  the peeled iteration again, so its writes are the same writes.  A
  `runs_python` call writes every field, so it keeps every load in the
  loop; a field the loop stores keeps its load;
- nothing else is: calls, allocations, `own.*`, stored values.

A refused answer (`_PyTRACE_RULE_NEXT`) makes the loop emit its own
instruction, which takes the CSE slot for the rest of the loop.  A guard
leaves the loop when its compare is an invariant value.  After the loop,
the log compiler asks WRITES once for each load the loop took from the
peeled iteration, against the loop's own writes, and refuses the trace if
one may reach it (`_PyTraceEmit_Hoisted()`).  The counter `hoisted`
counts the answers admitted.

Exits of either copy resume at the same word with their own snapshots; a
side trace grows from either and links to the root's start.  A peeled
trace counts its first pass of the header at its entry, so the thrash rule
counts passes the same way.  A loop whose carry analysis emits more than
`_PyTRACE_PEEL_MAX_INS` instructions is not peeled: peeling doubles the
emitted iteration, and the cap bounds the code a long iteration costs.

### Virtual inlined frames

With the `vframe` bit (`Python/trace_vframe.c`, bit 2048), an exact call
that the trace inlines starts as a virtual frame: a marker in the frame
model (`Python/trace_state.c`) with no `_PyInterpreterFrame` allocated on
the thread's arena.  Field loads and stores declared with `virtual(...)` in
`Python/register_ops/lib/layouts.rop` fold directly from the level's model
state (its code, function, caller, homes, depth, and arena reservation),
and a virtual callee returns without touching the frame stack.

Before the first escape — a row of re-entry class `PYTHON`, `DRAINS` or
`FRAME` (other than `own.Close`), an op that takes a virtual frame without
a `virtual(...)` rule, or a free-variable read — the compiler materializes
the virtual levels outermost first (`frame.Materialize`) and links the
callers, counting each materialization in `materialized`.  An exit while
virtual levels are live materializes them in `_PyTrace_Exit()` from the
snapshot.  With the `vframe` bit off, each inlined level materializes
before its first word after `py.Start` and its entry poll.

### Whole-trace passes and the registry

A reduction that needs later instructions (a close that cancels an
earlier dup; an instruction that nothing later uses) is a whole-trace
pass.  The registry `_PyTrace_Passes[]` in `Python/trace_pass.c` lists
the passes of both forms in pipeline order:

| Pass | Bit | Form | Cost | Requires | Counters |
|---|---|---|---|---|---|
| fold | 32 | rules | linear | FACTS | `folds` |
| cse | 64 | rules | linear | | `pure_cse` |
| guards | 128 | rules | linear | FACTS | `guards_elided` |
| load_cse | 1 | rules | n log n | ROOTS, WRITES | `loads_cse` |
| forward | 2 | rules | n log n | ROOTS, WRITES | `loads_forwarded` |
| peel | 512 | rules | n log n | ROOTS, WRITES | `hoisted` |
| vframe | 2048 | rules | linear | | `materialized` |
| sink | 1024 | trace | linear | FACTS, USES | `sunk` |
| refcount | 4 | trace | n log n | ROOTS, FACTS, USES, WRITES | `dups`, `closes`, `pairs` |
| dce | 8 | trace | linear | | `dead`, `dead_loads` |
| nan | 256 | trace | linear | | `nan_checks` |
| share | 16 | trace | linear | | `snaps_shared` |
| compact | mandatory | trace | linear | | |
| verify | mandatory | trace | n log n | ROOTS, FACTS, WRITES | |

A pass with a bit is optional and runs when its bit is in the mask.
`_PyTraceOpt_SetPasses()` (the test hook
`_testinternalcapi.trace_set_passes`) sets the mask; mask 0 switches off
every optional reduction and leaves the mandatory lowering, the
compaction and the verifier.  For each whole-trace pass the driver
(`_PyTracePasses_Run()`):

1. begins a `_PyTracePass` over the trace;
2. runs the pass;
3. commits its edits, if it made any;
4. records its work in `_PyTraceOptStats.work[i]`;
5. with `-X trace_dump=passes`, writes the trace to stderr;
6. in a build with assertions, runs the verifier and pass 7 on the
   result, and refuses the trace, naming the pass, if they fail.

The emitter's work is in `_PyTraceOptStats.emit_work`.
`_testinternalcapi.trace_compile_last()["opt"]` gives the counters, and
the work by pass name under `"work"`.

### Allocation sinking

`Python/trace_sink.c` removes an allocation that nothing but its own
accesses sees.  An allocation is any instruction whose op-table entry is
`fresh` (an `obj.Allocate` of a layout that names its allocator), so the
pass knows no layout.  It follows the uses of the object through its views
(`val.AsObject`, `obj.AddressAt` of a constant) and accepts only
`obj.InitField` of its fields, borrowed `obj.LoadField` of them, the
collector-link writer of its layout (`obj.TupleTrack`) and the one
`own.Close` that takes its owner.  A snapshot that holds it, a call that
takes it, a phi or a store of it elsewhere is an escape, and the object
stays.

For a virtual object the pass makes each load the value stored at its byte
offset, removes the allocation, the stores and the link writer, and
replaces the close by a close of each stored owner that is not uncounted,
where the object's close stood.  The refcount pass then cancels those
closes against the dups of the loads.  `for i, x in enumerate(a_list)`
builds no pair this way: the macro `obj.EnumerateListStep` allocates it
(the interpreter refills the enumerate's own pair when nothing else holds it;
the rule `no_pair_recycling` makes `obj.PairIdle` false in a trace),
`py.Unpack.Tuple` reads its two items and closes it.

`_PyTraceVirtual` (`pycore_trace_pass.h`) is the pass's record of such an
object: its allocator, views, stores, loads, link writers and close.  The
stage-4 materialization at exits rebuilds an object that a snapshot holds
from its stores, where the pass today leaves it allocated.  The emitter
also answers a load of a new object's type with the exact type that its
allocator row ensures (`_PyTraceRule_InitField`), so the type guard of the
reader folds.

## Cost

**The rule.**  Every pass is linear or n log n in the trace's length and
its recovery payload (the snapshots' references), by construction.  A
pass reaches instructions only through `_PyTracePass_ForIns()` and the
walker, and asks analyses whose queries cost O(1) or O(log n).  It does not
loop over the trace inside a loop over the trace, and it does not scan
`ir->ins` or a snapshot's arrays directly.  A question that would need a
scan becomes a new analysis, or a new query on an existing one.

**How work is counted.**  `_PyTrace_Work` counts the framework's
primitives: *steps*, the instructions passes step over with
`_PyTracePass_ForIns`; *visits*, the uses the walker gives; *queries*,
analysis queries and the index entries they look at; and *edits*, the
rewriter's edits and the emitter's appends.  A pass's work is the
difference across its run.  Counting primitives rather than time makes the
test exact and free of noise.  It also means that a pass which reads the
trace some other way escapes the count, which is why the rule above is a
rule.

**The scaling test.**  `Lib/test/test_trace_passes.py` builds traces of
five shapes at sizes n, 4n and 16n:

- a chain of `own.Dup`, each closing the one before;
- stores into an object's constant indices, each followed by loads of
  another index;
- owners held across many guards and their snapshots;
- a shared DAG under a repeated guard;
- many values live at once (the allocator's spills).

It runs every registered pass, and the backend's register allocator, on
each, and fails if a 4x step grows the work more than 6x: n log n gives
about 5x at these sizes, quadratic 16x.  It also compiles a long unpack
loop from Python at three sizes and checks the work of emission and of
each pass.  A pass gets this test by being in the registry.

## Debugging

- `-X trace_dump=passes` writes, for every compiled trace, a line
  `pytrace-pass NAME instructions N snapshots M work W` and the trace,
  after emission and after each pass.
- `-X trace_dump` and `-X trace_dump=full` write the final trace, one line
  per log entry or one per instruction.
- `_testinternalcapi.trace_optimize(ins, snaps, mask, kernel)` replays a
  hand-built trace through the emitter and the passes;
  `trace_pass_work(ins, snaps, name, kernel)` gives one pass's work;
  `trace_verify(ins, snaps, kernel)` runs the verifier.
- In a build with assertions, a pass that breaks an invariant fails at
  that pass with the verifier's message ("after dce: ...").

## Adding a pass

Start from `Python/trace_pass_template.c.txt`, a whole-trace pass with
the parts every pass has.  A reduction that needs only an instruction's
operands and what is known before it is a rule instead: a pattern rule in
`Python/register_ops/lib/rules.rop` where the rewrite is a pattern, else a
function in `Python/trace_fold.c` (or `Python/trace_mem.c` for memory) bound
by an engine rule there.

### The checklist

1. **Form.**  Write a rule if the earlier trace decides the reduction;
   write a whole-trace pass only if it needs later instructions.
2. **Effects.**  Decide what may move or go from the op table's effects
   and facts, never from op names, so that a new row is handled.
3. **Ownership.**  After the edit every owned value still has exactly one
   consumer on every path, exits included: a removed close needs its dup
   removed too, and a replaced owner's releases go at the commit.
4. **Snapshots.**  An edit that removes or moves an instruction that can
   exit keeps every exit's homes and releases right.  Walk them with
   `_PyTraceUses`.
5. **Cost.**  Reach instructions only through `_PyTracePass_ForIns` and
   the walker; ask analyses; add a query rather than a scan.
6. **Registry.**  Add a row: the name, a new mask bit (and its constant in
   `Lib/test/test_trace_opt.py`), the form, the cost class, `requires`,
   `preserves`, the run function and the names of its counters in
   `_PyTraceOptStats`.  Declare the run function in
   `pycore_trace_pass.h` and add the file to `Makefile.pre.in`.
7. **Tests.**  `test_trace_passes` runs the pass on the five shapes.
   Add a case to `test_trace_opt` that the pass changes, check the
   differential tests (each loop's results with the pass on and off), and
   add a shape to `test_trace_passes` if the pass has a costly input that
   the five do not cover.
8. **Check.**  Run the `test_trace_*` modules on a build with assertions,
   with `PYTHON_JIT=always` and `PYTHON_TRACE` set to `always`, `exits`
   and `deopt`, and read one kernel's `-X trace_dump=passes`.

## Adding an op

Most ops are `.rop` rows.  An `extern primitive` or `leaf` row becomes a
trace op when `make regen-cases` runs, with its id, view, builder,
descriptor (reps, effects, cases and facts) and out-of-line copy.  The
trace compiler needs no hand-written code for it: the passes read its
contract.

- **The copy.**  The generator writes the row's copy by the conventions
  in the docstring of `Tools/cases_generator/rop_trace_ops.py`: a struct
  by pointer to a `trace.Slot`, a second payload word through an out
  slot, a span that holds its container as one more case.  A row whose
  copy cannot be written is listed at the end of
  `Python/generated_trace_ops.c.h`, and the compiler refuses a loop that
  needs it.  Fix such a row by extending the convention for its class,
  not by writing the row's copy by hand.
- **A machine lowering.**  Declare the op twice.  `machine` in
  `Python/register_ops/lib/machine.rop` says how any target treats it:
  `machine arith.Add (any, any) -> any reads reg reuse;` gives its
  operand and result classes, how its lowering reads operands (`reg`, a
  register; `any`, a register or the slot in place; `none`), and the flags
  `reuse` (the result may take operand 0's register), `fuses` (a flag
  result may fuse into the guard that follows, so its lowering ends in
  `test_done`), `phis`, `leaves` and `calls(Py_REF_DEBUG)`.  `lower x64` in
  `Python/register_ops/lib/x64.rop` says what the target adds (an op's
  module file may hold both rows, as `Objects/listobject.rop` does):
  `lower x64 arith.FloorDivChecked family scaled clobbers(rax, rdx);` names
  the family function `lower_scaled` in `Python/trace_x64_lower.c` that encodes
  it, and the fixed registers it writes beyond its result and the scratch
  registers.  Add the op's case to that family function.  The generator
  holds the classes to the op's reps, refuses a flag result that is not a
  Bool, a missing `lower` row and a reserved or scratch register, and
  writes `generated_trace_machine.c.h` and `generated_trace_x64.c.h`.
  `test_trace_backend` runs each lowered `val` and `arith` row against its
  C lowering on generated values.
- **A test row.**  A `-> Bool` row's `test(...)` lists facts necessary
  for its true result: its true edge establishes them, and a failed one
  folds it to false.  Add `decides` (`test(...) decides`) only when its
  body is true exactly when every fact holds; only such a row folds to
  true on its operands' facts or serves as a kind guard.  A row whose
  body tests more (compact ASCII, an operator that must admit its
  operands) has no `decides`.  The generator checks `decides` on a macro
  against its body; on a leaf or primitive it is the author's audit.
- **A `trace` op.**  Add a `TraceOp` row to `TRACE_OPS`, giving the
  operands' reps and names, the result's rep, the effects and the
  immediate's name, and add what the op writes or spends to
  `TRACE_WRITES` or `TRACE_SPENDS`.  Every `trace` op has a `machine` and a
  `lower x64` row, so it needs a case in `lower_trace` in
  `Python/trace_x64_lower.c` too.  Emit it through its builder.

Then check that `git status` is clean after `make regen-cases`, and run
`test_rop_generator`, `test_trace_backend` and the checklist's step 8.
