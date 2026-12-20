#!/usr/bin/env python3
"""CI checker for the PyJIT CPython divergence contract.

Validates:
1. `Lib/test/pyjit_divergences.toml` schema and policy invariants.
2. 1:1 divergence ID parity against `pyjit/DIVERGENCES.md` (when `--docs-md` is
   supplied): every manifest ID has a dedicated `###` specification section and
   no undeclared `DIV-*` IDs appear in the document.
3. `removed_symbols` across every entry remain absent from runtime source trees
   (`Python/`, `Objects/`, `Include/`, `Modules/`).
4. Every entry's declared `tests` modules exist in `Lib/`.

Usage:
    python Tools/pyjit/check_divergences.py [--manifest <path>]
                                            [--docs-md <path>]
                                            [--repo-root <path>]
"""

from __future__ import annotations

import argparse
from collections import Counter
from pathlib import Path
import re
import sys
import tomllib
from typing import Iterable, Sequence

DEFAULT_REPO_ROOT = Path(__file__).resolve().parents[2]
_LOCAL_LIB = str(DEFAULT_REPO_ROOT / "Lib")
if _LOCAL_LIB not in sys.path:
    sys.path.insert(0, _LOCAL_LIB)

from test.support.pyjit_divergence import (  # noqa: E402
    DivergenceEntry,
    DivergenceManifest,
    load_manifest,
    validate_manifest_data,
)

HEADING_ID_RE = re.compile(
    r"^###\s+`?(DIV-[A-Z]+-\d{3})`?(?:\s|$|[:\u2014-])",
    re.MULTILINE,
)
ANY_ID_RE = re.compile(r"\b(DIV-[A-Z]+-\d{3})\b")

DEFAULT_SCAN_DIRS = ("Python", "Objects", "Include", "Modules")
SCAN_SUFFIXES = frozenset({".c", ".h", ".rop", ".def"})


def parse_docs_ids(docs_text: str) -> tuple[list[str], set[str]]:
    """Return (heading_ids_in_order, all_mentioned_ids) from DIVERGENCES.md."""
    heading_ids = HEADING_ID_RE.findall(docs_text)
    all_ids = set(ANY_ID_RE.findall(docs_text))
    return heading_ids, all_ids


def check_docs_parity(
    manifest: DivergenceManifest,
    docs_md_path: Path,
) -> list[str]:
    """Verify 1:1 ID parity between manifest entries and DIVERGENCES.md."""
    errors: list[str] = []
    if not docs_md_path.is_file():
        return [f"docs file does not exist: {docs_md_path}"]

    text = docs_md_path.read_text(encoding="utf-8")
    heading_ids, all_ids = parse_docs_ids(text)

    counts = Counter(heading_ids)
    dups = sorted(div_id for div_id, n in counts.items() if n > 1)
    if dups:
        errors.append(
            f"{docs_md_path}: duplicate divergence specification headings: {dups}"
        )

    heading_set = set(heading_ids)
    manifest_set = set(manifest.ids)

    missing_headings = sorted(manifest_set - heading_set)
    if missing_headings:
        errors.append(
            f"{docs_md_path}: manifest IDs missing '###' section headings: "
            f"{missing_headings}"
        )

    extra_headings = sorted(heading_set - manifest_set)
    if extra_headings:
        errors.append(
            f"{docs_md_path}: doc '###' section headings absent from manifest: "
            f"{extra_headings}"
        )

    stray_mentions = sorted(all_ids - manifest_set)
    if stray_mentions:
        errors.append(
            f"{docs_md_path}: undeclared DIV-* IDs mentioned in prose: "
            f"{stray_mentions}"
        )

    unmentioned = sorted(manifest_set - all_ids)
    if unmentioned:
        errors.append(
            f"{docs_md_path}: manifest IDs never referenced in docs: {unmentioned}"
        )

    return errors


def check_removed_symbols(
    repo_root: Path,
    entries: Iterable[DivergenceEntry],
    *,
    scan_dirs: Sequence[str] = DEFAULT_SCAN_DIRS,
) -> list[str]:
    """Verify that no symbol listed in `removed_symbols` exists in runtime code."""
    symbol_owners: dict[str, list[str]] = {}
    for entry in entries:
        for sym in entry.removed_symbols:
            symbol_owners.setdefault(sym, []).append(entry.id)

    if not symbol_owners:
        return []

    combined_re = re.compile(
        r"\b(" + "|".join(re.escape(sym) for sym in sorted(symbol_owners)) + r")\b"
    )

    errors: list[str] = []
    for rel_dir in scan_dirs:
        root_dir = repo_root / rel_dir
        if not root_dir.is_dir():
            continue
        for path in sorted(root_dir.rglob("*")):
            if not path.is_file() or path.suffix not in SCAN_SUFFIXES:
                continue
            try:
                content = path.read_text(encoding="utf-8", errors="ignore")
            except OSError as exc:
                errors.append(f"failed to read {path}: {exc}")
                continue
            if not combined_re.search(content):
                continue
            rel_path = path.relative_to(repo_root)
            for lineno, line in enumerate(content.splitlines(), 1):
                for match in combined_re.finditer(line):
                    sym = match.group(1)
                    owners = ", ".join(symbol_owners[sym])
                    errors.append(
                        f"removed symbol {sym!r} ({owners}) still present at "
                        f"{rel_path}:{lineno}"
                    )
    return errors


def check_test_refs(
    repo_root: Path,
    entries: Iterable[DivergenceEntry],
) -> list[str]:
    """Verify each entry's declared test module exists under Lib/."""
    lib_dir = repo_root / "Lib"
    errors: list[str] = []
    for entry in entries:
        for test_ref in entry.tests:
            parts = test_ref.split(".")
            # Accept either a module path (test.test_foo) or test.test_foo.ClassName.
            found = False
            for prefix_len in range(len(parts), 0, -1):
                rel = Path(*parts[:prefix_len])
                if (lib_dir / f"{rel}.py").is_file() or (
                    lib_dir / rel / "__init__.py"
                ).is_file():
                    found = True
                    break
            if not found:
                errors.append(
                    f"{entry.id}: declared test {test_ref!r} does not resolve "
                    f"under {lib_dir}"
                )
    return errors


def run_checks(
    manifest_path: Path,
    *,
    docs_md_path: Path | None = None,
    repo_root: Path = DEFAULT_REPO_ROOT,
    scan_dirs: Sequence[str] = DEFAULT_SCAN_DIRS,
    check_tests: bool = True,
) -> tuple[list[str], DivergenceManifest | None]:
    """Run all divergence contract checks and return (errors, manifest)."""
    if not manifest_path.is_file():
        return [f"manifest file does not exist: {manifest_path}"], None

    try:
        with manifest_path.open("rb") as fh:
            raw_data = tomllib.load(fh)
    except tomllib.TOMLDecodeError as exc:
        return [f"{manifest_path}: TOML syntax error: {exc}"], None

    schema_errors = validate_manifest_data(raw_data)
    if schema_errors:
        return [f"{manifest_path}: {err}" for err in schema_errors], None

    manifest = load_manifest(manifest_path)
    errors: list[str] = []

    if docs_md_path is not None:
        errors.extend(check_docs_parity(manifest, docs_md_path))

    errors.extend(
        check_removed_symbols(
            repo_root, manifest.entries.values(), scan_dirs=scan_dirs
        )
    )

    if check_tests:
        errors.extend(check_test_refs(repo_root, manifest.entries.values()))

    return errors, manifest


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Validate PyJIT divergence manifest, docs parity, and removed symbols."
    )
    parser.add_argument(
        "--manifest",
        type=Path,
        default=DEFAULT_REPO_ROOT / "Lib" / "test" / "pyjit_divergences.toml",
        help="Path to pyjit_divergences.toml (default: <repo>/Lib/test/pyjit_divergences.toml)",
    )
    parser.add_argument(
        "--docs-md",
        type=Path,
        default=None,
        help="Path to pyjit/DIVERGENCES.md to verify 1:1 ID parity",
    )
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=DEFAULT_REPO_ROOT,
        help="Runtime repository root for removed_symbols and test checks",
    )
    parser.add_argument(
        "--skip-test-check",
        action="store_true",
        help="Skip verifying that declared test modules exist under Lib/",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    errors, manifest = run_checks(
        args.manifest,
        docs_md_path=args.docs_md,
        repo_root=args.repo_root,
        check_tests=not args.skip_test_check,
    )
    if errors:
        print(
            f"check_divergences: FAILED ({len(errors)} issue(s)):",
            file=sys.stderr,
        )
        for err in errors:
            print(f"  - {err}", file=sys.stderr)
        return 1

    assert manifest is not None
    ids_csv = ", ".join(sorted(manifest.ids))
    docs_note = f", docs_md={args.docs_md}" if args.docs_md is not None else ""
    removed_count = sum(len(e.removed_symbols) for e in manifest.entries.values())
    print(
        f"check_divergences: OK ({len(manifest.entries)} accepted Tier-B "
        f"divergences: {ids_csv}; removed_symbols={removed_count}{docs_note})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
