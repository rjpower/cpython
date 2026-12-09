# Development process

The integrator owns integration, merged validation, measurement, and
[STATUS](STATUS.md). Start with [GOAL](GOAL.md) and [STATUS](STATUS.md);
[HANDOFF](HANDOFF.md) has paths, flags, and scripts.

## Rebuild policy

This project rebuilds Python and ports extensions. Hard upstream source or
binary compatibility is not an admission gate; update affected callers and
document external edits. Preserve Python behavior, explicit ownership, and
useful errors. Hard crashes from ordinary code (even only under OOM) are
recorded and scheduled for a fix; crashes reachable only from hand-crafted code
objects or `.pyc` files are not must-fix.

## The recurring 4-phase loop (Stage 7+)

Stage 7+ advances toward `0.50×` on the 16-app real-world suite in repeating
4-phase iterations:

1. **Reflect & analyze**: profile the 16-app suite (`perf record`/`perf stat`,
   live JIT asm, latest archive in [results/](results/)) and run
   `lint_static.py --strict` plus review lanes from
   [lint/catalog.yaml](lint/catalog.yaml) (`interfaces`, `meta`, `complexity`,
   `confidence_floor: 0.75`).
2. **Cleanup**: fix high-signal correctness/lint findings (per
   [design/coding-guide.md](design/coding-guide.md)) and prune merged scratch
   worktrees/builds before stacking new compiler complexity.
3. **Speedup**: land focused units targeting the top structural walls in
   [STATUS](STATUS.md) (skipping separate LIR and inline short strings),
   iterating on the fast 8-benchmark core and verifying on the full 45-benchmark
   suite (defined in [design/measurement.md](design/measurement.md)).
4. **Commit**: run full 4-config qualification (`release`, `asserts`, `clang`,
   `clang-asserts` + `PYTHONMALLOC=debug` + `-X jit=always` + `lint_static.py --strict`),
   archive evaluation results, update [STATUS](STATUS.md), and advance the
   golden per the promotion rule below.

## Rounds and units

A round plan orders independent units in parallel and dependent units after
merges. Each unit follows:

1. **Brief**: goal, disjoint file ownership, small-first test ladder, and scope
   cut.
2. **Work**: own worktree and builds; update all callers and generated `.rop`
   products together; leave edits uncommitted for review.
3. **Fast inner loop**: iterate on targeted unit tests and the 8-benchmark core
   ([design/measurement.md](design/measurement.md)); use `forge.py`
   (`--workers 32`, `--rerun-failed`, `--prebuilt-dir` or `--matrix`) for
   distributed test sweeps.
4. **Merge check**: integrator runs `merge-check.sh` (GCC release/assert + Clang
   builds, smoke set, `lower_all.py`, unit tests). Correctness gates merges;
   performance does not.
5. **Join**: full 4-config suites via `forge.py --matrix all` plus local
   `--only-container-excluded` (falling back to local 4-config builds if forge
   is unavailable). Every regrtest run passes `--timeout` (1200 s release/assert,
   3600 s debug).
6. **Promotion (local-only policy)**: fast-forward `pyjit/golden` locally
   (`git branch -f pyjit/golden HEAD`) and create a local tag
   `pyjit-golden-DATE-NAME`. Do **not** run `pyjit/tools/promote.py` or
   `git push` until remote promotion is explicitly re-enabled.

## Rules

- Gate on correctness, never on intermediate timing or digest/identity checks;
  only default mode (`PYTHON_JIT=on`, `PYTHON_TRACE=on`) counts for performance.
- Every declared `.rop` handler, stub, and extern has an explicit contract
  verified by the generator, never inferred.
- Never amend or rebase pushed commits; fixes are new commits; no co-author
  trailers.
- Assert sweeps use release builds with `-O3 -g --with-assertions`; debug builds
  serve diagnosis and refleak runs.
- If a review tool fails, run one review by another reviewer rather than
  rewording around a filter.

See [validation](design/validation.md) for test gates and
[measurement](design/measurement.md) for benchmark lists and timing rules.
