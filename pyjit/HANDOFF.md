# Integrator handoff

Paths, builds, scripts and hazards for taking over today. The runtime source is
not in this checkout; do not build here. Read [STATUS](STATUS.md) and
[PROCESS](PROCESS.md) first.

## Paths

`BASE` is `/home/power/code/cpython/.worktrees/python-boil-the-ocean/build`.
`E59` is `BASE/pyjit-link-wave1/register-semantics59`. `T` is `E59/tj95`, the
last round's directory.

| What | Where |
| --- | --- |
| Docs checkout (this one) | `/home/power/code/cpython/.worktrees/python-jit`, branch `weaver/python-jit`, directory `pyjit/` |
| Runtime source, integration | `BASE/worktrees/tj95`, branch `pyjit/tj95`, at the golden `b4b765622bc` |
| Golden branch | `pyjit/golden`; tags `pyjit-golden-*`, latest `pyjit-golden-20261206-stage6-3-direct-ccalls-trace-hygiene`. **Autonomous grind policy: local-only** (`git branch -f pyjit/golden HEAD` + local `git tag`; do **not** run `promote.py` or `git push` until re-enabled) |
| Coding & architectural rubric | [design/coding-guide.md](design/coding-guide.md) (mandatory rules for target isolation, single-owner config/logging/policy/planner, `#ifdef` boundaries, pit-of-success builders) |
| Lint catalog & static checker | [lint/catalog.yaml](lint/catalog.yaml) (14 `pj-*` rules across `interfaces`/`meta`/`complexity`) and [tools/lint_static.py](tools/lint_static.py) (`<2s` deterministic checks against `BASE/worktrees/tj95`) |
| Stage 6 16-app baseline archive | [results/stage6_16app_baseline/](results/stage6_16app_baseline/cross_app_2x_amdahl_report.md) (`cross_app_2x_amdahl_report.md` + compact JSON profiles) |
| Builds of the integration | `BASE/tj95-{release,assert,clang}` |
| Frozen golden builds | `BASE/tj95f96g-release` (`62833e39b71`), `BASE/tj95s96g-release` (`412063ffe16`), `BASE/tj95hoist95g-release` (`1de3e678f2c`), `BASE/tj95see95g-release` (`40a050776ab`), `BASE/tj94-{release,assert,clang}` (`da295629781`; `mkbuild.sh` copies its builds from these) |
| Timing control | `BASE/golden87-{release,assert,debug}` at `684a98eb30e`; never rebuild |
| Library sysroot | `BASE/devlibs/root`; export `PKG_CONFIG_SYSROOT_DIR` to it for every `make` and `configure` |
| Register families | `Python/register_ops/*.rop` in the runtime source |
| Benchmarks | `pyjit/bench/run.py`; kernels in `pyjit/bench/internal/kernels/`; driver `pyjit/bench/internal/driver.py` |
| Timing tools | `pyjit/tools/timing/` |
| Module logs (extensions each build produced) | `T/bench/modules-BUILD-SHA.txt`; golden87's is `E59/jit88/bench/modules-golden87-release.txt` |

A round gets its own directory under `E59` (the last was `T`): `plan.md`,
`common.md`, `brief-UNIT.md`, `agents.tsv`, `coordinator.md` (the log), one
directory per unit with `progress.md` and `report.md`, and `int/` and `bench/`
for the integrator's checks. Copy `mkbuild.sh` and `int/` from the previous round and
edit the names.

## Scripts

| Script | Use |
| --- | --- |
| `T/mkbuild.sh UNIT COMMIT` | Makes worktree `BASE/worktrees/tj95-UNIT` and builds `BASE/tj95UNIT-ROLE` by copying a frozen build, re-pointing it and rebuilding. `UNIT` `main` is the integration. `ROLES` picks `release assert debug clang`. Only the integrator runs it. The log is `T/mkbuild-*.log` |
| `T/int/merge-check.sh LABEL [test modules]` | Merge check: release, assert and clang builds, smoke set, `lower_all`, magic-number guard, the named modules. Refuses a label already used. `CHECK_WT` and `CHECK_BUILDS` point it at a unit's worktree and builds. Output is `T/int/merge-LABEL/summary.txt` |
| `E59/rir90/smoke.sh MODE` | The smoke set, run from a build directory |
| `E59/rir90/lower_all.py` | Lowers every code object under the verifier |
| `T/int/run-full.sh LABEL UNIT ROLE:MODE...` | Local full suites, for example `release:on assert:always`. Slow modules go first (`E59/jit88/int/slow-first.txt`). Output is `T/int/full-LABEL/rc.txt`. Prefer `iris-forge` below for large-scale sweeps when the cluster is up |
| `pyjit/tools/forge.py` | Default PyJIT wrapper around `iris-forge` (`~/code/cpython-forge`, Marin Iris `cw-rno2a`, S3 source/build/sccache cache) and local builds. Defaults to `--workers 32`, `--repo-root BASE/worktrees/tj95`, `--configure-flag=--with-shapes --configure-flag=--with-mimalloc`, `--no-live-logs`, and omits the 4 container-broken tests (`test_socket`, `test_c_stack_unwind`, `test.test_multiprocessing_forkserver.test_misc`, `test_httplib`) on full `regrtest` suites by passing the filtered `Lib/test` list (never pass `--test-arg -x` or rely on `--ignore`, which breaks batches / exits 4). Supports `--build-type`, `--matrix all` (`release,asserts,clang,clang-asserts`), `--env`, `--rerun-failed`, `--include-container-tests`, `--dry-run`, passthrough subcommands (`status`, `results`, `build-log`), and `--local-build release\|assert\|clang` (use `--local-build release --only-container-excluded` to verify the 4 omitted tests locally in ~35s). For raw `exec`/`bench`/`profile` sweeps, pass `--runner` or use `iris-forge` directly; native `perf` counters still run locally |
| `pyjit/tools/lint_static.py` | Fast (`<2s`) mechanical static lint checks (`--repo`, `--json`, `--strict`) paired with [lint/catalog.yaml](lint/catalog.yaml). Run in Phase 1 (`reflect & analyze`) and Phase 2 (`cleanup`) of the 4-phase loop |
| `pyjit/tools/promote.py` | HTTPS push & golden-promotion script (**DISABLED during the autonomous Stage 7+ grind — do not run `promote.py` or `git push` until re-enabled**; use local `git branch -f pyjit/golden HEAD` + local `git tag pyjit-golden-DATE-NAME` instead) |
| `T/ho/run.py`, `T/ho/time-ho.sh` | Runs the 16 real-world pyperformance apps (now part of the unified 45-benchmark target suite); pass `--only nbody ...` or use the 8-benchmark fast iteration core (`nbody`, `richards`, `deltablue`, `generators`, `mako`, `sqlalchemy_declarative`, `hexiom`, `dulwich_log`) |
| `T/int/trace-census.py BUILD LABEL` | Which loops compile, which are refused and why |
| `T/int/instr-loop.sh`, `T/int/join-counts*.sh` | Instruction counts per loop and the join's census |
| `T/int/cpu15-tj95.sh LABEL BUILD "off on" 2` | CPU-15 timing of a build against golden87. Run through `pyjit/tools/timing/bench-run.sh`; it uses `pyjit/tools/timing/measure.py`, `E59/jit88/bench/measure_jit.py` and `E59/tj92/int/measure_trace.py` |
| `T/int/time-j95s3.sh SHA` | A full timing session: candidate, golden, then the table. Copy it for the next round |
| `T/int/timing-table.py LABEL GOLDEN-LABEL` | Per-kernel table over golden87 |

Run host Python as `UV_CACHE_DIR=/home/power/.cache/uv uv run --no-project python -B`.

## Timing

1. `pyjit/tools/timing/reserve-cpus.sh on` reserves CPUs 7 and 15 (needs
   `sudo`). `off` releases them; `status` shows the state. A reboot clears it.
2. Launch every timing command through `pyjit/tools/timing/bench-run.sh`, from
   the docs checkout. It runs in `bench.slice`, the only cgroup allowed on the
   reserved CPUs.
3. `measure.py` pins timed children to CPU 15 and waits for CPUs 4-6 and 12-14
   to go quiet. Run nothing there meanwhile; use `CPUS=4-6,12-14 JOBS=6` for
   suites during a timing run.
4. Time the golden in the same session as the candidate, from a frozen build.
   Freeze a build before the integration build moves.

## CPU allocation

Units use CPUs 0-3 and 8-11. The integrator uses 4-6 and 12-14, or all fourteen when no
timing runs. Do not run more than three smoke runs at once.

## Hazards

- Never build, check out or rewrite a frozen build or its worktree.
- Only the integrator runs `mkbuild.sh`, merge checks and full suites.
- Pyc files hold stack bytecode with build-computed opcode numbers. A change of
  numbering needs a `PYC_MAGIC_NUMBER` bump; the merge check guards it.
- The merge check's gcc build misses clang-only attribute errors; keep the
  clang build in it.
- The smoke set misses text tests; `test_register_construct` and
  `test_register_speculation` belong in it.
- A build that fails to import `_testinternalcapi` makes the tests that need it
  skip instead of fail. The merge check imports it first.
- Instruction counts cannot see instruction-cache or branch-predictor effects.
  Check a timing regression with a padding relink before blaming code.
- `PYTHON_FOR_REGEN` in a copied build's Makefile must be
  `uv run --no-project python -B`; `mkbuild.sh` sets it.
- Do not run the host parser or generator suites under the debug interpreter.
- **Local-only golden tagging during the autonomous grind**: keep all commits,
  `pyjit/golden` fast-forwards (`git branch -f pyjit/golden HEAD`), and
  `pyjit-golden-*` tags strictly local. Do **not** run `pyjit/tools/promote.py`
  or `git push` until remote promotion is explicitly re-enabled.
- Commits go to this checkout from the integrator only; units leave edits in
  place. Never amend or rebase a pushed commit.
