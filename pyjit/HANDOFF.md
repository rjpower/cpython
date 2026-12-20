# Operational Handoff & Quick Reference

Worktrees, build configs, runtime flags, verification commands, containerized ports, and hazards
for anyone picking up PyJIT now. Do not build CPython inside this docs checkout. Check
[STATUS.md](STATUS.md) for the current golden SHA/tag and [PROCESS.md](PROCESS.md) for landing rules.

## Paths

`BASE` = `/home/power/code/cpython/.worktrees/python-boil-the-ocean/build`
`E59` = `BASE/pyjit-link-wave1/register-semantics59`
`T` = `E59/tj95`

| What | Path |
| --- | --- |
| Docs, benchmarks, ports, tools (this repo) | `/home/power/code/cpython/.worktrees/python-jit` (branch `weaver/python-jit`, `pyjit/`) |
| Runtime integration tree | `BASE/worktrees/tj95` (branch `pyjit/tj95`, local `pyjit/golden`) |
| Main upstream checkout | `/home/power/code/cpython` |
| Active build directories | `BASE/tj95-{assert,release,clang,bolt,manylinux}` and installed prefixes `BASE/tj95-{pgo,ports,manylinux}-prefix` |
| Frozen baselines (never rebuild) | `BASE/baseline-{default,ft,jit}`, `BASE/golden87-{release,assert,debug}` (`684a98eb30e`) |
| Library sysroot | `BASE/devlibs/root` — export `PKG_CONFIG_SYSROOT_DIR` for every `configure`/`make` |
| Ports workspaces & wheelhouse | `BASE/ports-{wheelhouse,wheelhouse-manylinux,cache,ccache,work*,logs,buildtools,devlibs,*-venv}` (all outside git) |
| JIT & RegCFG sources (in `tj95`) | `Python/jit/{core,ir,target,method,trace,backends/{x86_64,aarch64},generated}/`, `Python/regcfg/`, `Python/register_ops/` |

## Build Configurations

All 4 configurations must stay green before advancing the local golden:

| Config | Build Dir | Purpose |
| --- | --- | --- |
| `assert` | `BASE/tj95-assert` | GCC `-O3 -g --with-assertions`; runs `PYTHONMALLOC=debug`, IR verifiers, honesty scopes |
| `release` | `BASE/tj95-release` | GCC 15.2 `-O3` (`no_callee_saved_registers`); fast release baseline & merge gate |
| `clang` | `BASE/tj95-clang` | Clang 21 (`preserve_none`); catches Clang-only attribute/warning errors |
| `bolt` | `BASE/tj95-bolt` → `BASE/tj95-pgo-prefix` | Clang 21 + Full-LTO + PGO + BOLT (`-hugify`); headline performance, ASM capture & ports prefix |
| `manylinux` | `BASE/tj95-manylinux` → `BASE/tj95-manylinux-prefix` | AlmaLinux 9 Clang 22.1.8 Full-LTO + dual-mode PGO (`GLIBC <= 2.34`); portable tarball & 70-wheel release builder |

Typical incremental rebuild (from a build dir, e.g. `BASE/tj95-release`):

```bash
export PKG_CONFIG_SYSROOT_DIR=/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/devlibs/root
make -j$(nproc)
# Regenerate .rop tables when editing Python/register_ops/**/*.rop:
make regen-cases
```

## Runtime Flags

| Flag / Env | Values & Behavior |
| --- | --- |
| `PYTHON_JIT` / `-X jit=` | `off \| on \| always` (`on` default; `always` is test-only) |
| `PYTHON_TRACE` / `-X trace=` | `off \| on \| always \| exits \| deopt` (`on` default when JIT is on) |
| `PYTHON_JIT_CODE_BUDGET` / `PYTHON_TRACE_CODE_BUDGET` | Override hot code budgets (default 2 MiB each) |
| `PYTHON_JIT_PERF_MAP=1` / `-X jit_perf_map` | Emit `/tmp/perf-PID.map` for `perf record` (never use `-X perf`, which disables tracing) |
| `-X method_dump=summary\|cfg\|ir\|inline\|all` | Dump Method JIT compilation diagnostics |
| `-X trace_dump=summary\|passes` | Dump Trace JIT compilation diagnostics |

## Verification & Lint Commands

Run host Python as `UV_CACHE_DIR=/home/power/.cache/uv uv run --no-project python -B` (or `python3`
when no extra packages are needed).

```bash
# 1. Static lint (all 83 mechanical pj-* rules, ~5.5s)
python3 pyjit/tools/lint_static.py --strict

# 2. Makefile header dependency check (must exit 0)
python3 .../worktrees/tj95/Tools/build/check_header_deps.py .../build/tj95-release

# 3. Verify _testinternalcapi is built (prevents silent test skips)
.../build/tj95-assert/python -c "import _testinternalcapi"

# 4. Targeted PYTHONMALLOC=debug test sweep (cgroup-scoped via run_scoped.sh)
pyjit/tools/run_scoped.sh 300 env PYTHONMALLOC=debug .../build/tj95-assert/python -m test -j8 \
  test_register_construct test_register_speculation test_rop_eval test_rop_bind \
  test_jit test_trace_contracts test_machine_lowerings

# 5. Distributed full-suite qualification (32 workers via iris-forge)
python3 pyjit/tools/forge.py --matrix all
python3 pyjit/tools/forge.py --local-build release --only-container-excluded

# 6. Merge check script (release/assert/clang, smoke set, lower_all, PYC_MAGIC_NUMBER guard)
T/int/merge-check.sh LABEL [mods]
```

## Containerized Ports Commands

Full details and the 112-wheel inventory (plus 70 live `manylinux_2_34` R2 wheels at Iter 44 / `45b8fd13da6`) live in [ports/README.md](ports/README.md) and [release/LAUNCH_CHECKLIST.md](release/LAUNCH_CHECKLIST.md).

```bash
# Build minimal-privilege builder images (one-time)
docker build --build-arg BUILDER_UID=$(id -u) --build-arg BUILDER_GID=$(id -g) \
  -t pyjit-ports-base:latest -f pyjit/ports/docker/Dockerfile.base pyjit/ports/docker/
docker build --build-arg BUILDER_UID=$(id -u) --build-arg BUILDER_GID=$(id -g) \
  -t pyjit-ports-fortran:latest -f pyjit/ports/docker/Dockerfile.fortran pyjit/ports/docker/
docker build --build-arg BUILDER_UID=$(id -u) --build-arg BUILDER_GID=$(id -g) \
  -t pyjit-ports-bazel:latest -f pyjit/ports/docker/Dockerfile.bazel pyjit/ports/docker/

# List & build ports against tj95-pgo-prefix (auto-dispatches containers per port.toml)
python3 pyjit/ports/build_ports.py --list
python3 pyjit/ports/build_ports.py --python .../build/tj95-pgo-prefix/bin/python3 <pkg...>

# Serve filtering localhost PEP 503 index for uv pip install --only-binary :all:
python3 pyjit/ports/serve_pypi.py --port 8765
```

## Timing & CPU Allocation

1. Reserve CPUs 7 and 15: `pyjit/tools/timing/reserve-cpus.sh on` (`sudo`; `off` releases, `status`
   inspects; resets on reboot).
2. Wrap every timing driver in `pyjit/tools/timing/bench-run.sh` so children inherit `bench.slice`
   without stripping `PYTHON_TRACE`/`PYTHONPATH`.
3. `pyjit/tools/timing/measure.py` pins timed children to CPU 15 and waits for quiet neighbors
   (CPUs 4–6, 12–14). Keep concurrent test/build work on CPUs 0–3 and 8–11 during timing.
4. Run 16-app timing via `T/ho/run.py` / `T/ho/time-ho.sh` and 29-kernel / micro / memory runs via
   `pyjit/bench/run.py` ([bench/README.md](bench/README.md)).

## Operational Invariants & Hazards

- **Never modify frozen baselines** (`BASE/baseline-*`, `BASE/golden87-*`) or sealed evidence
  under `pyjit/results/`.
- **Local-only golden policy**: Advance `pyjit/golden` locally (`git branch -f pyjit/golden HEAD`)
  and tag locally (`pyjit-golden-DATE-NAME`); do **not** run `pyjit/tools/promote.py` or `git push`.
- **Keep Clang in every sweep**: GCC misses Clang-only attribute and linkage errors.
- **Check `_testinternalcapi` first**: Missing `_testinternalcapi` causes internal JIT/ROP tests to
  silently skip.
- **Opcode renumbering**: Requires a `PYC_MAGIC_NUMBER` bump (checked by `merge-check.sh`).
- **`PYTHON_FOR_REGEN`**: Copied Makefiles must use `uv run --no-project python -B`.
- **Check icache/branch effects**: Instruction counts miss L1i/branch-predictor swings; pair with
  `perf stat` (`cycles`, `L1-icache-load-misses`, `branch-misses`).
