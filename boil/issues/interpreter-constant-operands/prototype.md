# Bounded representation prototype

First edit: 2026-10-31 20:20:13 UTC. Deadline: 2026-10-31 21:50:13 UTC.
Checkpoints: domain/format at 20:50:13 UTC; fallback/observer/stack at 21:20:13 UTC.

Base: `32f14069fd2`; runtime base `d98291018c9` (native evidence `e9e10d5b503`).
Authority: independent design review `reviews/design-20261031.md`, design SHA
`5b223af69087659cfb6353c0f343b760da051de2c3286e7207bf9070ea5b2892`.

Scope: host-only source and generator prototype, six generic arithmetic
operations and seven existing specializations with an exact 0–255 RHS encoded
in the consumer word. No target interpreter, native build or benchmark is
authorized. At the deadline freeze a complete source candidate or retain and
reject the patch with a concrete blocker. Primary status and log are owned by
the coordinator.

## Domain and format checkpoint

2026-10-31 20:49 UTC: implementation is ready for source review within the
first 30-minute checkpoint. The final seal below will bind its actual commit
and receipts; this checkpoint does not authorize native execution.

The generator appends thirteen physical handlers (315 handler positions in
total) from one `HandlerDomain.sources` relation: six generic operations and
seven existing specialized bodies. It emits body-source, small-form projection,
operation and same-form generic tables. C readers and installation use those
tables; Python specialization families include the projected handlers through
the same relation, including the sampling profiler's live consumer. No DSL
arithmetic or effect body changed. The word remains 64 bits: A destination,
B physical LHS, C exact 0–255 RHS, D feedback. The existing unused format flag
16 marks materialization; the C format structure has not grown. PYC magic is
3730.

The compiler fold runs last, within one reachable basic block, source line
and exception scope. A global saturating use count makes admission linear in
the CFG size and rejects any additional normal, pass-through or implicit use.
The producer must define a fresh temporary and have no folded local store.
Removing its physical RHS reduces the consumer's `nread`, `npop` and `depth`
by one, keeps its output registers, and shifts implicit inputs without losing
them. `_PyRegCfg_OpFormat()` is used by compaction, verification, encoding and
every pass reader. Cross-block folds remain outside this first admission.

## Fallback, stack and observer source proof

This proof is source reasoning plus generated-product controls; it is not an
executed CFG, debugger, exception or OOM result.

- The handler generator still tracks two logical inputs. The RHS starts at
  logical position -1 with an immediate owner and is read through
  `PyValue_FromInt32(IR_FIELD_C(...))`. It has no frame slot to clear or root.
  LHS and result positions remain -2 in the original DSL layout; the physical
  format has one input and destination offset -1. No arbitrary reused stack
  position is treated as constant, and an immediate owner that differs across
  branch paths is rejected by the generator.
- All thirteen generated bodies match their existing bodies after replacing
  only the RHS read, removing its physical consume, and changing entry names.
  The 287 old handler bodies and 288 old format initializers are byte-identical
  to the base. Overflow, calls into Python, destination publication, error
  branches and the remaining LHS guard therefore follow the existing DSL.
  Exact inline integers carry no heap pointer; no mutable frame-slot fact or
  `co_consts` promise is used.
- Specialized misses select the generic operation with the same operand form.
  Installation projects the existing semantic handler through the same source
  relation. An incompatible projection restores the pristine generic handler
  and backs off after the specializer has cleared its feedback body.
  Feedback observations retain their semantic source handler IDs.
- Transparent LINE/INSTRUCTION wrappers interpret no operand field. Their
  canonical opcode is mapped back by `_PyCode_HandlerFor()` to the pristine
  small-form handler. Projection and deopt form lookup use `_PyIR_RealHandler`,
  which resolves a wrapper through pristine code, and no raw wrapper format
  is used as an operand-form witness. Wrappers pause adaptive counters. The
  prepared monitoring test witnesses warmed specialization followed by
  instrumented generic execution and restoration; it does not claim an
  executed wrapped specialized miss.
- `_PyCode_InstrFoldedInputs()` counts the immediate as well as folded local
  loads. `mark_stacks` therefore simulates the original two-input arithmetic
  while exposing the physical stack before the word. A legal `f_lineno`
  entry at the consumer rematerializes its RHS from the same word. The actual
  target test also rebinds the LHS and collects before jumping back.
- Code construction rejects C values above 255 and non-pristine specialized
  forms. Entry zero remains generic and non-specializing. `dis` exposes the
  literal as `Instruction.inline_rhs`, preserving `srcs` as physical slots;
  its actual decoder and the sampling profiler reader have host controls.

## Host evidence and prepared native checks

`build/constant-operands/host-tests.log`: 83 host generator/reader tests pass,
with one pre-existing expected failure. The adapter in `host_tests.py` supplies
only stderr capture and the tool-import context because target `test.support`
uses lazy-import syntax unavailable on uv Python 3.14. Test methods and
assertions are unmodified by the adapter. A direct import first failed on
that syntax. The first generator run then found the expected initializer
change from an explicit zero materialization field; using the existing free
flag preserves all ordinary initializers. A new decoder test initially had
an underscore-excluding enum regex; that host test was corrected and passed.

`host-controls.json` retains intentional in-memory faults and actual assertion
diagnostics: treating C as a slot, emitting wrong-form generic table rows,
and omitting projected specializations from profiler metadata. These controls
earn host structural credit only. `codegen.json` binds all seven reproducible
generator products. `host-audit.json` binds the ordinary-body/format audit,
host AST parses, exact pending target IDs and target module hash. The existing
static C root checker reports zero diagnostics in the eleven changed C/header
files, with refresh receipts for later edits. It checks its supported marked
functions; no C syntax compilation or target build was performed.

Eleven `test.test_ir.SmallRhsTest` methods are prepared in `Lib/test/test_ir.py`,
including actual-C-pass fixtures, 0/255 acceptance and 256/negative/bool/float
rejection, multi/implicit/canonical/region controls, destination aliases,
bool/int-subclass/reflected/in-place fallback, int32 overflow, allocation
failure through the existing `_testcapi.call_with_nomemory`, all existing
specializations, generic misses, rejected incompatible installation, entry
zero, code-word bounds, monitoring restoration and legal line re-entry.
Arithmetic oracles use dynamic C `operator` functions. All target execution
remains pending.

The coordinator's PRIMARY `feedback-plan.md` has been reviewed as the proposed
next scope: one separately authorized 60-minute batch, fresh GCC O1/Py_DEBUG
first, the exact eleven new IDs followed by all `test_ir`, then generator,
dis/code/trace/monitoring checks, followed by fresh O3 behavior and bounded
native emission inspection. The activated manifest must bind origins, literal
argv, effective flags, workers, roots and cleanup. Proposed selection argv,
inside the existing instrumented worker recipe, is
`-m test --randseed 0 --no-randomize -j1 -v -m 'test.test_ir.SmallRhsTest.test_*' test_ir`,
followed by `-m test --randseed 0 --no-randomize -j1 -v test_ir`, then
`-m test --randseed 0 --no-randomize -j1 -v test_generated_cases test_dis test_code test_sys_settrace test_monitoring`.
The initial draft's `-I` was removed at coordinator review: it ignores required
hash-seed and GC environment settings. Origin guards belong in the worker
recipe, and the activated coordinator manifest is authoritative.
The target module origin must be this worktree's `Lib/test/test_ir.py`, with
the hash from the frozen host audit; the fresh executable and extension
origins must belong to its declared build. No command here is a launch grant.

Existing disassembly goldens can change when a constant producer word goes.
Their first actual native failure must be retained, then corrected against
actual output and independently reviewed. No goldens were guessed or relaxed.
There is no native speedup, allocation reduction or qualification claim.
