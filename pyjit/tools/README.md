# pyjit/tools

Host scripts for qualification, static lint, CPU-15 timing, and diagnosis. Run
Python tools with `UV_CACHE_DIR=/home/power/.cache/uv uv run --no-project python -B`.
See [HANDOFF](../HANDOFF.md) for workflow context.

## Qualification, lint, and promotion

| Tool | Use |
| --- | --- |
| `forge.py` | Default PyJIT wrapper around `iris-forge` (`--workers 32`, `--repo-root BASE/worktrees/tj95`, `--with-shapes --with-mimalloc`, auto-omits the 4 container-broken tests on full suites). Supports `--build-type`, `--matrix all`, `--rerun-failed`, `--local-build release --only-container-excluded`, and passthrough `status`/`results`/`build-log` |
| `lint_static.py` | Fast (`<2s`) deterministic static checker implementing all 25 mechanical `pj-*` rules paired with [lint/catalog.yaml](../lint/catalog.yaml). Usage: `--repo PATH`, `--json`, `--strict`, `--rules` |
| `promote.py` | HTTPS branch push and golden-promotion script (`pyjit/golden` + annotated tag). **Local-only policy: do not invoke `promote.py` during local-tag periods** (use local `git branch -f pyjit/golden HEAD` + `git tag`; see [PROCESS](../PROCESS.md)) |

## Timing

| Tool | Use |
| --- | --- |
| `timing/reserve-cpus.sh on\|off\|status` | Reserves CPUs 7 and 15 for timing (needs `sudo`) |
| `timing/bench-run.sh CMD...` | Runs `CMD` in `bench.slice`, the only cgroup allowed on reserved CPUs |
| `timing/measure.py` | CPU-15 controller: pins timed children to CPU 15, waits for quiet neighbors, writes per-case JSON |
| `timing/checkpoint_measure.py` | Interleaved timing rounds and build snapshots (`measure.py` and `bench/measure_pyperformance.py` load it) |
| `timing/core_quiet.py` | Quiet-core checks loaded by `measure.py` |

## Diagnosis and measurement

| Tool | Use |
| --- | --- |
| `cstack.sh BUILD/python ARGS...` | Prints the C stack of an aborting process without gdb (preloads `abortbt.c`) |
| `sampler/` | `perf-triage-sampler.c` (`LD_PRELOAD` SIGPROF sampler), `perf-triage-symbolize.py`, `analyze-leaf-pcs.py` |
| `code_stats.py` | Static code-object statistics over `Lib/`; `--tests`, `--json PATH` |
| `meth_check.py` | Finds `METH_O`/`METH_FASTCALL` functions whose signatures do not take/return `PyValue` |
| `opaque_inliners.py` | Lists opaque functions that inline a collecting precise function |
| `measure/` | Single-purpose measurement scripts (`measure/box_audit.py -v` lists boxing call sites) |
| `capture_native.py` | Retains a clean executable and requested disassemblies (used by `bench/tests`) |

Check Python style with `uvx ruff check --no-fix pyjit/tools` (the repo config
sets `fix=true`).
