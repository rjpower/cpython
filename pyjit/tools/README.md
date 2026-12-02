# pyjit/tools

Host scripts. Run Python tools with
`UV_CACHE_DIR=/home/power/.cache/uv uv run --no-project python -B`.
[HANDOFF](../HANDOFF.md) says when each runs.

## Timing

| Tool | Use |
| --- | --- |
| `timing/reserve-cpus.sh on\|off\|status` | Reserves CPUs 7 and 15 for timing (needs `sudo`) |
| `timing/bench-run.sh CMD...` | Runs CMD in `bench.slice`, the only cgroup allowed on the reserved CPUs |
| `timing/measure.py` | The CPU-15 controller. Pins each timed child to CPU 15, waits for quiet CPUs, compares a candidate with a control and writes per-case JSON. `E59/jit88/bench/measure_jit.py` and `E59/tj92/int/measure_trace.py` extend it for the JIT and trace modes |
| `timing/checkpoint_measure.py` | Interleaved timing rounds and build snapshots; `measure.py` and `bench/measure_pyperformance.py` load it |
| `timing/core_quiet.py` | Quiet-core checks that `measure.py` loads |

## Diagnosis and measurement

| Tool | Use |
| --- | --- |
| `cstack.sh BUILD/python ARGS...` | C stack of an aborting process, without gdb. Preloads `abortbt.c` |
| `sampler/` | `perf-triage-sampler.c` (an `LD_PRELOAD` SIGPROF sampler), `perf-triage-symbolize.py` and `analyze-leaf-pcs.py` |
| `code_stats.py` | Static code-object statistics over `Lib/`; `--tests`, `--json PATH` |
| `meth_check.py` | Finds `METH_O` and `METH_FASTCALL` functions whose signatures do not take and return values |
| `opaque_inliners.py` | Lists opaque functions that inline a collecting precise function |
| `measure/` | Single-purpose measurement scripts; `measure/box_audit.py -v` lists boxing call sites |
| `capture_native.py` | Retains a clean executable and requested disassemblies (used by `bench/tests`) |

Check lint with `uvx ruff check --no-fix pyjit/tools` (the repo config has
`fix=true`).
