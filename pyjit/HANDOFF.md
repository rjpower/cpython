# Integrator handoff

Paths, builds, runtime flags, scripts, and hazards. Do not build in this docs
checkout. Read [STATUS](STATUS.md) (for the current golden SHA/tag) and
[PROCESS](PROCESS.md) first.

## Paths

`BASE` = `/home/power/code/cpython/.worktrees/python-boil-the-ocean/build`,
`E59` = `BASE/pyjit-link-wave1/register-semantics59`, `T` = `E59/tj95`.

| What | Where |
| --- | --- |
| Docs checkout (this repo) | `/home/power/code/cpython/.worktrees/python-jit`, branch `weaver/python-jit`, `pyjit/` |
| Runtime integration tree | `BASE/worktrees/tj95`, branch `pyjit/tj95` (golden SHA/tag in [STATUS](STATUS.md)) |
| Main upstream checkout | `/home/power/code/cpython` |
| Integration builds | `BASE/tj95-{release,assert,clang}` and `/tmp/tj95-clang-asserts` |
| Active frozen baselines | `BASE/baseline-*`, `BASE/golden87-{release,assert,debug}` (`684a98eb30e`), `BASE/contract87`, `BASE/boil-7a` (never rebuild) |
| Library sysroot | `BASE/devlibs/root` — export `PKG_CONFIG_SYSROOT_DIR` for every `make`/`configure` |
| Register families & lint | `Python/register_ops/*.rop` (runtime); [lint/catalog.yaml](lint/catalog.yaml), [tools/lint_static.py](tools/lint_static.py) |
| Benchmarks & results | [bench/README.md](bench/README.md) (`pyjit/bench/run.py`), `T/ho/run.py` (16 apps), [results/](results/) |

## Runtime flags

- `PYTHON_JIT=off|on|always` (or `-X jit=...`): toggle method + trace JIT (`on` is default; `always` is test-only).
- `PYTHON_TRACE=off|on|always|exits|deopt` (default `on`), `PYTHON_TRACE_CODE_BUDGET`: control loop tracing and global trace budget.
- `-X jit_perf_map` / `PYTHON_JIT_PERF_MAP=1`: write `/tmp/perf-PID.map` for `perf record` (do not use `-X perf`, which disables tracing).
- `-X method_dump=summary|cfg|ir|inline|all`, `-X trace_dump=summary|passes`: compiler diagnostics.

## Scripts

Run host Python as `UV_CACHE_DIR=/home/power/.cache/uv uv run --no-project python -B`.

| Script | Use |
| --- | --- |
| `T/mkbuild.sh UNIT COMMIT` | Creates `BASE/worktrees/tj95-UNIT` and builds `BASE/tj95UNIT-ROLE` (`ROLES` picks `release assert debug clang`). Integrator only |
| `T/int/merge-check.sh LABEL [mods]` | Release/assert/clang builds, smoke set, `lower_all.py`, magic-number guard, named modules |
| `E59/rir90/smoke.sh MODE`, `lower_all.py` | Smoke set (from a build dir) and verifier lowering over all code objects |
| `pyjit/tools/forge.py` | Default `iris-forge` wrapper (`--workers 32`, `--matrix all`, `--rerun-failed`, auto-omits 4 container-broken tests; `--local-build release --only-container-excluded` verifies those 4 locally in ~35 s) |
| `pyjit/tools/lint_static.py --strict` | `<2s` mechanical checks for the 7 static `pj-*` rules in [lint/catalog.yaml](lint/catalog.yaml) |
| `T/int/run-full.sh` | Local full-suite fallback when forge is unavailable |
| `T/ho/run.py`, `T/ho/time-ho.sh` | 16-app real-world suite (interleaved CPU-15 rounds) |
| `T/int/trace-census.py BUILD LABEL` | Loop compile / refusal census across kernels |
| `pyjit/tools/timing/bench-run.sh` | Launches timing commands in `bench.slice` (CPU 15 via `measure.py`) |

## Timing & CPU allocation

1. `pyjit/tools/timing/reserve-cpus.sh on` reserves CPUs 7 and 15 (`sudo`; `off` releases; `status` inspects; cleared on reboot).
2. Wrap every timing driver in `pyjit/tools/timing/bench-run.sh` from the docs checkout so children inherit `bench.slice` without stripping `PYTHON_TRACE`/`PYTHONPATH`.
3. `measure.py` pins timed children to CPU 15 and gates on quiet neighbors (CPUs 4–6, 12–14); run nothing on those CPUs during timing (keep concurrent suites on CPUs 0–3, 8–11).
4. Normal CPU split: units use CPUs 0–3 and 8–11; integrator uses 4–6 and 12–14 (or all 14 when no timing runs). Cap concurrent smoke runs at 3.

## Hazards

- Never build, check out, or modify a frozen baseline build or worktree.
- Only the integrator runs `mkbuild.sh`, merge checks, full suites, and commits to this docs checkout.
- Opcode renumbering requires a `PYC_MAGIC_NUMBER` bump (guarded by `merge-check.sh`).
- Keep Clang in every qualification sweep: GCC misses Clang-only attribute errors.
- Always verify `import _testinternalcapi` first; if missing, tests silently skip instead of failing.
- Keep `test_register_construct` and `test_register_speculation` in the smoke set; do not run parser/generator suites under debug builds.
- `PYTHON_FOR_REGEN` in copied Makefiles must be `uv run --no-project python -B` (`mkbuild.sh` sets it).
- Instruction counts miss icache/branch-predictor effects; check timing swings with a padding relink before blaming code.
- **Local-only golden policy**: do not run `pyjit/tools/promote.py` or `git push` (see [PROCESS](PROCESS.md)); never amend or rebase pushed commits.
