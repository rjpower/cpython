#!/usr/bin/env python3
"""PyJIT wrapper around iris-forge and local regrtest runs.

Defaults for distributed forge runs:
  - --workers 32
  - --repo-root /home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95
  - --configure-flag=--with-shapes --configure-flag=--with-mimalloc
  - --no-live-logs
  - Omits the 4 known container-broken tests on full regrtest suites by
    discovering Lib/test locally and passing the filtered test list (avoiding
    both the `-x` batch-inversion hazard and `--ignore` exit-code-4 failures).

Examples:
    # Full suite on forge (32 workers, clang, omitting container-broken tests):
    python3 pyjit/tools/forge.py --build-type clang

    # Full 4-config matrix on forge (release,asserts,clang,clang-asserts):
    python3 pyjit/tools/forge.py --matrix all

    # Targeted test on forge (explicit tests are NEVER auto-excluded):
    python3 pyjit/tools/forge.py --build-type clang test_trace_c_calls

    # Re-run failed tests from the latest forge run:
    python3 pyjit/tools/forge.py --build-type clang --rerun-failed

    # Run the 4 container-excluded tests locally in ~35s:
    python3 pyjit/tools/forge.py --local-build release --only-container-excluded

    # Utility subcommands pass through to iris-forge:
    python3 pyjit/tools/forge.py status
    python3 pyjit/tools/forge.py results --logs
"""

from __future__ import annotations

import argparse
import ast
import os
import shlex
import shutil
import subprocess
import sys
from collections.abc import Sequence
from pathlib import Path

DEFAULT_BUILD_BASE = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build"
)
DEFAULT_REPO_ROOT = DEFAULT_BUILD_BASE / "worktrees" / "tj95"
DEFAULT_WORKERS = 32
DEFAULT_CONFIGURE_FLAGS: tuple[str, ...] = ("--with-shapes", "--with-mimalloc")

# Tests that fail due to container kernel/network/Debian toolchain differences
# on Marin Iris forge pods, but pass cleanly on the local host builds:
#   - test_socket: container loopback SO_SNDBUF absorbs sendall before SIGALRM,
#     ephemeral port reuse EADDRINUSE, occasional accept timeout.
#   - test_c_stack_unwind: Debian glibc lacks frame pointers past entry (GCC),
#     and Debian container clang clobbers rbp in preserve_none handlers (Clang).
#   - test.test_multiprocessing_forkserver.test_misc: TestIgnoreEINTR.test_ignore
#     races with larger container pipe buffer (child finishes send_bytes & exits
#     before parent's SIGUSR1 -> ProcessLookupError).
#   - test_httplib: occasional container loopback/socket flake.
CONTAINER_EXCLUDED_TESTS: tuple[str, ...] = (
    "test_socket",
    "test_c_stack_unwind",
    "test.test_multiprocessing_forkserver.test_misc",
    "test_httplib",
)

MATRIX_PRESETS: dict[str, str] = {
    "all": "release,asserts,clang,clang-asserts",
    "gcc": "release,asserts",
    "clang": "clang,clang-asserts",
    "fast": "release,clang",
}

LOCAL_BUILD_ALIASES: dict[str, Path] = {
    "release": DEFAULT_BUILD_BASE / "tj95-release",
    "assert": DEFAULT_BUILD_BASE / "tj95-assert",
    "asserts": DEFAULT_BUILD_BASE / "tj95-assert",
    "clang": DEFAULT_BUILD_BASE / "tj95-clang",
    "debug": DEFAULT_BUILD_BASE / "tj95-debug",
}

PASSTHROUGH_SUBCOMMANDS: frozenset[str] = frozenset({
    "status",
    "results",
    "artifacts",
    "build-log",
    "url",
    "up",
    "down",
    "build",
    "exec",
    "bench",
    "profile",
    "build-image",
})

# Fallback copy of CPython's Lib/test/libregrtest/findtests.py SPLITTESTDIRS.
_FALLBACK_SPLITTESTDIRS: frozenset[str] = frozenset({
    "test_asyncio",
    "test_concurrent_futures",
    "test_doctests",
    "test_free_threading",
    "test_future_stmt",
    "test_gdb",
    "test_inspect",
    "test_io",
    "test_multiprocessing_fork",
    "test_multiprocessing_forkserver",
    "test_multiprocessing_spawn",
    "test_os",
    "test_pydoc",
})

_DASH_VALUE_FLAGS: frozenset[str] = frozenset({
    "--configure-flag",
    "--python-arg",
    "--test-arg",
})


def _normalize_argv_dash_values(argv: Sequence[str]) -> list[str]:
    """Allow passing dash-prefixed values (e.g. `--configure-flag --with-shapes`) without `=`."""
    out: list[str] = []
    i = 0
    n = len(argv)
    while i < n:
        tok = argv[i]
        if tok == "--":
            out.extend(argv[i:])
            break
        if (
            tok in _DASH_VALUE_FLAGS
            and i + 1 < n
            and argv[i + 1].startswith("-")
            and argv[i + 1] != "--"
        ):
            out.append(f"{tok}={argv[i + 1]}")
            i += 2
            continue
        out.append(tok)
        i += 1
    return out


def _load_split_test_dirs(repo_root: Path) -> set[str]:
    """Read SPLITTESTDIRS from Lib/test/libregrtest/findtests.py via AST."""
    findtests_py = repo_root / "Lib" / "test" / "libregrtest" / "findtests.py"
    if not findtests_py.is_file():
        return set(_FALLBACK_SPLITTESTDIRS)
    try:
        tree = ast.parse(findtests_py.read_text(encoding="utf-8"))
        for node in tree.body:
            if (
                isinstance(node, ast.AnnAssign)
                and isinstance(node.target, ast.Name)
                and node.target.id == "SPLITTESTDIRS"
                and node.value is not None
            ):
                val = ast.literal_eval(node.value)
                return {str(x) for x in val}
            if isinstance(node, ast.Assign):
                for target in node.targets:
                    if isinstance(target, ast.Name) and target.id == "SPLITTESTDIRS":
                        val = ast.literal_eval(node.value)
                        return {str(x) for x in val}
    except Exception:
        pass
    return set(_FALLBACK_SPLITTESTDIRS)


def discover_regrtest_modules(repo_root: Path) -> list[str]:
    """Replicate CPython's `python -m test --list-tests` without invoking a built python."""
    test_root = repo_root / "Lib" / "test"
    if not test_root.is_dir():
        raise FileNotFoundError(f"Lib/test not found under {repo_root}")
    split_dirs = _load_split_test_dirs(repo_root)

    def _walk(testdir: Path, base_mod: str = "") -> list[str]:
        found: list[str] = []
        for entry in os.listdir(testdir):
            mod, ext = os.path.splitext(entry)
            if not mod.startswith("test_"):
                continue
            fullname = f"{base_mod}.{mod}" if base_mod else mod
            if fullname in split_dirs:
                subdir = testdir / mod
                if subdir.is_dir():
                    pkg_name = f"test.{mod}" if not base_mod else fullname
                    found.extend(_walk(subdir, base_mod=pkg_name))
            elif ext in (".py", ""):
                found.append(fullname)
        return sorted(found)

    return _walk(test_root)


def expand_matrix(raw: str) -> str:
    """Expand preset names (all, gcc, clang, fast) and deduplicate build types."""
    items: list[str] = []
    for part in raw.split(","):
        tok = part.strip()
        if not tok:
            continue
        expanded = MATRIX_PRESETS.get(tok, tok)
        for bt in expanded.split(","):
            bt = bt.strip()
            if bt and bt not in items:
                items.append(bt)
    return ",".join(items)


def resolve_local_python(spec: str) -> Path:
    """Resolve --local-build <release|assert|clang|debug|path> to a python executable."""
    candidate = LOCAL_BUILD_ALIASES.get(spec, Path(spec).expanduser())
    if candidate.is_dir():
        for name in ("python", "python.exe", "python3"):
            p = candidate / name
            if p.is_file():
                return p.resolve()
        raise FileNotFoundError(f"no python binary found in build directory: {candidate}")
    if candidate.is_file():
        return candidate.resolve()
    raise FileNotFoundError(f"local build path does not exist: {candidate}")


def parse_env_entries(entries: Sequence[str]) -> dict[str, str]:
    out: dict[str, str] = {}
    for raw in entries:
        if "=" not in raw:
            raise ValueError(f"expected KEY=VALUE for --env, got {raw!r}")
        k, v = raw.split("=", 1)
        k = k.strip()
        if not k:
            raise ValueError(f"empty key in --env {raw!r}")
        out[k] = v
    return out


def format_cmd(cmd: Sequence[str]) -> str:
    return " ".join(shlex.quote(tok) for tok in cmd)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "PyJIT wrapper for iris-forge (32 workers, --with-shapes/--with-mimalloc, "
            "omitting container-broken tests on full suites) and local regrtest runs."
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Matrix presets:\n"
            "  all   -> release,asserts,clang,clang-asserts\n"
            "  gcc   -> release,asserts\n"
            "  clang -> clang,clang-asserts\n"
            "  fast  -> release,clang\n\n"
            "Local build shorthands (--local-build):\n"
            "  release, assert (or asserts), clang, debug, or <path>\n\n"
            "Container-excluded tests (omitted on full forge suites):\n"
            + "\n".join(f"  - {t}" for t in CONTAINER_EXCLUDED_TESTS)
        ),
    )

    # Top-level / shared options
    parser.add_argument(
        "--repo-root",
        default=str(DEFAULT_REPO_ROOT),
        help=f"CPython git worktree root (default: {DEFAULT_REPO_ROOT}).",
    )
    parser.add_argument(
        "--workers",
        type=int,
        default=DEFAULT_WORKERS,
        help=f"Forge worker replicas (default: {DEFAULT_WORKERS}).",
    )
    parser.add_argument(
        "--worker-cpu",
        type=int,
        default=None,
        help="Forward --worker-cpu to iris-forge.",
    )
    parser.add_argument(
        "--worker-memory",
        default=None,
        help="Forward --worker-memory to iris-forge.",
    )
    parser.add_argument(
        "--worker-disk",
        default=None,
        help="Forward --worker-disk to iris-forge.",
    )
    parser.add_argument(
        "--worker-pool",
        default=None,
        help="Forward --worker-pool to iris-forge.",
    )
    parser.add_argument(
        "--worker-priority",
        choices=("scavenger", "batch", "interactive"),
        default=None,
        help="Forward --worker-priority to iris-forge.",
    )
    parser.add_argument(
        "--forge-local",
        action="store_true",
        help="Forward --local to iris-forge (in-process coordinator + local worker).",
    )

    # Build / run selection
    parser.add_argument(
        "--build-type",
        default=None,
        help="Single iris-forge --build-type (e.g. release, asserts, clang, clang-asserts).",
    )
    parser.add_argument(
        "--matrix",
        default=None,
        help="Build matrix preset (all, gcc, clang, fast) or comma-separated build types.",
    )
    parser.add_argument(
        "--cc",
        default=None,
        help="Forward --cc to iris-forge run.",
    )
    parser.add_argument(
        "--configure-flag",
        action="append",
        default=[],
        help=(
            "Extra configure flag (repeatable; combined with defaults "
            f"{' '.join(DEFAULT_CONFIGURE_FLAGS)} unless --no-default-configure-flags)."
        ),
    )
    parser.add_argument(
        "--no-default-configure-flags",
        action="store_true",
        help="Do not add default --with-shapes / --with-mimalloc configure flags.",
    )
    parser.add_argument(
        "--prebuilt-dir",
        default=None,
        help="Forward --prebuilt-dir to iris-forge run.",
    )
    parser.add_argument(
        "--runner",
        choices=("regrtest", "pytest", "exec", "bench", "profile"),
        default="regrtest",
        help="iris-forge runner (default: regrtest).",
    )
    parser.add_argument(
        "--env",
        action="append",
        default=[],
        metavar="KEY=VALUE",
        help="Environment variable passed to child python processes (repeatable).",
    )
    parser.add_argument(
        "--python-arg",
        action="append",
        default=[],
        metavar="ARG",
        help="Interpreter flag passed to child python (repeatable).",
    )
    parser.add_argument(
        "--test-arg",
        action="append",
        default=[],
        metavar="ARG",
        help="Extra regrtest/runner argument (repeatable; do not pass -x on forge).",
    )
    parser.add_argument(
        "--test-timeout",
        type=int,
        default=None,
        help="Per-item timeout in seconds.",
    )
    parser.add_argument(
        "--rerun-failed",
        nargs="?",
        const="latest",
        default=None,
        help="Re-run only failed tests from a previous forge run ID (or latest).",
    )
    parser.add_argument(
        "--no-rerun",
        action="store_true",
        help="Forward --no-rerun to iris-forge run.",
    )
    parser.add_argument(
        "--live-logs",
        action="store_true",
        help="Stream failure log tails inline (overrides default --no-live-logs).",
    )
    parser.add_argument(
        "--no-live-logs",
        action="store_true",
        help="Explicitly disable live logs (already the default).",
    )
    parser.add_argument(
        "--out-dir",
        default=None,
        help="Forward --out-dir to iris-forge run.",
    )
    parser.add_argument(
        "--junit-xml",
        default=None,
        help="Forward --junit-xml to iris-forge run.",
    )
    parser.add_argument(
        "--shards",
        type=int,
        default=None,
        help="Forward --shards to iris-forge run.",
    )
    parser.add_argument(
        "--batch-target-seconds",
        type=float,
        default=None,
        help="Forward --batch-target-seconds to iris-forge run.",
    )
    parser.add_argument(
        "--unfrozen",
        action="store_true",
        help="Forward --unfrozen to iris-forge run.",
    )
    parser.add_argument(
        "--baseline",
        default=None,
        help="Forward --baseline to iris-forge run.",
    )
    parser.add_argument(
        "--profile-tool",
        default=None,
        help="Forward --profile-tool to iris-forge run.",
    )
    parser.add_argument(
        "--bench-iterations",
        type=int,
        default=None,
        help="Forward --bench-iterations to iris-forge run.",
    )

    # Test selection / exclusion
    parser.add_argument(
        "--include-container-tests",
        action="store_true",
        help="Do not omit the 4 known container-broken tests on full forge suites.",
    )
    parser.add_argument(
        "--only-container-excluded",
        action="store_true",
        help="Run only the 4 container-excluded tests (ideal with --local-build).",
    )
    parser.add_argument(
        "--exclude",
        action="append",
        default=[],
        metavar="TEST",
        help="Additional test module to omit on full suites (repeatable).",
    )

    # Local build runner mode
    parser.add_argument(
        "--local-build",
        default=None,
        metavar="BUILD",
        help=(
            "Run tests directly on a local build instead of iris-forge "
            "(release, assert, clang, debug, or build dir / python binary path)."
        ),
    )
    parser.add_argument(
        "-j",
        "--jobs",
        type=int,
        default=None,
        help="Worker processes for --local-build mode (default: min(len(tests), 4) or 8).",
    )

    # Diagnostics
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Print the resolved command and test selection without executing.",
    )
    parser.add_argument(
        "--print-tests",
        action="store_true",
        help="With --dry-run, print every discovered test name instead of a compact summary.",
    )
    return parser


def _run_passthrough(argv: list[str]) -> int:
    subcmd = argv[0]
    rest = list(argv[1:])
    dry_run = False
    if "--dry-run" in rest:
        dry_run = True
        rest = [tok for tok in rest if tok != "--dry-run"]

    cmd = ["iris-forge", "--workers", str(DEFAULT_WORKERS), "--repo-root", str(DEFAULT_REPO_ROOT), subcmd, *rest]
    if dry_run:
        print(f"[dry-run] {format_cmd(cmd)}")
        return 0
    if not shutil.which("iris-forge"):
        print("error: 'iris-forge' not found on PATH", file=sys.stderr)
        return 127
    return subprocess.run(cmd).returncode


def _run_local(args: argparse.Namespace, tests: list[str], extra_args: list[str]) -> int:
    if args.matrix or args.build_type:
        print("warning: --build-type/--matrix are ignored with --local-build", file=sys.stderr)
    try:
        py_bin = resolve_local_python(args.local_build)
    except FileNotFoundError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    try:
        extra_env = parse_env_entries(args.env)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    if args.only_container_excluded:
        if tests:
            print("error: do not pass explicit test names together with --only-container-excluded", file=sys.stderr)
            return 2
        tests = list(CONTAINER_EXCLUDED_TESTS)

    repo_root = Path(args.repo_root).expanduser().resolve()
    excluded = list(dict.fromkeys(args.exclude))
    using_filtered_full = False
    total_discovered = 0

    if not tests and excluded:
        discovered = discover_regrtest_modules(repo_root)
        total_discovered = len(discovered)
        disc_set = set(discovered)
        unknown = [t for t in excluded if t not in disc_set]
        if unknown:
            print(f"warning: --exclude test(s) not found in Lib/test: {', '.join(unknown)}", file=sys.stderr)
        excl_set = set(excluded)
        tests = [t for t in discovered if t not in excl_set]
        using_filtered_full = True
    elif tests and excluded:
        excl_set = set(excluded)
        tests = [t for t in tests if t not in excl_set]

    if args.jobs is not None:
        jobs = max(1, args.jobs)
    elif tests and not using_filtered_full:
        jobs = max(1, min(len(tests), 4))
    else:
        jobs = 8

    py_args: list[str] = []
    for raw in args.python_arg:
        py_args.extend(shlex.split(raw))

    cmd: list[str] = [str(py_bin), *py_args, "-m", "test", f"-j{jobs}"]
    if args.test_timeout is not None:
        cmd.append(f"--timeout={args.test_timeout}")
    cmd.extend(args.test_arg)
    cmd.extend(extra_args)
    cmd.extend(tests)

    if args.dry_run:
        print("Mode    : local-build")
        print(f"Python  : {py_bin}")
        print(f"Jobs    : {jobs}")
        if extra_env:
            print(f"Env     : {', '.join(f'{k}={v}' for k, v in extra_env.items())}")
        if using_filtered_full:
            print(f"Tests   : {len(tests)}/{total_discovered} discovered (excluded {len(excluded)}: {', '.join(excluded)})")
            if args.print_tests:
                print(f"[dry-run] {format_cmd(cmd)}")
            else:
                prefix = cmd[: len(cmd) - len(tests)]
                print(f"[dry-run] {format_cmd(prefix)} <{len(tests)} discovered tests>")
        else:
            print(f"Tests   : {', '.join(tests) if tests else 'all (full local suite)'}")
            print(f"[dry-run] {format_cmd(cmd)}")
        return 0

    child_env = os.environ.copy()
    child_env.update(extra_env)
    return subprocess.run(cmd, env=child_env).returncode


def main(argv: list[str]) -> int:
    if argv and argv[0] in PASSTHROUGH_SUBCOMMANDS:
        return _run_passthrough(argv)

    parser = build_parser()
    normalized = _normalize_argv_dash_values(argv)
    args, unknown = parser.parse_known_args(normalized)

    # Split remaining unknown tokens into extra flags vs positional test names.
    extra_flags: list[str] = []
    tests: list[str] = []
    passthrough_all = False
    for tok in unknown:
        if tok == "--" and not passthrough_all:
            passthrough_all = True
            continue
        if passthrough_all:
            extra_flags.append(tok)
        elif tok.startswith("-"):
            extra_flags.append(tok)
        else:
            tests.append(tok)

    if args.local_build:
        return _run_local(args, tests, extra_flags)

    if args.build_type and args.matrix:
        parser.error("use either --build-type or --matrix, not both")

    for ta in args.test_arg:
        if ta in ("-x", "--exclude"):
            parser.error(
                "never pass --test-arg -x/--exclude to iris-forge (it inverts every worker batch); "
                "use --exclude <test> instead"
            )

    if args.only_container_excluded:
        if tests:
            parser.error("do not pass explicit test names together with --only-container-excluded")
        if args.rerun_failed:
            parser.error("do not combine --only-container-excluded with --rerun-failed")
        tests = list(CONTAINER_EXCLUDED_TESTS)

    repo_root = Path(args.repo_root).expanduser().resolve()
    if not (repo_root / "Include" / "Python.h").is_file():
        print(
            f"error: {repo_root} does not look like a CPython checkout (missing Include/Python.h)",
            file=sys.stderr,
        )
        return 2

    # Validate --env early so typos fail fast even in --dry-run.
    try:
        parse_env_entries(args.env)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    # Build configure flags (defaults + user flags, deduplicated in order).
    cfg_flags: list[str] = []
    if not args.no_default_configure_flags:
        cfg_flags.extend(DEFAULT_CONFIGURE_FLAGS)
    for flag in args.configure_flag:
        if flag not in cfg_flags:
            cfg_flags.append(flag)

    # Determine full-suite container exclusions.
    auto_discovered = False
    total_discovered = 0
    excluded_list: list[str] = []
    if (
        args.runner == "regrtest"
        and not tests
        and not args.rerun_failed
        and not args.only_container_excluded
    ):
        if not args.include_container_tests:
            excluded_list.extend(CONTAINER_EXCLUDED_TESTS)
        for ex in args.exclude:
            if ex not in excluded_list:
                excluded_list.append(ex)
        if excluded_list:
            discovered = discover_regrtest_modules(repo_root)
            total_discovered = len(discovered)
            disc_set = set(discovered)
            unknown_excl = [t for t in excluded_list if t not in disc_set]
            if unknown_excl:
                print(
                    f"warning: excluded test(s) not found in Lib/test: {', '.join(unknown_excl)}",
                    file=sys.stderr,
                )
            excl_set = set(excluded_list)
            tests = [t for t in discovered if t not in excl_set]
            auto_discovered = True
    elif tests and args.exclude:
        excl_set = set(args.exclude)
        tests = [t for t in tests if t not in excl_set]

    # Assemble iris-forge CLI command (top-level flags BEFORE `run`).
    cmd: list[str] = ["iris-forge", "--workers", str(args.workers), "--repo-root", str(repo_root)]
    if args.worker_cpu is not None:
        cmd.extend(["--worker-cpu", str(args.worker_cpu)])
    if args.worker_memory is not None:
        cmd.extend(["--worker-memory", args.worker_memory])
    if args.worker_disk is not None:
        cmd.extend(["--worker-disk", args.worker_disk])
    if args.worker_pool is not None:
        cmd.extend(["--worker-pool", args.worker_pool])
    if args.worker_priority is not None:
        cmd.extend(["--worker-priority", args.worker_priority])
    if args.forge_local:
        cmd.append("--local")

    cmd.append("run")

    if args.runner != "regrtest":
        cmd.extend(["--runner", args.runner])

    matrix_val = expand_matrix(args.matrix) if args.matrix else None
    if matrix_val:
        cmd.extend(["--matrix", matrix_val])
    elif args.build_type:
        cmd.extend(["--build-type", args.build_type])

    if args.cc:
        cmd.extend(["--cc", args.cc])
    if args.prebuilt_dir:
        cmd.extend(["--prebuilt-dir", str(Path(args.prebuilt_dir).expanduser().resolve())])
    else:
        for flag in cfg_flags:
            cmd.append(f"--configure-flag={flag}")

    for env_entry in args.env:
        cmd.extend(["--env", env_entry])
    for py_arg in args.python_arg:
        cmd.append(f"--python-arg={py_arg}")
    for test_arg in args.test_arg:
        cmd.append(f"--test-arg={test_arg}")
    if args.test_timeout is not None:
        cmd.extend(["--test-timeout", str(args.test_timeout)])
    if args.rerun_failed is not None:
        if args.rerun_failed == "latest":
            cmd.append("--rerun-failed")
        else:
            cmd.extend(["--rerun-failed", args.rerun_failed])
    if args.no_rerun:
        cmd.append("--no-rerun")
    if not args.live_logs:
        cmd.append("--no-live-logs")
    if args.out_dir:
        cmd.extend(["--out-dir", args.out_dir])
    if args.junit_xml:
        cmd.extend(["--junit-xml", args.junit_xml])
    if args.shards is not None:
        cmd.extend(["--shards", str(args.shards)])
    if args.batch_target_seconds is not None:
        cmd.extend(["--batch-target-seconds", str(args.batch_target_seconds)])
    if args.unfrozen:
        cmd.append("--unfrozen")
    if args.baseline:
        cmd.extend(["--baseline", args.baseline])
    if args.profile_tool:
        cmd.extend(["--profile-tool", args.profile_tool])
    if args.bench_iterations is not None:
        cmd.extend(["--bench-iterations", str(args.bench_iterations)])

    cmd.extend(extra_flags)
    prefix_len = len(cmd)
    cmd.extend(tests)

    if args.dry_run:
        print("Mode    : iris-forge")
        print(f"Repo    : {repo_root}")
        print(f"Workers : {args.workers}")
        if matrix_val:
            print(f"Matrix  : {matrix_val}")
        else:
            print(f"Build   : {args.build_type or 'release (iris-forge default)'}")
        if not args.prebuilt_dir:
            print(f"Config  : {' '.join(cfg_flags) if cfg_flags else '(none)'}")
        else:
            print(f"Prebuilt: {args.prebuilt_dir}")
        if args.env:
            print(f"Env     : {', '.join(args.env)}")
        if auto_discovered:
            print(
                f"Tests   : {len(tests)}/{total_discovered} discovered "
                f"(omitting {len(excluded_list)}: {', '.join(excluded_list)})"
            )
            if args.print_tests:
                print(f"[dry-run] {format_cmd(cmd)}")
            else:
                print(
                    f"[dry-run] {format_cmd(cmd[:prefix_len])} "
                    f"<{len(tests)} discovered tests; --print-tests to expand>"
                )
        else:
            if args.rerun_failed is not None:
                desc = f"rerun-failed ({args.rerun_failed})"
            elif tests:
                desc = ", ".join(tests)
            else:
                desc = "all (remote discovery, including container tests)"
            print(f"Tests   : {desc}")
            print(f"[dry-run] {format_cmd(cmd)}")
        return 0

    if not shutil.which("iris-forge"):
        print("error: 'iris-forge' not found on PATH", file=sys.stderr)
        return 127

    if auto_discovered:
        print(
            f"[forge.py] Running {len(tests)}/{total_discovered} tests on forge "
            f"(workers={args.workers}, omitting {len(excluded_list)}: {', '.join(excluded_list)}). "
            "Verify excluded tests locally with: python3 pyjit/tools/forge.py --local-build release --only-container-excluded",
            file=sys.stderr,
        )

    return subprocess.run(cmd).returncode


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
