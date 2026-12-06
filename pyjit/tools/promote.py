#!/usr/bin/env python3
"""Promote the current PyJIT integration branch to pyjit/golden and tag it.

Usage:
    python3 pyjit/tools/promote.py <label> -m "<tag message>" [--dry-run]

Example:
    python3 pyjit/tools/promote.py track0-emitter -m "Track 0: unified JitAsm & x64 backend"
"""

from __future__ import annotations

import argparse
import datetime as dt
import re
import subprocess
import sys
from pathlib import Path

DEFAULT_REPO = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95"
)
DEFAULT_REMOTE_URL = "https://github.com/rjpower/cpython.git"
DEFAULT_BRANCH = "pyjit/tj95"
DEFAULT_GOLDEN = "pyjit/golden"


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


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Promote pyjit/tj95 HEAD to pyjit/golden, tag, and push over HTTPS."
    )
    parser.add_argument(
        "label",
        help="Short lowercase tag suffix (e.g. 'track0-emitter' -> pyjit-golden-YYYYMMDD-track0-emitter).",
    )
    parser.add_argument(
        "-m",
        "--message",
        required=True,
        help="Annotated tag message summarizing verification and key metrics.",
    )
    parser.add_argument(
        "--repo",
        type=Path,
        default=DEFAULT_REPO,
        help=f"Runtime integration worktree (default: {DEFAULT_REPO}).",
    )
    parser.add_argument(
        "--branch",
        default=DEFAULT_BRANCH,
        help=f"Expected checked-out integration branch (default: {DEFAULT_BRANCH}).",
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
        "--dry-run",
        action="store_true",
        help="Validate state and print planned git operations without mutating refs or pushing.",
    )
    args = parser.parse_args(argv)

    if not re.fullmatch(r"[a-z0-9][a-z0-9._-]*", args.label):
        parser.error(f"invalid label {args.label!r}: use lowercase letters, digits, '.', '_', '-'")
    if not re.fullmatch(r"\d{8}", args.date):
        parser.error(f"invalid --date {args.date!r}: expected YYYYMMDD")

    repo = args.repo.resolve()
    if not repo.is_dir():
        print(f"error: repo path does not exist: {repo}", file=sys.stderr)
        return 1

    # 1. Verify branch and clean working tree.
    cur_branch = run_git(repo, ["symbolic-ref", "--short", "HEAD"]).stdout.strip()
    if cur_branch != args.branch:
        print(
            f"error: expected branch {args.branch!r}, but {repo} is on {cur_branch!r}",
            file=sys.stderr,
        )
        return 1

    status = run_git(repo, ["status", "--porcelain"]).stdout.strip()
    if status:
        print(f"error: working tree {repo} is dirty:\n{status}", file=sys.stderr)
        return 1

    head_sha = run_git(repo, ["rev-parse", "HEAD"]).stdout.strip()
    head_short = run_git(repo, ["rev-parse", "--short", "HEAD"]).stdout.strip()

    old_golden_proc = run_git(repo, ["rev-parse", "--verify", args.golden], check=False)
    old_golden_sha = old_golden_proc.stdout.strip() if old_golden_proc.returncode == 0 else None
    old_golden_short = old_golden_sha[:11] if old_golden_sha else "(none)"

    # 2. Verify fast-forward from current golden.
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

    tag = f"pyjit-golden-{args.date}-{args.label}"
    existing_tag = run_git(repo, ["rev-parse", "--verify", f"refs/tags/{tag}"], check=False)
    if existing_tag.returncode == 0:
        print(f"error: tag {tag!r} already exists", file=sys.stderr)
        return 1

    # Print summary before mutating.
    print(f"Repo    : {repo}")
    print(f"Branch  : {args.branch} @ {head_short} ({head_sha})")
    print(f"Golden  : {old_golden_short} -> {head_short}")
    print(f"Tag     : {tag}")
    print(f"Message : {args.message}")
    if old_golden_sha and old_golden_sha != head_sha:
        count = run_git(
            repo, ["rev-list", "--count", f"{old_golden_sha}..{head_sha}"]
        ).stdout.strip()
        print(f"Commits : {count} ahead of previous {args.golden}")

    # 3. Advance golden branch and create annotated tag.
    if args.dry_run:
        print(f"[dry-run] git -C {repo} branch -f {args.golden} {head_sha}")
        print(f"[dry-run] git -C {repo} tag -a {tag} {head_sha} -m {args.message!r}")
    else:
        run_git(repo, ["branch", "-f", args.golden, head_sha], capture=False)
        run_git(repo, ["tag", "-a", tag, head_sha, "-m", args.message], capture=False)

    # 4. Push integration branch, golden branch, and tag over HTTPS.
    git_push(repo, args.remote_url, f"HEAD:refs/heads/{args.branch}", args.dry_run)
    git_push(repo, args.remote_url, f"{args.golden}:refs/heads/{args.golden}", args.dry_run)
    git_push(repo, args.remote_url, f"refs/tags/{tag}", args.dry_run)

    print("Promotion complete." if not args.dry_run else "Dry-run complete (no changes made).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
