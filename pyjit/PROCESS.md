# Development process

The integrator owns integration, merged validation, measurement and
[STATUS](STATUS.md). Start with the [goal](GOAL.md) and [STATUS](STATUS.md);
[HANDOFF](HANDOFF.md) has the paths and scripts.

## Rebuild policy

This project rebuilds Python and ports extensions. Hard upstream source or
binary compatibility is not an admission gate. Update affected callers and
document external edits. Preserve Python behavior, explicit ownership and useful
errors. Hard crashes from ordinary code, even only under out-of-memory, are
recorded and scheduled for a fix. Crashes reachable only from hand-crafted code
objects or `.pyc` files are not must-fix.

## The recurring 4-phase improvement loop (Stage 7+)

Stage 7+ advances toward `0.50×` across the 16-app real-world suite in
repeating 4-phase iterations:

1. **Reflect & analyze.** Profile the 16-app suite (`perf record`/`perf stat`,
   live JIT assembly, DWARF callgraphs, archived baselines under
   [results/stage6_16app_baseline/](results/stage6_16app_baseline/cross_app_2x_amdahl_report.md))
   and run `python3 pyjit/tools/lint_static.py` plus review lanes from
   [lint/catalog.yaml](lint/catalog.yaml) (`interfaces`, `meta`, `complexity`,
   `confidence_floor: 0.75`).
2. **Cleanup.** Pay down high-signal architectural/lint findings (following
   [design/coding-guide.md](design/coding-guide.md)) and prune stale merged
   worktrees/scratch builds before stacking new compiler complexity.
3. **Speedup.** Land focused units across the 6 general levers (skipping LIR and
   inline short strings for now), iterating on the 8-benchmark core and
   verifying on the full 16-app + 29-kernel suites.
4. **Commit.** Run full 4-build qualification (`forge.py --matrix all` + local
   container-excluded checks), update [STATUS](STATUS.md) and archived results,
   and tag the golden **locally only** during the autonomous grind.

## A round

A round has a plan with stages. Each stage is a set of units, ordered so that
independent units run in parallel and later units build on merged ones. The plan
goes to the user for review before work starts.

## A unit

1. **Brief.** One file states the goal, the files the unit owns, a deadline, a
   small-first test ladder, a report every 30 minutes and a scope cut. A shared
   rules file binds every unit.
2. **Work.** The unit has its own worktree and builds. Units own disjoint files
   or agree interfaces first. They update every caller and generated product
   together and leave work uncommitted for review.
3. **Merge check.** The integrator runs `merge-check.sh`: release, assert and
   clang builds; the smoke set on release (JIT off and always) and assert;
   `lower_all` under the verifier; the unit's own test modules. Correctness
   gates the merge. Performance does not.
4. **Fast inner loop (unit & coordinator).** Units iterate against the
   **8-benchmark representative core** (`nbody`, `richards`, `deltablue`,
   `generators`, `mako`, `sqlalchemy_declarative`, `hexiom`, `dulwich_log` —
   <10 s full cycle covering all workload regimes of the unified 45-benchmark
   suite) plus targeted unit tests. Use `iris-forge` aggressively during
   development, not just at joins:
   - Ship local builds via `--prebuilt-dir` (content-hashed S3 upload once) or
     remote `--build-type` / `--matrix release,asserts,clang` with S3 `sccache`.
   - Use `--workers 32` for multi-module test sweeps, `--rerun-failed` to loop
     on failures, and `--runner exec|bench|profile` (`--batch-target-seconds 0`
     with `--shards N`) for parallel trace-census, A/B benchmark, and
     sampling/pystats flamegraph sweeps across the 45 benchmarks.
5. **Join.** Full suites run at joins on release, assert and clang, with the
   baseline on and tracing on via `iris-forge --workers 32` (plus local runs
   for container-excluded `test_socket`, `test_c_stack_unwind`, and
   `test.test_multiprocessing_forkserver.test_misc`), falling back to local
   `run-full.sh` on split CPUs if the cluster is unavailable. Every run passes
   `--timeout` / `--test-timeout` (release/assert 1200 s, debug 3600 s). Debug
   builds serve diagnosis and refleak runs.
6. **Promotion.** During the autonomous Stage 7+ grind, golden promotion is
   **local-only**: fast-forward `pyjit/golden` (`git branch -f pyjit/golden
   HEAD`) and create a local tag `pyjit-golden-DATE-NAME`. Do **not** run
   `pyjit/tools/promote.py` or `git push` until remote promotion is explicitly
   re-enabled.
7. **Readout.** Each stage ends with a one-page readout (what landed, numbers,
   correctness, assessment, process, next). Whole-project reviews run in the
   background and feed the plan.

## Rules

- Per step, be rigorous and correct. Record performance; leave work on the
  table that a later step removes. No stopgaps and no intermediate performance
  gates.
- Timing never gates. It runs on CPU 15 against golden87 with its JIT off, and
  only default-mode (warm-up) performance counts. `always` is a test mode.
- No identity or digest gates. Gate on correctness and significant performance
  deltas.
- Give each declared handler, stub and extern an explicit contract that the
  generator verifies and never infers.
- Do not amend or rebase pushed commits. During the autonomous grind keep all
  commits and golden tags strictly local (no `promote.py`, no `git push`). Fixes
  are new commits. No co-author trailers.
- Test hangs are bounded: every regrtest run passes `--timeout`.
- Assert-build sweeps use release with `-O3 -g --with-assertions`.
- If a review tool fails, run one review by another reviewer; do not reword the
  request around a filter.

See [validation](design/validation.md) for the test gates and
[measurement](design/measurement.md) for timing rules.
