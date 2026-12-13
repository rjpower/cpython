# Internal benchmarks

`run.py` runs registered workloads against an explicit interpreter and writes
raw samples with loop counts, units, build identity, and measurement conditions.
The [measurement contract](../design/measurement.md) sets the rules. CPU-15
golden timing runs through [`tools/timing`](../tools/README.md), not `run.py`;
see [HANDOFF](../HANDOFF.md).

## Workloads

- **Kernels**: the 29 timed workloads in `internal/kernels/`, derived from
  pyperformance with fixed loop counts (`run.py` defines names and counts; an
  optional `setup(variant)` prepares data outside `run(loops)`).
- **Micro**: object access, arithmetic, calls, control flow, and resume
  diagnostics in `internal/micro/`. Instruction results subtract the matching
  empty-loop skeleton and keep both raw values.
- **Memory**: fixed live-set, allocation, and collector workloads in
  `internal/memory/`, with fixed object counts across builds.

## Metrics

| Metric | Meaning |
| --- | --- |
| `instr` | User instructions from `perf stat`, differenced between `loops` and `3 * loops`; median of four pairs after warm-up (micro values are per inner iteration less skeleton). |
| `time` | Median of five timed calls after one warm-up, normally ns per loop; collector rows report seconds per fixed allocated GB. |
| `rss` | Peak process RSS in KiB from GNU time; median of three processes. |
| `boxes` | Pystats-only differenced boxing counts (separate low/high processes, so startup variation applies). |

Children use fresh writable bytecode caches, drop inherited `PYTHON*` settings,
and set `PYTHONHASHSEED=0`. Counts are fixed, not calibrated; missing metric
tools or invalid samples fail the run. Timing requires a quiet CPU reservation
(`--max-load` is a guard, not a reservation).

`--perf-records FILE` and `--pystats-records FILE` save raw `perf` / pystats
probe outputs as JSONL alongside the report.

## Usage

```sh
uv run --no-project --python /usr/bin/python3 -- python -B pyjit/bench/run.py \
  --build BUILD_DIR --label candidate --set micro --only int_add \
  --metric instr -o int-add-instructions.json \
  --perf-records int-add-instructions.perf.jsonl
```

`--build` accepts an executable or build directory; `--set` accepts
`kernels,micro,memory` or `all`; `--only` filters names; `--loops` overrides
counts for smoke checks; `--update` adds metrics for the same build.
`compare.py REF.json OTHER.json...` prints ratios to the reference (<1 is
better).

Other entry points:
- `measure_pyperformance.py`: diagnostic pyperformance subset and RSS runs (run
  `pyperf` and `rss` stages separately).
- `ir/run.py`, `ir/dynamic_counts.py`, `ir/static_counts.py`: register-IR
  instruction stats ([register-ir.md](../design/register-ir.md)).
- `tests/`: host tests via
  `uv run --no-project --with pytest python -m pytest pyjit/bench/tests`.

## Archived results

- `results/` (here in `pyjit/bench/results/`) holds **sealed Nov 2026**
  early-runtime and interpreter evidence; do not modify or mix with newer runs.
- Sealed 16-app / 29-kernel evaluation archives live in
  [`pyjit/results/`](../results/) (current verified numbers live in
  [STATUS](../STATUS.md)).
