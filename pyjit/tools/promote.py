#!/usr/bin/env python3
"""Promote PyJIT to pyjit/golden or push a branch over HTTPS via gh credentials.

Usage:
    # Golden promotion (advances pyjit/golden, creates annotated tag, pushes all three):
    python3 pyjit/tools/promote.py <label> -m "<tag message>" [--dry-run] [...]

    # Push-only mode (pushes HEAD to refs/heads/<branch>, no golden/tag changes):
    python3 pyjit/tools/promote.py --push-only [--repo runtime|docs|<path>] [--branch <name>] [--dry-run]
    python3 pyjit/tools/promote.py --push --repo docs [--dry-run]
    python3 pyjit/tools/promote.py push --repo runtime [--dry-run]

Examples:
    python3 pyjit/tools/promote.py track0-emitter -m "Track 0: unified JitAsm & x64 backend"
    python3 pyjit/tools/promote.py --push-only --repo runtime
    python3 pyjit/tools/promote.py --push-only --repo docs
"""

from __future__ import annotations

import argparse
import datetime as dt
import re
import subprocess
import sys
from pathlib import Path

DEFAULT_RUNTIME_REPO = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95"
)
DEFAULT_DOCS_REPO = Path("/home/power/code/cpython/.worktrees/python-jit")
DEFAULT_REPO = DEFAULT_RUNTIME_REPO
DEFAULT_REMOTE_URL = "https://github.com/rjpower/cpython.git"
DEFAULT_BRANCH = "pyjit/tj95"
DEFAULT_DOCS_BRANCH = "weaver/python-jit"
DEFAULT_GOLDEN = "pyjit/golden"

REPO_ALIASES: dict[str, tuple[Path, str]] = {
    "runtime": (DEFAULT_RUNTIME_REPO, DEFAULT_BRANCH),
    "docs": (DEFAULT_DOCS_REPO, DEFAULT_DOCS_BRANCH),
}


def run_git(
    repo: Path,
    args: list[str],
    *,
    capture: bool = True,
    check: bool = True,
) -> subprocess.CompletedProcess[str]:
    cmd = ["git", "-C", str(repo), *args]
    return subprocess.run(
        cmd,
        check=check,
        text=True,
        capture_output=capture,
    )


def git_push(repo: Path, remote_url: str, refspec: str, dry_run: bool) -> None:
    cmd = [
        "-c",
        "credential.helper=!gh auth git-credential",
        "push",
        remote_url,
        refspec,
    ]
    if dry_run:
        print(f"[dry-run] git -C {repo} {' '.join(cmd)}")
        return
    run_git(repo, cmd, capture=False)


def resolve_repo(raw_repo: str | None) -> tuple[Path, str | None]:
    """Resolve --repo ('runtime', 'docs', or a filesystem path) -> (path, default_branch)."""
    if raw_repo is None:
        return DEFAULT_RUNTIME_REPO.resolve(), DEFAULT_BRANCH
    if raw_repo in REPO_ALIASES:
        path, default_branch = REPO_ALIASES[raw_repo]
        return path.resolve(), default_branch
    return Path(raw_repo).expanduser().resolve(), None


def detect_branch(repo: Path) -> str | None:
    proc = run_git(repo, ["symbolic-ref", "--short", "HEAD"], check=False)
    if proc.returncode != 0:
        return None
    branch = proc.stdout.strip()
    return branch or None


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Promote pyjit/tj95 HEAD to pyjit/golden (with tag) or push a branch over HTTPS "
            "using gh git-credential."
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Examples:\n"
            "  python3 pyjit/tools/promote.py track0-emitter -m 'Track 0 summary' --dry-run\n"
            "  python3 pyjit/tools/promote.py --push-only --repo runtime --dry-run\n"
            "  python3 pyjit/tools/promote.py --push-only --repo docs --dry-run\n"
            "  python3 pyjit/tools/promote.py push --repo docs --dry-run\n"
        ),
    )
    parser.add_argument(
        "label",
        nargs="?",
        default=None,
        help=(
            "Short lowercase tag suffix for golden promotion "
            "(e.g. 'track0-emitter' -> pyjit-golden-YYYYMMDD-track0-emitter), "
            "or 'push' as a shorthand for --push-only."
        ),
    )
    parser.add_argument(
        "-m",
        "--message",
        default=None,
        help="Annotated tag message summarizing verification and key metrics (required for golden promotion).",
    )
    parser.add_argument(
        "--push-only",
        "--push",
        dest="push_only",
        action="store_true",
        help="Push HEAD to refs/heads/<branch> over HTTPS without advancing pyjit/golden or creating a tag.",
    )
    parser.add_argument(
        "--repo",
        default=None,
        help=(
            "Target worktree: 'runtime' (tj95, default), 'docs' (python-jit), "
            f"or any directory path (default: {DEFAULT_RUNTIME_REPO})."
        ),
    )
    parser.add_argument(
        "--branch",
        default=None,
        help=(
            "Expected/target branch name. Defaults to 'pyjit/tj95' for runtime, "
            "'weaver/python-jit' for docs, or the checked-out branch for custom paths in --push-only mode."
        ),
    )
    parser.add_argument(
        "--golden",
        default=DEFAULT_GOLDEN,
        help=f"Golden branch name to advance (default: {DEFAULT_GOLDEN}).",
    )
    parser.add_argument(
        "--remote-url",
        default=DEFAULT_REMOTE_URL,
        help=f"HTTPS push remote URL (default: {DEFAULT_REMOTE_URL}).",
    )
    parser.add_argument(
        "--date",
        default=dt.date.today().strftime("%Y%m%d"),
        help="Date stamp YYYYMMDD for the tag (default: today).",
    )
    parser.add_argument(
        "--allow-non-ff",
        action="store_true",
        help="Allow advancing golden even if not a fast-forward from current golden.",
    )
    parser.add_argument(
        "--allow-dirty",
        action="store_true",
        help="Allow pushing/promoting even when the working tree has uncommitted changes.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Validate state and print planned git operations without mutating refs or pushing.",
    )
    return parser


def main(argv: list[str]) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    push_only = args.push_only
    label = args.label
    if not push_only and label == "push" and args.message is None:
        push_only = True
        label = None

    repo, default_branch = resolve_repo(args.repo)
    if not repo.is_dir():
        print(f"error: repo path does not exist: {repo}", file=sys.stderr)
        return 1

    cur_branch = detect_branch(repo)
    if cur_branch is None:
        print(f"error: {repo} is in a detached HEAD state; check out a branch first", file=sys.stderr)
        return 1

    if push_only:
        if label is not None:
            parser.error(f"unexpected positional argument {label!r} with --push-only")
        if args.message is not None:
            parser.error("-m/--message is not used with --push-only")
        if args.allow_non_ff:
            parser.error("--allow-non-ff is only valid for golden promotion")

        target_branch = args.branch or default_branch or cur_branch
        if cur_branch != target_branch:
            print(
                f"error: expected branch {target_branch!r}, but {repo} is on {cur_branch!r}",
                file=sys.stderr,
            )
            return 1

        status = run_git(repo, ["status", "--porcelain"]).stdout.strip()
        if status and not args.allow_dirty:
            print(
                f"error: working tree {repo} is dirty (pass --allow-dirty to override):\n{status}",
                file=sys.stderr,
            )
            return 1

        head_sha = run_git(repo, ["rev-parse", "HEAD"]).stdout.strip()
        head_short = run_git(repo, ["rev-parse", "--short", "HEAD"]).stdout.strip()

        print("Mode    : push-only")
        print(f"Repo    : {repo}")
        print(f"Branch  : {target_branch} @ {head_short} ({head_sha})")
        print(f"Remote  : {args.remote_url}")
        if status:
            print("Warning : working tree is dirty (--allow-dirty); only committed HEAD will be pushed")

        git_push(repo, args.remote_url, f"HEAD:refs/heads/{target_branch}", args.dry_run)
        print("Push complete." if not args.dry_run else "Dry-run complete (no changes made).")
        return 0

    # Golden promotion mode (backwards-compatible with original promote.py).
    if not label:
        parser.error("label is required for golden promotion (or pass --push-only / 'push' to push a branch)")
    if not args.message:
        parser.error("-m/--message is required for golden promotion")
    if not re.fullmatch(r"[a-z0-9][a-z0-9._-]*", label):
        parser.error(f"invalid label {label!r}: use lowercase letters, digits, '.', '_', '-'")
    if not re.fullmatch(r"\d{8}", args.date):
        parser.error(f"invalid --date {args.date!r}: expected YYYYMMDD")

    expected_branch = args.branch or default_branch or DEFAULT_BRANCH
    if cur_branch != expected_branch:
        print(
            f"error: expected branch {expected_branch!r}, but {repo} is on {cur_branch!r}",
            file=sys.stderr,
        )
        return 1

    status = run_git(repo, ["status", "--porcelain"]).stdout.strip()
    if status and not args.allow_dirty:
        print(
            f"error: working tree {repo} is dirty (pass --allow-dirty to override):\n{status}",
            file=sys.stderr,
        )
        return 1

    head_sha = run_git(repo, ["rev-parse", "HEAD"]).stdout.strip()
    head_short = run_git(repo, ["rev-parse", "--short", "HEAD"]).stdout.strip()

    old_golden_proc = run_git(repo, ["rev-parse", "--verify", args.golden], check=False)
    old_golden_sha = old_golden_proc.stdout.strip() if old_golden_proc.returncode == 0 else None
    old_golden_short = old_golden_sha[:11] if old_golden_sha else "(none)"

    # Verify fast-forward from current golden.
    if old_golden_sha and old_golden_sha != head_sha and not args.allow_non_ff:
        is_anc = run_git(
            repo, ["merge-base", "--is-ancestor", old_golden_sha, head_sha], check=False
        )
        if is_anc.returncode != 0:
            print(
                f"error: {head_short} is not a fast-forward of {args.golden} ({old_golden_short}); "
                "pass --allow-non-ff to override",
                file=sys.stderr,
            )
            return 1

    tag = f"pyjit-golden-{args.date}-{label}"
    existing_tag = run_git(repo, ["rev-parse", "--verify", f"refs/tags/{tag}"], check=False)
    if existing_tag.returncode == 0:
        print(f"error: tag {tag!r} already exists", file=sys.stderr)
        return 1

    # Print summary before mutating.
    print("Mode    : golden-promote")
    print(f"Repo    : {repo}")
    print(f"Branch  : {expected_branch} @ {head_short} ({head_sha})")
    print(f"Golden  : {old_golden_short} -> {head_short}")
    print(f"Tag     : {tag}")
    print(f"Message : {args.message}")
    if old_golden_sha and old_golden_sha != head_sha:
        count = run_git(
            repo, ["rev-list", "--count", f"{old_golden_sha}..{head_sha}"]
        ).stdout.strip()
        print(f"Commits : {count} ahead of previous {args.golden}")
    if status:
        print("Warning : working tree is dirty (--allow-dirty); only committed HEAD will be promoted")

    # Advance golden branch and create annotated tag.
    if args.dry_run:
        print(f"[dry-run] git -C {repo} branch -f {args.golden} {head_sha}")
        print(f"[dry-run] git -C {repo} tag -a {tag} {head_sha} -m {args.message!r}")
    else:
        run_git(repo, ["branch", "-f", args.golden, head_sha], capture=False)
        run_git(repo, ["tag", "-a", tag, head_sha, "-m", args.message], capture=False)

    # Push integration branch, golden branch, and tag over HTTPS.
    git_push(repo, args.remote_url, f"HEAD:refs/heads/{expected_branch}", args.dry_run)
    git_push(repo, args.remote_url, f"{args.golden}:refs/heads/{args.golden}", args.dry_run)
    git_push(repo, args.remote_url, f"refs/tags/{tag}", args.dry_run)

    print("Promotion complete." if not args.dry_run else "Dry-run complete (no changes made).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
