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

## Command & debugger hygiene

- Wrap every `gdb`, `python`, `make`, `docker`, `codex`, or `claude` command in
  `timeout -k 5 <seconds> ... </dev/null` (prevents infinite loops and PTY
  `SIGTTIN` stops when `timeout` puts children in a new process group), and set
  `NotificationTimeoutSeconds` on long-running commands.
- Wrap every `regrtest` / stdlib test sweep, fuzzer, or subprocess-spawning test
  command in `pyjit/tools/run_scoped.sh <seconds> ...` (runs inside a dedicated
  `systemd-run --user --scope` cgroup v2 unit and `SIGKILL`s the entire scope on
  exit or timeout so detached `setsid()` / `multiprocessing` / `remote_pdb`
  grandchildren can never leak as `PPID=1` orphans).
- Never invoke `gdb` without `-batch` and a short timeout (e.g. `timeout -k 5 30`).
  Never split `while ... end` across separate `-ex` flags in `gdb -batch`
  (it loops forever); use `PYTHON_JIT_DUMP`, single-shot `-ex` commands, or a
  script file with `-x`.
