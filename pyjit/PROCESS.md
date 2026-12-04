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
4. **Half-hour sample.** Each step gets about 30 minutes of checks: the smoke
   set, the trace modes, `lower_all` and the instruction counts of the eight
   hot kernels, plus a short CPU-15 timed check of a few baseline-heavy
   kernels. A regression attributed to a later step does not block this one.
5. **Join.** Full suites run at joins on release, assert and clang, with the
   baseline on and tracing on. Prefer distributing large-scale test suites and
   multi-module unit sweeps across the cluster with `iris-forge`
   (`--workers 32`, `--prebuilt-dir` or remote `--build-type clang`), falling
   back to local `run-full.sh` on split CPUs if the cluster is unavailable.
   Every run passes `--timeout` / `--test-timeout` (release/assert 1200 s,
   debug 3600 s). Debug builds serve diagnosis and refleak runs.
6. **Promotion.** The user selects the golden. `pyjit/golden` moves by
   fast-forward and a tag `pyjit-golden-DATE-NAME`.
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
- Do not amend or rebase pushed commits; the integrator pushes on a schedule.
  Fixes are new commits. No co-author trailers.
- Test hangs are bounded: every regrtest run passes `--timeout`.
- Assert-build sweeps use release with `-O3 -g --with-assertions`.
- If a review tool fails, run one review by another reviewer; do not reword the
  request around a filter.

See [validation](design/validation.md) for the test gates and
[measurement](design/measurement.md) for timing rules.
