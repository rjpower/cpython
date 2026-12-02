# Performance measurement

Timing is approximate and never gates a step. Correctness gates; performance
is recorded, and a regression that a later step removes is left alone.
[Process](../PROCESS.md) sets the cycle and [HANDOFF](../HANDOFF.md) names the
scripts.

## What is measured

- **Kernels.** 29 timed workloads in `pyjit/bench/internal/kernels/`, derived
  from pyperformance with fixed loop counts. `pyjit/bench/run.py` defines the
  names and counts. Micro and memory workloads in `internal/micro/` and
  `internal/memory/` explain a cost; they are not rows of the kernel geometric
  mean.
- **Metrics.** `instr` (user instructions from `perf stat`, differenced between
  `loops` and `3 * loops`, median of four pairs), `time` (median of five timed
  calls after one warm-up) and `rss` (peak RSS, median of three processes).
  The [benchmark guide](../bench/README.md) describes the CLI.
- **Control.** Timing compares a candidate with golden87
  (`684a98eb30e`, tag `pyjit-golden-20261123-contract87`, the JIT off) and with
  the previous golden, in the same session, from frozen builds.
- **Mode.** Only the default mode counts: `PYTHON_JIT=on` and
  `PYTHON_TRACE=on`, with the warm-up. `always`, `exits` and `deopt` are test
  modes.

## How timing runs

1. Reserve CPUs 7 and 15 (`pyjit/tools/timing/reserve-cpus.sh on`).
2. Launch every timing command through `pyjit/tools/timing/bench-run.sh`,
   which runs in the `bench.slice` cgroup.
3. `pyjit/tools/timing/measure.py` pins each timed child to CPU 15, waits for
   the neighbouring CPUs to go quiet and writes per-case JSON.
4. Run nothing on CPUs 4-6 and 12-14 during a timing run; suites use the
   other CPUs.

## Each step and each join

- **Each step** gets a sample of about half an hour: the smoke set, the trace
  modes, `lower_all` under the verifier, the instruction counts of the eight
  hot kernels, and a short CPU-15 timed check of a few baseline-heavy kernels.
- **Each join** adds the full timing session over all 29 kernels, two rounds,
  and a census: `trace-census.py` lists which loops compile and which are
  refused, and why. The golden's census is 94 compiled and 23 refused.
- Instruction counts per loop (tracing on over off) show what the tracing JIT
  saves. They do not see instruction-cache or branch-predictor effects, so
  equal counts with different times point at code placement. Test placement
  first (relink with padding) before blaming code.

## Reading results

- The runner reports candidate over control; below 1 is faster. State the
  control and the convention in every table.
- Report raw vectors, median, minimum, maximum and `100 * (max / min - 1)`
  spread. Samples within one process are correlated; they are not a
  confidence interval.
- A geometric mean is a normalized comparison of workloads, not a total.
  Do not infer one patch's effect from a union of patches.
- Before an RSS comparison, read every compared build's `python` and its
  `build/lib.*/*.so` fully into the page cache (check with `fincore`): on
  this ZFS host a freshly linked binary is cached and an older one is not,
  which moved file-backed RSS by about 1 MiB. Report `RssAnon` and `RssFile`
  apart when they disagree.
- Keep raw and adjusted instruction results, and state the empty-loop
  correction. Check the executed path before interpreting an arithmetic
  diagnostic.
- Inclusive profile categories overlap. A disjoint attribution gives each
  sample one category and keeps the unknown and residual samples.
- Preserve regressions and failed runs. Repeat a measurement only for a
  specific unresolved question; do not tune workloads after seeing the score.
