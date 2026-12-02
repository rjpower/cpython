# Process accounting for the box census

The stats build (`-X pystats`, `Py_STATS`) counts the boxes the runtime
makes. The census gate, `Tools/build/check_r27.py`, attributes every box to
the code it serves across all processes of a regrtest suite and the 29
kernels. A dump with no reliable process identity, an uncounted child, an
unresolved crash or an unreadable artifact can hide boxes, so each fails the
gate. A zero-box result from the processes that happened to dump does not
override missing-process evidence. The gate targets the Linux, GIL-enabled
stats build.

## Identity files

`Python/pystats.c` writes into the stats directory (`-X pystats_dir`):

| File | Written by | Meaning |
| --- | --- | --- |
| `<stem>.run` | a counting interval's start | `pid`, `ppid`, tag and the byte-escaped argv from `/proc/self/cmdline` |
| `<stem>.tmp`, `<stem>.txt` | the dump | the counts, published by rename |
| `<stem>.done` | the rename of `.run` after the dump is published | the finished process's identity |
| `<stem>.zero` | the rename of `.run` for a zero-stats interval | an explicit no-dump outcome |
| `<stem>.<serial>.child` | a parent after a successful child creation | a native receipt |
| `<tag>.spawn` | `Lib/test/libregrtest/worker.py` | one JSON line per launch: recorder pid, event, executable, argv, environment, prediction |

The stem is 40 hex digits and unique per interval; `sys._stats_dump()` then
more counting starts a new stem, and a forked child makes its own marker
(`_Py_StatsAfterFork`). The marker keeps the original argv; a later `exec`
does not rewrite it.

## Receipts and the reader

- **Launch events are intent, not receipts.** A launch can fail, and one
  `subprocess.Popen` can announce both `Popen` and `posix_spawn`. Shell
  command strings are opaque and never split into argv; relative executables
  are not resolved against the recorder's cwd.
- **Native receipts are the child-coverage evidence.**
  `_PyStats_ChildCreated` (`Python/pystats.c`) runs after the OS returns a
  successful child pid, in `os.fork`, `fork1`, `forkpty`, `posix_spawn[p]` and
  `_posixsubprocess.fork_exec`. It calls no Python, allocates no Python object
  and cannot change the call's result. It records the parent and child pids,
  the parent's stem, a serial, the source and the raw executable candidates,
  and publishes by atomic rename. A sticky error count appears in the parent's
  next dump.
- **The reader** (`check_r27.py`) folds each `.txt` once and requires exactly
  one matching `.done` with the same stem, pid and tag. It rejects an orphan
  `.done`, a malformed or missing identity, a `.run` or `.zero` beside a dump,
  a duplicate stem and an unreadable marker. A residual `.run` is an unfinished
  process. Every `.zero` needs a reviewed disposition. It pairs each receipt
  with a child marker by pid and ppid and fails on a duplicate receipt, a
  reused pid, an orphan child marker, an unknown source or a parent error
  count. An unmatched receipt starts unresolved and keeps the gate red until a
  source-backed disposition admits it; the admission manifest starts empty.
- **The benchmark runner** (`pyjit/bench/run.py`) gives each kernel process
  its own `-X pystats_dir`, requires one `.txt` and `.done` pair and no extra
  file, and checks the marker's pid, ppid, tag and argv against the launched
  command.

An `os.exec*` in the same pid is an image transition, not a child; the new
image's marker identifies the resulting process. A Python child started by an
external program bypasses the hooks, and its marker without a receipt fails
the gate until reviewed.

`check_r27.py --self-test` exercises the reader on synthetic receipts and markers.
