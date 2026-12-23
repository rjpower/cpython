# AI agent guidance

CPython has a [policy on the use of AI tools](https://devguide.python.org/getting-started/ai-tools/).
All use of AI tools and agents when working on or interacting with CPython
must follow it.

> [!important]
> **Primary directive**: Read the policy before making or proposing any changes.

When acting on this repository, apply the policy's core principles:

- Consider whether the change is necessary.
- Make minimal, focused changes.
- Follow existing coding style and patterns.
- Write tests that exercise the change.
- Keep backwards compatibility with prior releases in mind.

## PyJIT rebuild coordination

Start with [pyjit/README.md](pyjit/README.md), [STATUS](pyjit/STATUS.md),
[GOAL](pyjit/GOAL.md), [HANDOFF](pyjit/HANDOFF.md) and [STYLE](pyjit/STYLE.md).
The [roadmap](pyjit/ROADMAP.md) lists the stages and [process](pyjit/PROCESS.md)
says how a change lands. Follow [pyjit/STYLE.md](pyjit/STYLE.md) for all
PyJIT-owned code. The canonical documentation is in this checkout, not
in copies in runtime worktrees.

This project rebuilds and ports extensions; hard backward source/binary
compatibility is not an admission gate and needs no further approval. Preserve
Python behavior and explicit ownership. Keep unrelated work and sealed evidence
unchanged. The coordinator owns integration, merged validation and status.

## Default execution on `iris-forge` (Iris cluster)

Prefer `iris-forge` (`~/code/cpython-forge`, 32 workers by default) over slow
local runs for heavy builds, sweeps, wheels, and distributed benchmarks:

- **3-mode stdlib sweeps** (especially slow `PYTHON_JIT=always` + `PYTHONMALLOC=debug`):
  run via `iris-forge run --prebuilt-dir <assert-dir> --env-matrix 'off:PYTHON_JIT=off,PYTHON_TRACE=off,PYTHONMALLOC=debug;on:PYTHON_JIT=on,PYTHON_TRACE=on,PYTHONMALLOC=debug;always:PYTHON_JIT=always,PYTHONMALLOC=debug' --shard-stragglers always` (plus quick local check of container-excluded tests). Use local `pyjit/tools/run_stdlib_sweep.py` only for small targeted suites or when Iris is unavailable.
- **Release cadence (fuzz BEFORE packaging):**
  On intermediate iterations, run 32-worker `iris-forge` 3-mode stdlib sweeps,
  fast paired `iris-forge bench` A/B screening, and 30-minute Opus/Astra
  differential fuzz hunts **first**. Defer full `manylinux_2_34` BOLT runtime
  tarballs, 71-wheel PyPI builds, R2 syncs, and site/blog rollouts until a
  final release is ready to ship.
- **`manylinux_2_34` BOLT runtime builds** (final releases only):
  `iris-forge --manylinux --repo-root <wt> build --build-type pyjit-bolt --package-runtime --max-glibc 2.34`
- **Portable `manylinux_2_34` PyPI wheels**:
  `iris-forge --manylinux --repo-root <wt> wheels --runtime-tarball <tarball> --ports-dir pyjit/ports --sandbox bwrap --auditwheel-plat manylinux_2_34_x86_64 --skip-existing` (use a dedicated `userns` forge name so non-`userns` workers don't steal `bwrap` leases; release idle workers when done).
- **Benchmarks & v4 ASM capture**:
  use `iris-forge bench --baseline ... --baseline-env ...` (pinned to a homogeneous `--worker-pool`) for fast parallel A/B screening and cluster-baselined sweeps, and `iris-forge exec --shards` for non-timing v4 ASM captures. Always compare upstream and PyJIT on the same hardware/pool.

## Command & debugger hygiene

- Wrap every `gdb`, `python`, `make`, `docker`, `codex`, or `claude` command in
  `timeout -k 5 <seconds> ... </dev/null` (prevents infinite loops and PTY
  `SIGTTIN` stops when `timeout` puts children in a new process group), and set
  `NotificationTimeoutSeconds` on long-running commands.
- Always arm a `schedule` watchdog timer (15–30 minutes) whenever waiting on
  subagents or long-running rounds so stalled tasks are caught promptly.
- Wrap every `regrtest` / stdlib test sweep, fuzzer, or subprocess-spawning test
  command in `pyjit/tools/run_scoped.sh <seconds> ...` (runs inside a dedicated
  `systemd-run --user --scope` cgroup v2 unit and `SIGKILL`s the entire scope on
  exit or timeout so detached `setsid()` / `multiprocessing` / `remote_pdb`
  grandchildren can never leak as `PPID=1` orphans).
- Never invoke `gdb` without `-batch` and a short timeout (e.g. `timeout -k 5 30`).
  Never split `while ... end` across separate `-ex` flags in `gdb -batch`
  (it loops forever); use `PYTHON_JIT_DUMP`, single-shot `-ex` commands, or a
  script file with `-x`.
