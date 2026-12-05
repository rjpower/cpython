# Performance measurement

Timing is approximate and never gates a step. Correctness gates; performance
is recorded, and a regression that a later step removes is left alone.
[Process](../PROCESS.md) sets the cycle and [HANDOFF](../HANDOFF.md) names the
scripts.

## What is measured

All **45 benchmarks** (the 29 kernels + the 16 real-world pyperformance apps)
form our single unified optimization target — there is no separate "held-out"
set. Trace breakdowns, code-footprint stats, and abort/refusal audits run
across all 45 workloads.

- **29 Kernels (`pyjit/bench/internal/kernels/`):** derived from pyperformance
  with fixed loop counts (`pyjit/bench/run.py`). Micro and memory workloads in
  `internal/micro/` and `internal/memory/` explain a cost; they are not rows of
  the geometric mean.
- **16 Real-World Apps (`T/ho/run.py` / `T/ho/time-ho.sh`):** `django_template`,
  `mako`, `chameleon`, `sympy_expand`, `sqlalchemy_declarative`, `docutils`,
  `html5lib`, `tomli_loads`, `sqlglot_optimize`, `hexiom`, `pyflate`,
  `pprint_pformat`, `argparse_many_optionals`, `bpe_tokeniser`,
  `networkx_k_core`, and `dulwich_log`.
- **8-Benchmark Fast Iteration Core (<10 s per cycle):** hand-picked across all
  45 benchmarks for tight unit/agent inner loops:
  1. `nbody` — tight numeric/FP loop (pure tracing best-case)
  2. `richards` — OO dispatch loop with inlined calls & boolean guards
  3. `deltablue` — deep polymorphic OO call graph (depth 7)
  4. `generators` — generator suspension/resume (`F8`/`M8`, non-traceable)
  5. `mako` — real template app where tracing already wins (`0.735x`)
  6. `sqlalchemy_declarative` — large flat polymorphic ORM + C/SQLite (canonical `M8 + F8` target)
  7. `hexiom` — backtracking search canary for side-trace tree explosion & recursion
  8. `dulwich_log` — medium-codebase app exposing copy-and-patch slowdown with minimal tracing
  *(Optional stress additions: `networkx_k_core` for high-volume side-exit ping-pong and `docutils`/`sympy_expand` for mega-codebase iTLB/icache pressure.)*
- **Metrics.** `instr` (user instructions from `perf stat`, differenced between
  `loops` and `3 * loops`), `time` (CPU-15 median wall time in `off`, `cnp`
  [`PYTHON_JIT=on PYTHON_TRACE=off`], and `on` [`PYTHON_JIT=on PYTHON_TRACE=on`]),
  hardware counters (`cycles`, `IPC`, `branch-misses`, `L1-icache-load-misses`,
  `iTLB-load-misses`), `jit_stats()` + `trace_side_stats()` + `trace_aborts()`,
  and `rss`. The [benchmark guide](../bench/README.md) describes the CLI.
- **Control.** Timing compares a candidate with golden87
  (`684a98eb30e`, tag `pyjit-golden-20261123-contract87`, the JIT off) and with
  the previous golden, in the same session, from frozen builds.
- **Mode.** Only the default mode counts: `PYTHON_JIT=on` and
  `PYTHON_TRACE=on`, with the warm-up. `always`, `exits` and `deopt` are test
  modes. Note: `-X perf` currently installs `py_trampoline_evaluator` (tripping
  `_PyInterpreterState_CallsHooked`), which silently disables tracing until
  `-X jit_perf_map` lands; do not use `-X perf` to profile trace runs.

## How timing runs

1. Reserve CPUs 7 and 15 (`pyjit/tools/timing/reserve-cpus.sh on`).
2. Launch every timing command through `pyjit/tools/timing/bench-run.sh`,
   which runs in the `bench.slice` cgroup.
3. `pyjit/tools/timing/measure.py` pins each timed child to CPU 15, waits for
   the neighbouring CPUs to go quiet and writes per-case JSON.
4. Run nothing on CPUs 4-6 and 12-14 during a timing run; suites use the
   other CPUs.

## Each step and each join

- **Each step** iterates against the **8-benchmark fast core** (`off` / `cnp` /
  `on` timing + trace stats + `perf stat` counters), the smoke set, `lower_all`,
  and unit tests (preferring `iris-forge --prebuilt-dir` / `--workers 32` for
  multi-module sweeps and `--runner exec|bench|profile` for distributed census
  and flamegraphs).
- **Each join** adds full 751-module validation (`release`, `asserts`, `clang`),
  the 29-kernel steady-state instruction sweep + trace census, and the 16-app
  CPU-15 timing + trace breakdown across all 45 benchmarks.
- Instruction counts per loop (tracing on over off) show what the tracing JIT
  saves. They do not see instruction-cache, iTLB, or branch-predictor effects —
  always check `L1-icache-load-misses`, `iTLB-load-misses`, and code footprint
  alongside instruction counts.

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
