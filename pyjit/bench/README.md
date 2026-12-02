# Internal benchmarks

`run.py` runs the registered workloads against an explicit interpreter and
writes raw samples with loop counts, units, build identity and measurement
conditions. The [measurement contract](../design/measurement.md) sets the
rules. The CPU-15 timing of the golden against golden87 runs through
[`tools/timing`](../tools/README.md), not through `run.py`; see
[HANDOFF](../HANDOFF.md).

## Workloads

- **Kernels:** the 29 timed workloads in `internal/kernels/`, derived from
  pyperformance with fixed loop counts. `run.py` defines the names and counts.
  An optional `setup(variant)` prepares data outside the timed `run(loops)`
  call.
- **Micro:** object access, arithmetic, calls, control flow and resume
  diagnostics in `internal/micro/`. Instruction results subtract the matching
  empty-loop skeleton and keep both raw values. Read a workload's body before
  drawing conclusions about folding or dispatch.
- **Memory:** fixed live-set, allocation and collector workloads in
  `internal/memory/`, with fixed object counts across builds.

## Metrics

| Metric | Meaning |
| --- | --- |
| `instr` | User instructions from `perf stat`, differenced between `loops` and `3 * loops`; median of four pairs after warm-up. Micro values are per inner iteration, less the skeleton. |
| `time` | Median of five timed calls after one warm-up, normally ns per loop; collector rows report seconds per fixed allocated GB. |
| `rss` | Peak process RSS in KiB from GNU time; median of three processes. |
| `boxes` | Pystats-only differenced boxing counts, with handler-entry, handler-pair and box-site breakdowns. These are differences of separate low and high processes, so they include startup variation and can be negative. |

Children use fresh writable bytecode caches, drop inherited `PYTHON*` settings
and set hash seed 0. Workload counts are fixed, not calibrated. A missing
metric tool or an invalid sample fails the run. Timing needs a quiet
reservation; `--max-load` is a guard, not a reservation.

`--perf-records FILE` keeps the original `perf` output, command, return status
and stdout/stderr for every probe, warm-up and sample as JSONL, in a new file
distinct from the report. `--pystats-records FILE` does the same for pystats
dumps.

## Usage

```sh
uv run --no-project --python /usr/bin/python3 -- python -B pyjit/bench/run.py \
  --build BUILD_DIR --label candidate --set micro --only int_add \
  --metric instr -o int-add-instructions.json \
  --perf-records int-add-instructions.perf.jsonl
```

`--build` takes the executable or its build directory. `--set` accepts
`kernels,micro,memory` or `all`; `--only` narrows names; `--loops` overrides
counts for smoke checks; `--update` adds metrics to an existing file for the
same build. `compare.py REF.json OTHER.json...` prints ratios to the reference;
below 1 means less time, fewer instructions or less memory.

Other entry points:
- `measure_pyperformance.py`: diagnostic pyperformance subset and RSS runs.
  Run its `pyperf` and `rss` stages one at a time.
- `ir/run.py`, `ir/dynamic_counts.py`, `ir/static_counts.py`: register-IR
  instruction statistics (see [register-ir.md](../design/register-ir.md)).
- `tests/`: host tests of the above. Run with
  `uv run --no-project --with pytest python -m pytest pyjit/bench/tests`.

`results/` holds recorded data. Read a result's own header for the build and
conditions it ran under.
