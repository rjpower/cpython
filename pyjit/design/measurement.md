# Performance measurement

Timing is approximate and never gates a step. Correctness gates; performance is
recorded, and live numbers live in [STATUS](../STATUS.md). [Process](../PROCESS.md)
sets the cycle and [HANDOFF](../HANDOFF.md) names the scripts.

## What is measured

All **45 benchmarks** (29 kernels + 16 real-world pyperformance apps) form one
unified optimization target — there is no separate held-out set. Trace
breakdowns, code-footprint stats, and abort/refusal audits run across all 45
workloads.

- **29 Kernels (`pyjit/bench/internal/kernels/`):** derived from pyperformance
  with fixed loop counts (`pyjit/bench/run.py`). Micro and memory workloads in
  `internal/micro/` and `internal/memory/` explain specific costs and are
  excluded from the geometric mean.
- **16 Real-World Apps (`T/ho/run.py` / `T/ho/time-ho.sh`):** `django_template`,
  `mako`, `chameleon`, `sympy_expand`, `sqlalchemy_declarative`, `docutils`,
  `html5lib`, `tomli_loads`, `sqlglot_optimize`, `hexiom`, `pyflate`,
  `pprint_pformat`, `argparse_many_optionals`, `bpe_tokeniser`,
  `networkx_k_core`, and `dulwich_log`.
- **8-Benchmark Fast Iteration Core (<10 s per cycle):** hand-picked across all
  45 workloads for tight inner loops: `nbody` (tight FP loop), `richards` (OO
  dispatch + inlined calls), `deltablue` (deep polymorphic OO), `generators`
  (generator suspend/resume), `mako` (template rendering),
  `sqlalchemy_declarative` (large flat polymorphic ORM + SQLite), `hexiom`
  (backtracking search / side-trace canary), and `dulwich_log` (medium-codebase
  Method JIT pressure with minimal tracing). Optional stress additions:
  `networkx_k_core` (side-exit ping-pong) and `docutils`/`sympy_expand`
  (icache/iTLB pressure).
- **Metrics.** `instr` (user instructions from `perf stat`, differenced between
  `loops` and `3 * loops`), `time` (CPU-15 interleaved median wall time in `off`
  [`PYTHON_JIT=off`], `TRACE=off` [`PYTHON_JIT=on PYTHON_TRACE=off`, Method JIT
  only], and `on` [`PYTHON_JIT=on PYTHON_TRACE=on`]), hardware counters
  (`cycles`, `IPC`, `branch-misses`, `L1-icache-load-misses`, `iTLB-load-misses`),
  `jit_stats()` / `trace_side_stats()` / `trace_aborts()`, and `rss`. See
  [bench/README.md](../bench/README.md).
- **Control & mode.** Timing compares a candidate against the frozen baseline
  (golden87 / current golden recorded in [STATUS](../STATUS.md)) in the same
  interleaved session. Only default mode (`PYTHON_JIT=on PYTHON_TRACE=on`)
  counts for headline scores; `always`, `exits`, and `deopt` are test modes.
- **Perf profiling.** `-X jit_perf_map` (`PYTHON_JIT_PERF_MAP=1`) is live and
  writes `/tmp/perf-<pid>.map` for Method JIT and Trace JIT code without
  tripping `_PyInterpreterState_CallsHooked`. Do not use `-X perf`, which
  installs `py_trampoline_evaluator` and disables tracing.

## How timing runs

1. Reserve CPUs 7 and 15 (`pyjit/tools/timing/reserve-cpus.sh on`).
2. Launch every timing driver through `pyjit/tools/timing/bench-run.sh` so
   children inherit `bench.slice` without stripping `PYTHON_TRACE`/`PYTHONPATH`.
3. `pyjit/tools/timing/measure.py` pins timed children to CPU 15, waits for
   quiet neighboring CPUs (4–6, 12–14), and writes per-case interleaved JSON.
4. Run nothing on CPUs 4–6 and 12–14 during a timing run; suites use the other
   CPUs.

## Each step and each join

- **Each step** iterates on the 8-benchmark fast core (`off` / `TRACE=off` /
  `on` timing + trace stats + `perf stat`), smoke tests, `lower_all`, and unit
  tests (using `pyjit/tools/forge.py` with 32 workers for multi-module sweeps).
- **Each join** adds full-suite validation across the 4-config matrix, the
  29-kernel steady-state instruction sweep + trace census, and interleaved
  CPU-15 timing + trace breakdown across all 45 benchmarks.
- Instruction counts miss icache, iTLB, and branch-predictor effects: always
  read `L1-icache-load-misses`, `iTLB-load-misses`, and code footprint alongside
  instruction counts.

## Reading results

- Ratios are candidate over control (`< 1.0` is faster); state the control and
  convention in every table. Report raw vectors, median, min, max, and
  `100 * (max / min - 1)` spread (in-process samples are correlated, not a CI).
- A geomean normalizes across workloads; never infer one patch's effect from a
  union of patches.
- Before RSS comparisons, warm every compared binary and `build/lib.*/*.so` into
  page cache (`fincore`) to avoid ~1 MiB cold-file skew on ZFS; separate
  `RssAnon` and `RssFile` when they disagree.
- Keep raw and empty-loop-adjusted instruction counts; use disjoint profile
  attribution so categories do not overlap. Preserve regressions and failed
  runs, and never tune workloads after seeing scores.
