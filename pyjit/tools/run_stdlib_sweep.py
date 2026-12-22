#!/usr/bin/env python3
"""Parallelized, cgroup-scoped stdlib test sweep driver for PyJIT.

Cuts full 3-mode (off / on / always) PYTHONMALLOC=debug stdlib sweep wall time
by combining three mechanisms without modifying upstream CPython test files:

1. Cgroup scoping: every python -m test invocation (discovery, sharded workers,
   and main sweep) runs inside pyjit/tools/run_scoped.sh so zero PPID=1 orphan
   processes can survive exit or timeout.
2. Dynamic straggler sharding: monolithic slow upstream modules (such as
   test_pdb, test_tarfile, test_json, test_audit, and Mode-3 180s+ stragglers)
   are discovered via --list-cases, partitioned into balanced case groups
   (respecting libregrtest's exact-vs-regex matchfile semantics), and executed
   concurrently across worker processes via --matchfile.
3. Priority scheduling: remaining non-sharded modules run under libregrtest's
   --prioritize=... ordered slowest-first so heavy modules start at t=0 and
   short modules fill the tail.
"""

from __future__ import annotations

import argparse
import atexit
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass, field
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
from typing import Iterable, Sequence

TOOLS_DIR = Path(__file__).resolve().parent
RUN_SCOPED_SH = TOOLS_DIR / "run_scoped.sh"

_ACTIVE_PROCS_LOCK = threading.Lock()
_ACTIVE_PROCS: set[subprocess.Popen[str]] = set()
_INTERRUPTED = threading.Event()


def _terminate_active_procs() -> None:
    """Terminate all active run_scoped.sh children so their cgroup traps reap descendants."""
    with _ACTIVE_PROCS_LOCK:
        procs = list(_ACTIVE_PROCS)
    for proc in procs:
        if proc.poll() is None:
            try:
                proc.terminate()
            except OSError:
                pass
    deadline = time.monotonic() + 3.0
    for proc in procs:
        rem = max(0.0, deadline - time.monotonic())
        if proc.poll() is None:
            try:
                proc.wait(timeout=rem)
            except subprocess.TimeoutExpired:
                try:
                    proc.kill()
                except OSError:
                    pass


def _handle_termination_signal(signum: int, _frame: object) -> None:
    _INTERRUPTED.set()
    _terminate_active_procs()
    raise SystemExit(128 + signum)


def _run_tracked(
    cmd: Sequence[str],
    *,
    env: dict[str, str],
) -> tuple[int, str, str]:
    """Run *cmd* via Popen while registering it for signal/atexit cleanup."""
    if _INTERRUPTED.is_set():
        return 130, "", "interrupted"
    proc = subprocess.Popen(
        list(cmd),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        stdin=subprocess.DEVNULL,
    )
    with _ACTIVE_PROCS_LOCK:
        _ACTIVE_PROCS.add(proc)
    try:
        stdout, stderr = proc.communicate()
        return proc.returncode, stdout or "", stderr or ""
    finally:
        with _ACTIVE_PROCS_LOCK:
            _ACTIVE_PROCS.discard(proc)

MODE_ENVS: dict[str, dict[str, str | None]] = {
    "off": {"PYTHON_JIT": "off", "PYTHON_TRACE": "off"},
    "on": {"PYTHON_JIT": "on", "PYTHON_TRACE": "on"},
    "always": {"PYTHON_JIT": "always", "PYTHON_TRACE": None},
}

DEFAULT_TEST_TIMEOUT: dict[str, int] = {
    "off": 180,
    "on": 180,
    "always": 240,
}

# Known non-JIT baseline failures under PYTHONMALLOC=debug / local host env.
KNOWN_NON_JIT_BASELINES: dict[str, str] = {
    "test.test_gdb.test_pretty_print": "GDB pretty-printer baseline",
    "test_embed": "Known baseline under PYTHONMALLOC=debug",
    "test_tools": "Includes test_tools.test_check_value_api baseline",
    "test_tools.test_check_value_api": "check_value_api baseline",
    "test.test_tools.test_check_value_api": "check_value_api baseline",
}

# Core monolithic upstream stragglers sharded in all modes when present.
CORE_SHARD_MODULES: dict[str, int] = {
    "test_pdb": 8,
    "test_tarfile": 6,
    "test_json": 6,
    "test_audit": 4,
}

# Additional monolithic / high-timeout stragglers sharded in `always` mode
# (measured hitting the 180s worker timeout in full PYTHON_JIT=always sweeps).
ALWAYS_EXTRA_SHARD_MODULES: dict[str, int] = {
    "test_compileall": 4,
    "test_profiling": 4,
    "test_external_inspection": 4,
    "test_trace_backend": 4,
    "test.test_concurrent_futures.test_process_pool": 4,
    "test.test_concurrent_futures.test_wait": 4,
    "test.test_concurrent_futures.test_deadlock": 4,
    "test.test_concurrent_futures.test_shutdown": 4,
    "test.test_multiprocessing_spawn.test_processes": 4,
    "test.test_multiprocessing_spawn.test_misc": 4,
    "test.test_multiprocessing_spawn.test_manager": 4,
    "test.test_multiprocessing_forkserver.test_processes": 4,
    "test.test_multiprocessing_forkserver.test_misc": 4,
    "test.test_multiprocessing_forkserver.test_manager": 4,
    "test.test_multiprocessing_fork.test_misc": 4,
}

# Slowest non-sharded modules ordered descending (from Iter 46 sweep audit)
# so libregrtest --prioritize starts them at t=0.
DEFAULT_PRIORITIZE_TESTS: tuple[str, ...] = (
    "test_external_inspection",
    "test.test_concurrent_futures.test_as_completed",
    "test_support",
    "test_lazy_import",
    "test_sys",
    "test.test_concurrent_futures.test_init",
    "test_traceback",
    "test_remote_pdb",
    "test_subprocess",
    "test_rop_generator",
    "test_cext",
    "test.test_pydoc.test_pydoc",
    "test_register_construct",
    "test_cmd_line",
    "test_trace_record",
    "test_regrtest",
    "test_unittest",
    "test.test_multiprocessing_spawn.test_threads",
    "test.test_multiprocessing_forkserver.test_preload",
    "test_trace_calls",
    "test_importlib",
    "test_rop_bind",
    "test.test_multiprocessing_forkserver.test_threads",
    "test_sqlite3",
    "test.test_multiprocessing_fork.test_processes",
    "test_trace_contracts",
    "test_trace_inline",
    "test_logging",
    "test_imaplib",
    "test_warnings",
    "test_argparse",
    "test.test_asyncio.test_events",
    "test_rop_getattr",
    "test_jit",
    "test_tools",
    "test_zipfile",
    "test.test_asyncio.test_tasks",
    "test_repl",
    "test_trace_compile",
    "test_trace_opt",
    "test.test_os.test_os",
    "test_signal",
    "test_socket",
    "test_method_jit",
    "test_register_verify",
)

# PyJIT-owned test name matcher (explicitly excludes upstream test_iter / test_itertools).
PYJIT_TEST_RE = re.compile(
    r"^(?:test\.)?test_(?:"
    r"method_jit(?:_|\b|\.)|"
    r"trace_|"
    r"iter\d|"
    r"arch_|"
    r"pyvalue_|"
    r"ir(?:_|\b|\.)|"
    r"jit(?:\b|\.)|"
    r"rop_|"
    r"register_|"
    r"shapes\b"
    r")"
)

# Critical stdlib subset included alongside all PyJIT tests in --profile fast.
FAST_PROFILE_STDLIB_TESTS: tuple[str, ...] = (
    "test_ast",
    "test_builtins",
    "test_collections",
    "test_dataclasses",
    "test_dict",
    "test_exceptions",
    "test_generators",
    "test_import",
    "test_inspect",
    "test_json",
    "test_list",
    "test_pdb",
    "test_set",
    "test_sys",
    "test_traceback",
    "test_typing",
    "test_weakref",
)

_DURATION_PART_RE = re.compile(
    r"(?:(?P<h>\d+)\s+hour(?:s)?)?"
    r"\s*(?:(?P<m>\d+)\s+min(?:s)?)?"
    r"\s*(?:(?P<s>\d+(?:\.\d+)?)\s+sec(?:s)?)?"
)
_COMPLETION_RE = re.compile(
    r"^\d+:\d+:\d+\s+load avg:.*?\[\s*\d+/\d+(?:/\d+)?\]\s+(\S+)\s+"
    r"(passed|failed|skipped|worker non-zero exit code|timed out|crashed|"
    r"env changed|resource denied)(.*)$"
)
_PAREN_DUR_RE = re.compile(
    r"\(((?:\d+\s+hour\s*)?(?:\d+\s+min\s*)?(?:[\d.]+\s+sec)?(?:\d+\s+min)?)\)"
)
_RUNNING_ITEM_RE = re.compile(
    r"([a-zA-Z0-9_.]+)\s+\(((?:\d+\s+min\s*)?(?:[\d.]+\s+sec)?(?:\d+\s+min)?)\)"
)


@dataclass
class TestRecord:
    name: str
    status: str
    duration_s: float = 0.0
    timed_out: bool = False
    detail: str = ""
    sharded: bool = False
    shards: list[dict[str, object]] = field(default_factory=list)

    def to_dict(self) -> dict[str, object]:
        out: dict[str, object] = {
            "name": self.name,
            "status": self.status,
            "duration_s": round(self.duration_s, 3),
            "timed_out": self.timed_out,
        }
        if self.detail:
            out["detail"] = self.detail
        if self.sharded:
            out["sharded"] = True
            out["shards"] = self.shards
        return out


@dataclass
class ShardTask:
    module: str
    shard_index: int
    shard_count: int
    cases: list[str]
    matchfile: Path


@dataclass
class ShardResult:
    module: str
    shard_index: int
    shard_count: int
    case_count: int
    status: str
    returncode: int
    duration_s: float
    start_ts: float
    end_ts: float
    timed_out: bool
    output_tail: str = ""


def parse_duration_text(text: str) -> float:
    """Parse regrtest duration strings like '2 min 6 sec' or '45.3 sec'."""
    s = text.strip()
    if not s:
        return 0.0
    total = 0.0
    m = re.search(r"(\d+)\s+hour", s)
    if m:
        total += int(m.group(1)) * 3600.0
    m = re.search(r"(\d+)\s+min", s)
    if m:
        total += int(m.group(1)) * 60.0
    m = re.search(r"([\d.]+)\s+sec", s)
    if m:
        total += float(m.group(1))
    return total


def is_pyjit_test(name: str) -> bool:
    """Return True if *name* is a PyJIT-owned test module or package submodule."""
    return bool(PYJIT_TEST_RE.match(name))


def is_known_baseline(test_name: str, malloc_debug: bool) -> str | None:
    """Return baseline reason if *test_name* is a known non-JIT baseline failure."""
    if test_name == "test_embed" and not malloc_debug:
        return None
    if test_name in KNOWN_NON_JIT_BASELINES:
        return KNOWN_NON_JIT_BASELINES[test_name]
    for prefix, reason in KNOWN_NON_JIT_BASELINES.items():
        if test_name.startswith(prefix + "."):
            return reason
    return None


def build_mode_env(
    mode: str,
    malloc_debug: bool,
    base_env: dict[str, str] | None = None,
    extra_env: dict[str, str] | None = None,
) -> dict[str, str]:
    """Build subprocess environment for a sweep mode."""
    if mode not in MODE_ENVS:
        raise ValueError(f"Unknown mode {mode!r}; expected one of {sorted(MODE_ENVS)}")
    env = dict(os.environ if base_env is None else base_env)
    for key, val in MODE_ENVS[mode].items():
        if val is None:
            env.pop(key, None)
        else:
            env[key] = val
    if malloc_debug:
        env["PYTHONMALLOC"] = "debug"
    else:
        env.pop("PYTHONMALLOC", None)
    if extra_env:
        env.update(extra_env)
    return env


def scoped_command(
    scope_timeout_s: int,
    cmd: Sequence[str],
    run_scoped_path: Path = RUN_SCOPED_SH,
) -> list[str]:
    """Wrap *cmd* in pyjit/tools/run_scoped.sh with a hard timeout."""
    if scope_timeout_s <= 0:
        raise ValueError(f"scope_timeout_s must be positive, got {scope_timeout_s}")
    return [str(run_scoped_path), str(int(scope_timeout_s)), *cmd]


def partition_cases_into_shards(
    cases: Sequence[str],
    num_shards: int,
) -> list[list[str]]:
    """Partition --list-cases output into balanced, non-overlapping shards.

    Rules preserving libregrtest filter.py semantics:
    1. Deduplicate case IDs while preserving first-seen order.
    2. Bare (non-dotted) identifiers such as doctest 'json' trigger libregrtest's
       segment-regex fallback (matching any test_id whose dot-split contains the
       token). We group every bare identifier together with all cases whose dot
       components include that identifier so it lives in exactly one shard with
       zero cross-shard duplication.
    3. Dotted test IDs are grouped by test class prefix ('pkg.mod.Class').
    4. Any oversized class group (e.g. AuditTest or PdbTestCase) is striped
       round-robin into smaller balanced chunks so even single-class test files
       parallelize evenly across shards.
    5. Groups are bin-packed (largest-first) into at most *num_shards* shards.
    """
    if num_shards <= 0:
        raise ValueError(f"num_shards must be positive, got {num_shards}")

    seen: set[str] = set()
    unique_cases: list[str] = []
    for raw in cases:
        case = raw.strip()
        if not case or case in seen:
            continue
        seen.add(case)
        unique_cases.append(case)

    if not unique_cases:
        return []
    if num_shards == 1 or len(unique_cases) <= 1:
        return [unique_cases]

    effective_shards = min(num_shards, len(unique_cases))

    # Step 1: Isolate bare (non-dotted) doctest IDs together with any IDs that
    # contain them as a dot-separated segment, preventing regex-fallback overlap.
    bare_tokens = [c for c in unique_cases if "." not in c]
    bare_set = set(bare_tokens)
    bare_groups: dict[str, list[str]] = {b: [] for b in bare_tokens}
    dotted_cases: list[str] = []

    for case in unique_cases:
        if case in bare_set:
            bare_groups[case].append(case)
            continue
        parts = case.split(".")
        matched_bare = next((p for p in parts if p in bare_set), None)
        if matched_bare is not None:
            bare_groups[matched_bare].append(case)
        else:
            dotted_cases.append(case)

    # Step 2: Group remaining dotted cases by class prefix, then stripe EVERY
    # class round-robin across shards. Striping every class prevents slow
    # subprocess-heavy classes (e.g. tarfile.CommandLineTest, json.TestTool,
    # pdb.PdbTestCase, trace_backend.ModeTests) from piling into a single shard.
    class_groups: dict[str, list[str]] = {}
    for case in dotted_cases:
        parts = case.split(".")
        key = ".".join(parts[:-1]) if len(parts) >= 3 else case
        class_groups.setdefault(key, []).append(case)

    buckets: list[list[str]] = [[] for _ in range(effective_shards)]

    # Place indivisible bare doctest groups first into the smallest shards.
    for grp in sorted((g for g in bare_groups.values() if g), key=len, reverse=True):
        smallest = min(buckets, key=len)
        smallest.extend(grp)

    # Stripe each class group across shards starting from the current smallest
    # shard so both total counts and per-class slow tests stay balanced.
    for cls_key in sorted(class_groups):
        grp = class_groups[cls_key]
        start_idx = min(range(effective_shards), key=lambda i: len(buckets[i]))
        for offset, case in enumerate(grp):
            buckets[(start_idx + offset) % effective_shards].append(case)

    return [b for b in buckets if b]


def resolve_shard_plan(
    mode: str,
    selected_tests: Sequence[str],
    shard_modules_arg: str | None,
    shard_count_override: int | None,
    no_shard: bool,
    jobs: int,
) -> dict[str, int]:
    """Return {module_name: num_shards} for tests present in *selected_tests*."""
    if no_shard or jobs <= 1:
        return {}

    selected_set = set(selected_tests)
    if shard_modules_arg is None:
        base: dict[str, int] = dict(CORE_SHARD_MODULES)
        if mode == "always":
            base.update(ALWAYS_EXTRA_SHARD_MODULES)
    else:
        raw_items = [x.strip() for x in shard_modules_arg.split(",") if x.strip()]
        if raw_items and all(x.startswith(("+", "-")) for x in raw_items):
            base = dict(CORE_SHARD_MODULES)
            if mode == "always":
                base.update(ALWAYS_EXTRA_SHARD_MODULES)
            for item in raw_items:
                mod = item[1:].strip()
                if item.startswith("+"):
                    base[mod] = shard_count_override or min(jobs, 4)
                else:
                    base.pop(mod, None)
        else:
            base = {}
            for item in raw_items:
                if ":" in item:
                    mod, cnt_s = item.split(":", 1)
                    base[mod.strip()] = int(cnt_s.strip())
                else:
                    base[item] = shard_count_override or min(jobs, 4)

    plan: dict[str, int] = {}
    for mod, default_n in base.items():
        if mod in selected_set:
            n = shard_count_override if shard_count_override is not None else default_n
            n = max(1, min(n, jobs))
            if n > 1:
                plan[mod] = n
    return plan


def select_tests_for_profile(
    all_tests: Sequence[str],
    profile: str,
    explicit_tests: Sequence[str] | None = None,
) -> list[str]:
    """Select the list of tests to execute for *profile* or *explicit_tests*."""
    if explicit_tests:
        return list(dict.fromkeys(explicit_tests))
    if profile == "full":
        return list(dict.fromkeys(all_tests))
    if profile == "fast":
        all_set = set(all_tests)
        selected = [t for t in all_tests if is_pyjit_test(t)]
        for std_t in FAST_PROFILE_STDLIB_TESTS:
            if std_t in all_set and std_t not in selected:
                selected.append(std_t)
        return selected
    raise ValueError(f"Unknown profile {profile!r}; expected 'full' or 'fast'")


def compute_prioritized_list(
    remaining_tests: Sequence[str],
    extra_prioritize: Sequence[str] = (),
) -> list[str]:
    """Order slowest known modules present in *remaining_tests* for --prioritize."""
    rem_set = set(remaining_tests)
    ordered: list[str] = []
    seen: set[str] = set()
    for name in (*extra_prioritize, *DEFAULT_PRIORITIZE_TESTS):
        if name in rem_set and name not in seen:
            ordered.append(name)
            seen.add(name)
    return ordered


def parse_regrtest_output(output: str) -> dict[str, TestRecord]:
    """Parse libregrtest stdout/stderr into per-test TestRecord objects."""
    records: dict[str, TestRecord] = {}
    lines = output.splitlines()

    for idx, line in enumerate(lines):
        s = line.strip()
        if "-- running (" in s:
            after = s.split("-- running (", 1)[1]
            for nm, dur_s in _RUNNING_ITEM_RE.findall(after):
                d = parse_duration_text(dur_s)
                rec = records.setdefault(nm, TestRecord(name=nm, status="running"))
                if d > rec.duration_s:
                    rec.duration_s = d

        m = _COMPLETION_RE.match(s)
        if not m:
            continue
        name, raw_status, rest = m.group(1), m.group(2), m.group(3)
        main_part = rest.split("-- running", 1)[0].strip()
        durs = [parse_duration_text(x) for x in _PAREN_DUR_RE.findall(main_part) if x.strip()]
        dur = max(durs) if durs else 0.0

        rec = records.setdefault(name, TestRecord(name=name, status=raw_status))
        if dur > rec.duration_s:
            rec.duration_s = dur

        timed_out = raw_status == "timed out"
        if raw_status == "worker non-zero exit code":
            ctx = "\n".join(lines[max(0, idx - 25): idx + 2])
            if "Timeout (" in ctx or "timed out" in ctx.lower():
                timed_out = True

        if timed_out:
            rec.status = "timed_out"
            rec.timed_out = True
        elif raw_status == "worker non-zero exit code":
            rec.status = "crashed"
        elif raw_status == "resource denied":
            rec.status = "resource_denied"
        elif raw_status == "env changed":
            rec.status = "env_changed"
        else:
            rec.status = raw_status

        if main_part:
            rec.detail = main_part

    return records


def check_orphan_processes(
    python_path: Path,
    ps_output: str | None = None,
) -> list[dict[str, object]]:
    """Return any PPID=1 orphan processes matching *python_path* or regrtest workers."""
    if ps_output is None:
        proc = subprocess.run(
            ["ps", "-eo", "pid=,ppid=,args="],
            capture_output=True,
            text=True,
            check=False,
            stdin=subprocess.DEVNULL,
            timeout=15,
        )
        ps_output = proc.stdout

    resolved = str(python_path.resolve())
    raw_str = str(python_path)
    markers = (
        resolved,
        raw_str,
        "test.regrtest",
        "multiprocessing.resource_tracker",
        "multiprocessing.forkserver",
    )
    orphans: list[dict[str, object]] = []
    for line in ps_output.splitlines():
        parts = line.strip().split(None, 2)
        if len(parts) < 3:
            continue
        try:
            pid = int(parts[0])
            ppid = int(parts[1])
        except ValueError:
            continue
        if ppid != 1:
            continue
        cmd = parts[2]
        if any(m and m in cmd for m in markers):
            orphans.append({"pid": pid, "ppid": ppid, "cmd": cmd})
    return orphans


def discover_all_tests(
    python_path: Path,
    run_scoped_path: Path = RUN_SCOPED_SH,
    scope_timeout_s: int = 60,
) -> list[str]:
    """Run python -m test --list-tests under run_scoped.sh (with JIT=off for speed)."""
    env = build_mode_env("off", malloc_debug=False)
    cmd = scoped_command(
        scope_timeout_s,
        [str(python_path), "-m", "test", "--list-tests"],
        run_scoped_path=run_scoped_path,
    )
    proc = subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        stdin=subprocess.DEVNULL,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"--list-tests failed (rc={proc.returncode}): {proc.stderr.strip()}"
        )
    tests = [
        line.strip()
        for line in proc.stdout.splitlines()
        if line.strip() and not line.startswith("==")
    ]
    return tests


def discover_module_cases(
    python_path: Path,
    module: str,
    run_scoped_path: Path = RUN_SCOPED_SH,
    scope_timeout_s: int = 60,
    env: dict[str, str] | None = None,
) -> list[str]:
    """Run python -m test --list-cases <module> under run_scoped.sh."""
    list_env = build_mode_env("off", malloc_debug=False) if env is None else env
    cmd = scoped_command(
        scope_timeout_s,
        [str(python_path), "-m", "test", "--list-cases", module],
        run_scoped_path=run_scoped_path,
    )
    proc = subprocess.run(
        cmd,
        env=list_env,
        capture_output=True,
        text=True,
        stdin=subprocess.DEVNULL,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"--list-cases {module} failed (rc={proc.returncode}): {proc.stderr.strip()}"
        )
    cases = [
        line.strip()
        for line in proc.stdout.splitlines()
        if line.strip() and not line.startswith("==")
    ]
    return cases


def _run_single_shard(
    task: ShardTask,
    python_path: Path,
    env: dict[str, str],
    test_timeout_s: int,
    shard_scope_timeout_s: int,
    run_scoped_path: Path,
    extra_regrtest_args: Sequence[str],
) -> ShardResult:
    cmd = scoped_command(
        shard_scope_timeout_s,
        [
            str(python_path),
            "-m",
            "test",
            "-j1",
            f"--timeout={test_timeout_s}",
            "--matchfile",
            str(task.matchfile),
            *extra_regrtest_args,
            task.module,
        ],
        run_scoped_path=run_scoped_path,
    )
    t0 = time.monotonic()
    returncode, stdout, stderr = _run_tracked(cmd, env=env)
    t1 = time.monotonic()
    combined = stdout + "\n" + stderr
    timed_out = returncode == 124 or "Timeout (" in combined or "timed out" in combined.lower()

    if returncode == 0:
        status = "passed"
    elif timed_out:
        status = "timed_out"
    else:
        parsed = parse_regrtest_output(combined)
        rec = parsed.get(task.module)
        status = rec.status if rec is not None else "failed"

    tail_lines = [l for l in combined.splitlines() if l.strip()][-12:]
    return ShardResult(
        module=task.module,
        shard_index=task.shard_index,
        shard_count=task.shard_count,
        case_count=len(task.cases),
        status=status,
        returncode=returncode,
        duration_s=t1 - t0,
        start_ts=t0,
        end_ts=t1,
        timed_out=timed_out,
        output_tail="\n".join(tail_lines),
    )


def aggregate_shard_results(
    module: str,
    shard_results: Sequence[ShardResult],
) -> TestRecord:
    """Aggregate shard results for one module into a single TestRecord."""
    ordered = sorted(shard_results, key=lambda r: r.shard_index)
    wall_s = (
        max(r.end_ts for r in ordered) - min(r.start_ts for r in ordered)
        if ordered
        else 0.0
    )
    cpu_sum_s = sum(r.duration_s for r in ordered)
    any_timeout = any(r.timed_out or r.status == "timed_out" for r in ordered)
    any_failed = any(r.status not in ("passed", "skipped", "resource_denied") for r in ordered)

    if any_timeout:
        status = "timed_out"
    elif any_failed:
        status = "failed"
    elif all(r.status == "skipped" for r in ordered):
        status = "skipped"
    else:
        status = "passed"

    shard_dicts: list[dict[str, object]] = [
        {
            "shard": r.shard_index,
            "cases": r.case_count,
            "status": r.status,
            "returncode": r.returncode,
            "duration_s": round(r.duration_s, 3),
            "timed_out": r.timed_out,
        }
        for r in ordered
    ]
    return TestRecord(
        name=module,
        status=status,
        duration_s=wall_s,
        timed_out=any_timeout,
        detail=(
            f"{len(ordered)} shards; wall={wall_s:.1f}s, "
            f"sum={cpu_sum_s:.1f}s, speedup={cpu_sum_s / wall_s:.2f}x"
            if wall_s > 0
            else f"{len(ordered)} shards"
        ),
        sharded=True,
        shards=shard_dicts,
    )


def summarize_mode_records(
    mode: str,
    records: dict[str, TestRecord],
    wall_s: float,
    sharded_phase_s: float,
    main_phase_s: float,
    malloc_debug: bool,
    orphans: list[dict[str, object]],
    sharded_modules: Sequence[str],
    prioritized_modules: Sequence[str],
) -> dict[str, object]:
    """Build machine-readable summary dict for one sweep mode."""
    counts = {
        "total": len(records),
        "passed": 0,
        "failed": 0,
        "skipped": 0,
        "timed_out": 0,
        "resource_denied": 0,
        "other": 0,
    }
    known_baseline_failures: list[dict[str, str]] = []
    unexpected_failures: list[str] = []
    timed_out_tests: list[str] = []

    for name, rec in sorted(records.items()):
        st = rec.status
        if st == "passed":
            counts["passed"] += 1
        elif st == "skipped":
            counts["skipped"] += 1
        elif st == "resource_denied":
            counts["resource_denied"] += 1
        elif st == "timed_out" or rec.timed_out:
            counts["timed_out"] += 1
            timed_out_tests.append(name)
            unexpected_failures.append(name)
        elif st in ("failed", "crashed", "env_changed"):
            counts["failed"] += 1
            reason = is_known_baseline(name, malloc_debug=malloc_debug)
            if reason is not None:
                known_baseline_failures.append({"test": name, "reason": reason})
            else:
                unexpected_failures.append(name)
        else:
            counts["other"] += 1

    slowest = sorted(records.values(), key=lambda r: r.duration_s, reverse=True)[:30]
    return {
        "mode": mode,
        "env": {k: v for k, v in MODE_ENVS[mode].items() if v is not None},
        "malloc_debug": malloc_debug,
        "wall_seconds": round(wall_s, 3),
        "sharded_phase_seconds": round(sharded_phase_s, 3),
        "main_phase_seconds": round(main_phase_s, 3),
        "counts": counts,
        "sharded_modules": list(sharded_modules),
        "prioritized_count": len(prioritized_modules),
        "known_baseline_failures": known_baseline_failures,
        "unexpected_failures": unexpected_failures,
        "timed_out_tests": timed_out_tests,
        "orphans": orphans,
        "slowest_tests": [r.to_dict() for r in slowest],
        "tests": {k: v.to_dict() for k, v in sorted(records.items())},
    }


def run_mode_sweep(
    *,
    mode: str,
    python_path: Path,
    selected_tests: Sequence[str],
    jobs: int,
    malloc_debug: bool,
    shard_plan: dict[str, int],
    test_timeout_s: int,
    scope_timeout_s: int,
    extra_regrtest_args: Sequence[str],
    run_scoped_path: Path = RUN_SCOPED_SH,
    log_dir: Path | None = None,
    dry_run: bool = False,
) -> dict[str, object]:
    """Execute one sweep mode (sharded stragglers + prioritized remaining suite)."""
    env = build_mode_env(mode, malloc_debug=malloc_debug)
    sharded_set = set(shard_plan)
    remaining_tests = [t for t in selected_tests if t not in sharded_set]
    prioritized = compute_prioritized_list(remaining_tests)

    print(
        f"\n=== Mode '{mode}' (PYTHON_JIT={env.get('PYTHON_JIT')}, "
        f"PYTHON_TRACE={env.get('PYTHON_TRACE', '<default>')}, "
        f"PYTHONMALLOC={env.get('PYTHONMALLOC', '<default>')}, jobs={jobs}) ===",
        flush=True,
    )
    print(
        f"  Selected: {len(selected_tests)} modules "
        f"({len(shard_plan)} sharded, {len(remaining_tests)} standard, "
        f"{len(prioritized)} prioritized)",
        flush=True,
    )
    if shard_plan:
        shard_desc = ", ".join(f"{m}x{n}" for m, n in sorted(shard_plan.items()))
        print(f"  Shard plan: {shard_desc}", flush=True)

    if dry_run:
        return {
            "mode": mode,
            "dry_run": True,
            "selected_count": len(selected_tests),
            "shard_plan": dict(shard_plan),
            "remaining_count": len(remaining_tests),
            "prioritized": prioritized,
        }

    records: dict[str, TestRecord] = {}
    mode_t0 = time.monotonic()
    sharded_phase_s = 0.0
    main_phase_s = 0.0

    with tempfile.TemporaryDirectory(prefix=f"pyjit_sweep_{mode}_") as tmp_s:
        tmp_dir = Path(tmp_s)

        # Phase A: Sharded stragglers across `jobs` concurrent workers.
        if shard_plan:
            shard_t0 = time.monotonic()
            tasks: list[ShardTask] = []
            fallback_unsharded: list[str] = []

            for mod, n_shards in sorted(shard_plan.items()):
                try:
                    cases = discover_module_cases(
                        python_path,
                        mod,
                        run_scoped_path=run_scoped_path,
                    )
                except RuntimeError as exc:
                    print(f"  [warn] {exc}; falling back to unsharded {mod}", flush=True)
                    fallback_unsharded.append(mod)
                    continue

                shards = partition_cases_into_shards(cases, n_shards)
                if len(shards) <= 1:
                    fallback_unsharded.append(mod)
                    continue
                for idx, shard_cases in enumerate(shards):
                    mf = tmp_dir / f"match_{mod.replace('.', '_')}_{idx}.txt"
                    mf.write_text("\n".join(shard_cases) + "\n", encoding="utf-8")
                    tasks.append(
                        ShardTask(
                            module=mod,
                            shard_index=idx,
                            shard_count=len(shards),
                            cases=shard_cases,
                            matchfile=mf,
                        )
                    )

            for mod in fallback_unsharded:
                remaining_tests.append(mod)
                shard_plan = {k: v for k, v in shard_plan.items() if k != mod}

            if tasks:
                # Schedule heaviest sharded modules first (interleaving by shard
                # index) so slow modules like test_pdb/test_trace_backend start at t=0.
                mod_rank = {
                    m: idx for idx, m in enumerate((
                        "test_pdb",
                        "test_trace_backend",
                        "test_tarfile",
                        "test_json",
                        "test_audit",
                        "test_compileall",
                        "test_profiling",
                        "test_external_inspection",
                    ))
                }
                tasks.sort(key=lambda t: (mod_rank.get(t.module, 999), t.shard_index))
                print(
                    f"  [Phase A] Running {len(tasks)} shards across {jobs} workers...",
                    flush=True,
                )
                shard_scope_timeout = max(test_timeout_s + 90, 300)
                results_by_mod: dict[str, list[ShardResult]] = {}
                with ThreadPoolExecutor(max_workers=jobs) as pool:
                    fut_map = {
                        pool.submit(
                            _run_single_shard,
                            task,
                            python_path,
                            env,
                            test_timeout_s,
                            shard_scope_timeout,
                            run_scoped_path,
                            extra_regrtest_args,
                        ): task
                        for task in tasks
                    }
                    for fut in as_completed(fut_map):
                        res = fut.result()
                        results_by_mod.setdefault(res.module, []).append(res)
                        print(
                            f"    [shard {res.shard_index + 1}/{res.shard_count}] "
                            f"{res.module} ({res.case_count} cases): "
                            f"{res.status} ({res.duration_s:.1f}s)",
                            flush=True,
                        )
                        if res.status not in ("passed", "skipped", "resource_denied") and res.output_tail:
                            for line in res.output_tail.splitlines()[-5:]:
                                print(f"      | {line}", flush=True)

                for mod, res_list in sorted(results_by_mod.items()):
                    rec = aggregate_shard_results(mod, res_list)
                    records[mod] = rec
                    print(f"  => {mod}: {rec.status} ({rec.detail})", flush=True)

            sharded_phase_s = time.monotonic() - shard_t0

        # Phase B: Remaining tests via libregrtest -j <jobs> --prioritize=...
        # Pass remaining_tests as positional arguments rather than `-f <file>`:
        # libregrtest's `--fromfile` parser regex-extracts top-level test_* names
        # from dotted submodules (e.g. `test.test_asyncio.test_tasks` -> `test_asyncio`),
        # which silently duplicates full packages 10-35x!
        if remaining_tests:
            main_t0 = time.monotonic()
            prioritized = compute_prioritized_list(remaining_tests)

            regrtest_cmd = [
                str(python_path),
                "-m",
                "test",
                f"-j{jobs}",
                f"--timeout={test_timeout_s}",
            ]
            if prioritized:
                regrtest_cmd.append("--prioritize=" + ",".join(prioritized))
            regrtest_cmd.extend(extra_regrtest_args)
            regrtest_cmd.extend(remaining_tests)

            cmd = scoped_command(
                scope_timeout_s,
                regrtest_cmd,
                run_scoped_path=run_scoped_path,
            )
            print(
                f"  [Phase B] Running {len(remaining_tests)} tests "
                f"(-j{jobs}, {len(prioritized)} prioritized, scope_timeout={scope_timeout_s}s)...",
                flush=True,
            )
            returncode, stdout, stderr = _run_tracked(cmd, env=env)
            combined = stdout + "\n" + stderr
            if log_dir is not None:
                log_dir.mkdir(parents=True, exist_ok=True)
                (log_dir / f"sweep_{mode}_main.log").write_text(combined, encoding="utf-8")

            parsed = parse_regrtest_output(combined)
            records.update(parsed)
            main_phase_s = time.monotonic() - main_t0
            print(
                f"  [Phase B] Done in {main_phase_s:.1f}s "
                f"(rc={returncode}, parsed={len(parsed)} tests)",
                flush=True,
            )

    mode_wall_s = time.monotonic() - mode_t0
    orphans = check_orphan_processes(python_path)
    summary = summarize_mode_records(
        mode=mode,
        records=records,
        wall_s=mode_wall_s,
        sharded_phase_s=sharded_phase_s,
        main_phase_s=main_phase_s,
        malloc_debug=malloc_debug,
        orphans=orphans,
        sharded_modules=sorted(shard_plan),
        prioritized_modules=prioritized,
    )

    c = summary["counts"]
    print(
        f"=== Mode '{mode}' Summary: wall={mode_wall_s:.1f}s | "
        f"pass={c['passed']} fail={c['failed']} timeout={c['timed_out']} "
        f"skip={c['skipped']} | known_baselines={len(summary['known_baseline_failures'])} "
        f"unexpected={len(summary['unexpected_failures'])} orphans={len(orphans)} ===",
        flush=True,
    )
    if summary["unexpected_failures"]:
        print(f"  Unexpected failures: {', '.join(summary['unexpected_failures'])}", flush=True)
    if summary["known_baseline_failures"]:
        kb = ", ".join(x["test"] for x in summary["known_baseline_failures"])
        print(f"  Known baselines: {kb}", flush=True)
    if orphans:
        print(f"  [WARN] Orphan PPID=1 processes detected: {orphans}", flush=True)

    return summary


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Parallelized, cgroup-scoped stdlib test sweep driver for PyJIT."
    )
    parser.add_argument(
        "--python",
        required=True,
        type=Path,
        help="Path to the target CPython/PyJIT executable.",
    )
    parser.add_argument(
        "--modes",
        default="off,on,always",
        help="Comma-separated modes to run from {off,on,always} (default: off,on,always).",
    )
    parser.add_argument(
        "--jobs",
        "-j",
        type=int,
        default=8,
        help="Maximum concurrent worker processes (default: 8).",
    )
    parser.add_argument(
        "--profile",
        choices=("full", "fast"),
        default="full",
        help="Test profile: 'full' (entire stdlib) or 'fast' (all PyJIT tests + critical stdlib).",
    )
    parser.add_argument(
        "--tests",
        nargs="+",
        default=None,
        help="Optional explicit test module list (overrides --profile discovery).",
    )
    parser.add_argument(
        "--malloc-debug",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="Run with PYTHONMALLOC=debug (default: enabled).",
    )
    parser.add_argument(
        "--shard-modules",
        default=None,
        help=(
            "Comma-separated modules to shard (optionally mod:N), or +mod/-mod "
            "deltas from defaults."
        ),
    )
    parser.add_argument(
        "--shards",
        type=int,
        default=None,
        help="Override shard count per sharded module.",
    )
    parser.add_argument(
        "--no-shard",
        action="store_true",
        help="Disable dynamic sharding (useful for A/B timing comparisons).",
    )
    parser.add_argument(
        "--timeout",
        type=int,
        default=None,
        help="Per-test regrtest --timeout in seconds (default: 180 off/on, 240 always).",
    )
    parser.add_argument(
        "--scope-timeout",
        type=int,
        default=2400,
        help="Hard run_scoped.sh timeout for the main regrtest phase in seconds (default: 2400).",
    )
    parser.add_argument(
        "--json-out",
        type=Path,
        default=None,
        help="Write machine-readable sweep report JSON to this path.",
    )
    parser.add_argument(
        "--log-dir",
        type=Path,
        default=None,
        help="Optional directory to save full Phase B regrtest logs.",
    )
    parser.add_argument(
        "--strict-baselines",
        action="store_true",
        help="Treat known non-JIT baseline failures as non-zero exit failures.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Print planned shard/prioritize configuration without executing tests.",
    )
    parser.add_argument(
        "--regrtest-arg",
        action="append",
        default=[],
        help="Extra argument forwarded to python -m test (may be repeated).",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    atexit.register(_terminate_active_procs)
    if threading.current_thread() is threading.main_thread():
        signal.signal(signal.SIGTERM, _handle_termination_signal)
        signal.signal(signal.SIGINT, _handle_termination_signal)

    parser = build_arg_parser()
    args = parser.parse_args(argv)

    python_path = args.python.resolve()
    if not python_path.exists():
        print(f"error: python executable not found: {python_path}", file=sys.stderr)
        return 2
    if not RUN_SCOPED_SH.exists():
        print(f"error: run_scoped.sh not found: {RUN_SCOPED_SH}", file=sys.stderr)
        return 2

    modes = [m.strip() for m in args.modes.split(",") if m.strip()]
    for m in modes:
        if m not in MODE_ENVS:
            print(f"error: unsupported mode {m!r}; expected off, on, or always", file=sys.stderr)
            return 2

    if args.tests:
        selected_tests = select_tests_for_profile([], args.profile, explicit_tests=args.tests)
    else:
        all_tests = discover_all_tests(python_path)
        selected_tests = select_tests_for_profile(all_tests, args.profile)

    overall_t0 = time.monotonic()
    mode_results: dict[str, dict[str, object]] = {}
    has_failure = False

    for mode in modes:
        shard_plan = resolve_shard_plan(
            mode=mode,
            selected_tests=selected_tests,
            shard_modules_arg=args.shard_modules,
            shard_count_override=args.shards,
            no_shard=args.no_shard,
            jobs=args.jobs,
        )
        test_timeout = args.timeout if args.timeout is not None else DEFAULT_TEST_TIMEOUT[mode]
        res = run_mode_sweep(
            mode=mode,
            python_path=python_path,
            selected_tests=selected_tests,
            jobs=args.jobs,
            malloc_debug=args.malloc_debug,
            shard_plan=shard_plan,
            test_timeout_s=test_timeout,
            scope_timeout_s=args.scope_timeout,
            extra_regrtest_args=args.regrtest_arg,
            log_dir=args.log_dir,
            dry_run=args.dry_run,
        )
        mode_results[mode] = res
        if not args.dry_run:
            if res["unexpected_failures"] or res["orphans"]:
                has_failure = True
            if args.strict_baselines and res["known_baseline_failures"]:
                has_failure = True

    report = {
        "schema_version": 1,
        "timestamp_utc": datetime.now(timezone.utc).isoformat(),
        "python": str(python_path),
        "profile": args.profile,
        "jobs": args.jobs,
        "malloc_debug": args.malloc_debug,
        "total_wall_seconds": round(time.monotonic() - overall_t0, 3),
        "modes": mode_results,
    }

    if args.json_out is not None:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"\nWrote JSON summary to {args.json_out}", flush=True)

    return 1 if has_failure else 0


if __name__ == "__main__":
    raise SystemExit(main())
