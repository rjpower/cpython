# Nursery adoption: first source increment

Source work started 2026-10-31 20:18:11 UTC, following design
`046b8ab07625cb301f5cc6c2be952844a2fbefc714fbdf3e045c9e6635f68729`
and independent review
`3bf6de26d089a4af23dc70190af438ceb230c8bb095630271c1af75aeb1f306d`.

- Worktree: primary `build/worktrees/nursery-adoption`.
- Branch: `boil/gc-nursery-adoption`.
- Base: `32f14069fd2a0b34b67f167621d2de4671369a49`; runtime `d98291018c9`.
- Source/review checkpoint: 21:48:11 UTC (90 minutes).
- Overall dispatch deadline: 2026-11-01 04:18:11 UTC (eight elapsed hours).
- First implementation increment: mandatory age admission, real explicit
  minors, age-aware inspection/checking and debt/test migration. Existing
  automatic-major scheduling remains. No halfway cadence fields or policy.
- No target interpreter, native build or native suite has been run. Independent
  source review must precede the coordinated first-feedback batch.

This is implementation evidence in progress, not a landing or performance claim.

## Source checkpoint

The candidate removes the global age flag and setter. Existing exact cell and
nonempty base-tuple constructors always admit young objects. Explicit generation
zero uses the real minor, including retain/KILL, extras and stress. Automatic
and stress-triggered requests remain majors in this first increment. Existing
main-interpreter/GIL/mimalloc guards remain explicit errors, with no silent major
fallback. Age inspection no longer collects. Public GC docs and the live remote
statistics tests describe generation-zero minors and generation-two majors.

The checker carries a sorted union of old and surviving-young diagnostic records,
preserving original provenance and suppressing artificial-root reports for both
ages on minors. Truly dead young records retire without becoming roots. Ledger
scratch/KILL membership allocation completes before publication or kill-mark
changes. Inventory OOM can retain a committed young ledger; lifecycle preparation
OOM preserves debt without rolling back already-safe survivor promotion. Failed
mark/preparation gets a saturating finite retry distance without clearing debt.

The attempt sequence intentionally moves from B entry to the protected mark
attempt, after initial scratch setup and before quarantine expiry/page inventory.
One sequence tags origins, killed records, quarantine and reports. Failed protected
attempts count; rejected/reentrant entries do not. Each follow-up mark counts.
Quarantine expires at exactly sixteen protected attempts, including mixed kinds
and injected failures, before the next page inventory.

## Reviewed lifetime refinement

Independent source preview found a supported private-constructor path: retain a
unique unpublished tuple through a minor, then legally grow it with
`_PyTuple_Resize`. A moving realloc frees the old block without `PyObject_Free`.
Leaving its diagnostic address in q would cause persistent fail-closed OOM; late
missing-map validation cannot distinguish an address reused for another object.
The coordinator approved a narrow refinement to the frozen design on
2026-10-31: retire diagnostic records at actual object-storage invalidation.

`_PyGC_TraceForgetObject` uses only an integer address, binary search and memmove;
it reads no retiring header, allocates nothing, creates no root and changes no
age or sequence. Ordinary free and dead-block free call it before allocator free.
Successful realloc calls it only when the pointer moves or the new allocation no
longer contains the initialized object header. Failure and valid same-address
resize preserve original provenance. Moving realloc can have already freed the
old block internally: the retirement/map update relies on the existing attached
GIL, nonreentrant allocator interval with no intervening Python callback,
allocation or GIL release. This is not a claim of retirement before internal
allocator free. Still-present old storage unmarked by a completed minor boundary
continues to fail closed.

The scalar `GCState.diagnostic_q_nonempty` only avoids a function call/ledger
lookup on ordinary checker-off object invalidation. It is not a policy or root
registry. Initialization, every q publication, exact removal and finalization
maintain `hint == (trace != NULL && trace->nq != 0)`. The helper and read-only state
getter assert that invariant; the last-record free witness observes it become
zero before any subsequent collection. Quarantine ownership and all unrelated
records remain unchanged.

Preview findings resolved before freeze: finite retry after accepted mark or
preparation OOM; removal of a vacuous empty-cell assertion; protected pending
hints across the actual heap domain; private tuple lifetime and scalar integrity.
The earlier suggested foreign-interpreter stale-ledger path was withdrawn after
checking this fork's actual interpreter-creation guards; no speculative foreign
lifetime infrastructure was added.

## Host-only checks and limits

No target interpreter, native build or native test has run. Host source parsing
checks test syntax and generated child templates without importing the target
modules. The precise-root source checker reports zero errors in changed C files;
the traversal audit has passed. Logs are under this worktree's
`build/adoption-source-feedback/`: `syntax.host.log`,
`precise-root-check.host.log`, `traverse-audit.host.log` and the later
`*.freeze-precheck.log`/`*.freeze.log` receipts. Initial sandbox cache-permission
failures are retained in the unqualified log names; authorized host checks used
`UV_CACHE_DIR=/home/power/.cache/uv`, not another cache. `git diff --check` passes.
Final exact roster is `source-syntax-and-roster.json` in the same directory.
The final checks parse both changed Python test modules and twenty child-script
templates; all six changed C files have zero precise-root checker errors.
Nine deliberate-hole/provenance/lifetime tests require the precise stack fixture
exported only on the supported x86-64 walk platform. Their narrow capability
guard creates no skips on the actual feedback host and leaves ordinary nursery
contract tests available elsewhere. This is unrelated to checker/stress mode;
the old blanket mode exclusions are gone.

## First debug feedback selection

After independent exact-source review, the coordinator binds one debug image to
`NURSERY_DEBUG_PYTHON` and its existing build/gate helpers. Literal first selection:

```sh
PYTHON_GCVERIFY='' PYTHON_GCSTRESS='' "$NURSERY_DEBUG_PYTHON" -m unittest -v test.test_gc.NurseryTests
```

This is twenty methods, with no old verifier/stress nursery skips:

- `test_data_and_survivor_promotion`
- `test_dead_young_cycles_are_reclaimed`
- `test_old_boundary_and_eventual_major`
- `test_minor_preserves_major_debt_and_statistics`
- `test_callback_generation_and_reentrant_collection`
- `test_inspection_preserves_age_and_collection_counts`
- `test_minor_verifier_modes`
- `test_minor_during_allocation_stress`
- `test_failed_major_preparation_preserves_debt`
- `test_failed_mark_preserves_debt_and_backs_off_probe`
- `test_repeated_minors_do_not_starve_automatic_major`
- `test_retained_provenance_across_minors`
- `test_private_tuple_resize_retires_diagnostic_record`
- `test_free_retires_last_diagnostic_record`
- `test_private_tuple_resize_address_reuse_witness`
- `test_ledger_oom_preserves_records_and_age`
- `test_dead_young_record_retires_without_rooting`
- `test_ledger_merge_preserves_sorted_unique_origins`
- `test_kill_detects_young_missing_root`
- `test_quarantine_expires_after_sixteen_mixed_attempts`

On a supported debug image the first class selection starts 37 fresh children:
six initial behavior/inspection children, nine mode children, two stress children,
three preparation failures, six mark failures, one finite-major child, two
retained-provenance children, three resize/free/reuse children, three ledger/dead
record/merge children, one expected KILL failure and one quarantine child. The
inherited KILL repeat below starts twelve children; the retain/extras stress
repeat starts two. The focused proposal therefore totals 51 fresh children.
Every ordinary child asserts actual parsed checker mode/extras and stress through
`_queue_child`; the deliberate expected-abort child uses `_gc_mode_checked` and
checks N0 before the nominated use. This is not a claim of the full nine-mode
cross-product with all stress frequencies.

The mode test checks the collector's parsed configuration and actual minor
callbacks, useful survivor payload, promotion and real young deaths in all nine
debug modes: OFF; retain and KILL, each plain, `pymem`, `structs`, and
`pymem,structs`. It explicitly clears allocation stress. Stress coverage runs
N=1 with thirty cells and N=1000 with 2200 cells, observes actual automatic
majors, then requests an actual minor while stress remains configured. Repeat
that one stress method under `retain:pymem,structs` and `kill:pymem,structs`.

The focused inherited KILL/extras repeat keeps all five migrated original
behavior tests and inspection/reentrancy/debt/OOM checks in the selection:

```sh
PYTHON_GCVERIFY='kill:pymem,structs' PYTHON_GCSTRESS='' "$NURSERY_DEBUG_PYTHON" -m unittest -v \
  test.test_gc.NurseryTests.test_data_and_survivor_promotion \
  test.test_gc.NurseryTests.test_dead_young_cycles_are_reclaimed \
  test.test_gc.NurseryTests.test_old_boundary_and_eventual_major \
  test.test_gc.NurseryTests.test_minor_preserves_major_debt_and_statistics \
  test.test_gc.NurseryTests.test_callback_generation_and_reentrant_collection \
  test.test_gc.NurseryTests.test_inspection_preserves_age_and_collection_counts \
  test.test_gc.NurseryTests.test_minor_during_allocation_stress \
  test.test_gc.NurseryTests.test_failed_major_preparation_preserves_debt \
  test.test_gc.NurseryTests.test_repeated_minors_do_not_starve_automatic_major
PYTHON_GCVERIFY='retain:pymem,structs' PYTHON_GCSTRESS='' "$NURSERY_DEBUG_PYTHON" -m unittest -v \
  test.test_gc.NurseryTests.test_minor_during_allocation_stress
```

Retained-ledger fixtures deliberately request retain themselves. The missing
root trap and exact quarantine fixtures request plain KILL. Rooted young data
always has useful payload checks. The actual address-reuse witness holds at most
8192 replacement size-one tuples (small sub-MiB payload), records attempts and
requires actual old-address reuse with no inherited diagnostic origin. There is
no source guarantee of reuse within that cap: an unobserved reuse is an explicit
missing-evidence failure requiring a feedback decision, never a passing claim.
The deterministic move/in-place/failure regression is separate.

After these focused checks pass, remote statistics compatibility selection:

```sh
PYTHON_GCVERIFY='' PYTHON_GCSTRESS='' "$NURSERY_DEBUG_PYTHON" -m unittest -v \
  test.test_gc_stats.TestGCStats.test_gc_stats_timestamps_for_main_interpreter \
  test.test_gc_stats.TestGCStats.test_gc_stats_for_main_interpreter
```

Its ordinary existing remote-debugging availability guard still applies; no new
nursery skip or unsupported foreign interpreter path is introduced.

## Fault and causal controls

`gc_fail_trace_alloc(stage)` is one-shot scratch failure: 0 disarms, 1 fails ledger
replacement before publication, 2 fails dead inventory after possible ledger
commit, 3 fails protected heap entry after sequence/expiry and before inventory.
Existing `gc_fail_work_alloc(1..3)` covers lifecycle work preparation. Tests require
the stage to have fired, no partial ledger publication, useful live payload,
preserved debt, finite retry and exactly-once eventual finalization. The precise
private-tuple fixture temporarily replaces only OBJ realloc with a NULL-returning
callback and restores the exact allocator before any Python work. This exercises
real allocator failure without poisoning allocation debt with a huge request.

The existing precise missed-root helper holds an actual young cell without an A
root. Retain keeps its original diagnostic; KILL must abort at the nominated
cell type read (or the sanitizer's poisoned access). No old Python owner may
mask that negative control. Two further temporary source ablations remain
coordinator-controlled after source review: force requested minor to major and
require the old-owner retention assertion to fail; reset debt on minor and require
the same debt/finite-major test to fail. Never commit those ablations or ship a
runtime policy toggle.

Stop on the first unexpected feedback failure, retain its exact source/image/log
and state a bounded correction before another native run. No broad suite,
performance conclusion, automatic-cadence decision or landing is claimed here.

## First debug feedback and bounded retirement-oracle correction

2026-10-31, 21:42 UTC. The first native feedback stopped on its first row:
18 of the 20 focused OFF-parent methods passed and two retirement methods
failed. The remaining mode/extras/stress/statistics rows did not run. Preserve
`build/nursery-adoption-feedback-v2/runs/focus-off.log` and the sealed
`build/debug` image; no adoption or complete-feedback acceptance follows.

The separately reviewed two-case expected-failure observation is retained in
`build/nursery-adoption-diagnostic-v1/` (result SHA256
`ade9e44e45f664174641ef8b98b0d4b20deee7215999a3d54d9aac80659ecada`).
Both actual initial target B records were present. In the free case the original
address 2199062537424, origin collection 11, disappeared immediately without a
new collection; unrelated address 2199070414016, origin 3, remained unchanged.
In the resize case original address 2199062536976, origin 12, survived valid
same-address and failed realloc, then disappeared after growth to address
2199081779216. The known unrelated origin 11 and ambient origin 3 remained.
The observation reached the later whole-ledger-empty assertion instead of the
original address-only assertion. Its extra exception-hook prefix can perturb
allocation layout: the original resize failure is preserved and was not
reproduced or relabeled a pass. The original dedicated actual-address-reuse
control passed in the first row. Neither observation justifies a runtime hook
or volatile-frame change.

The coordinator authorized this source-only correction from 21:39 to the fixed
21:49 UTC checkpoint, after independent design acceptance
`retirement-oracle-design-20261031.md` SHA256
`6799cdd3f471ecc3fb0b97e2c0b4210cd46670ce23a5f8e1bcb4af6ac1862a36`.
The real free fixture now requires the target record and exact preservation of
all other observed records, with hint equal to ledger nonemptiness and no
collection-sequence advance. The resize fixture rejects the original
address/origin pair, preserves all previously observed unrelated records across
the move, and retains actual reclamation, payload, valid-in-place and actual
allocator-NULL checks. A later new-origin diagnostic at a recycled address is
not the original allocation. Its final major checks retirement of the known
original diagnostics without assuming the entire ambient ledger is empty.

Last-record coverage is separate: `_PyGC_TestForgetLastRecord()` allocates raw,
unregistered scratch interpreter storage, links only a local one-entry trace
ledger, and calls the same unchanged `_PyGC_TraceForgetObject()`. It returns
observed absent-address count/hint/full-record byte equality, actual matched
removal count/hint, and empty-repeat count/hint. The Python oracle requires
`((1, 1, 1), (0, 0), (0, 0))`. Scratch storage is freed before allocating the
result. This checks metadata invariants only; it does not claim B reachability,
free/realloc behavior, or a real interpreter lifecycle. No real ledger, roots,
ages, allocator protocol, collection or retirement hook changes.

Host syntax checks parse both GC modules and all 20 child templates; the exact
20 method IDs are unchanged. The precise C root checker exits 0 for both changed
C files. The live retirement hook body remains byte-identical to b34931a,
SHA256 `02d9341c448b03b847c124b23e83fc4d662488092d62c3d760f74d237386d658`.
The host receipt is
`build/adoption-source-feedback/retirement-correction-host.json`; no target or
compiler was executed for this correction. The existing parent/child schedule
remains 20 baseline methods/37 children, nine inherited KILL methods/12 children
and one retain/extras stress method/two children: 51 proposed focused children.
A fresh separately owned debug build is mandatory for the new C helper; the old
sealed image cannot provide it. Remaining native feedback stays held for exact
source/helper review and coordinator activation. The original GC deadline
`2026-10-31T22:07:46.664152+00:00` is unchanged.
