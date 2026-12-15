#!/usr/bin/env python3
"""Generate a static PEP 503 (HTML) + PEP 691 (JSON) PyPI repository tree for PyJIT.

Scans a wheelhouse directory (default: ports-wheelhouse) and writes:
  - simple/index.html
  - simple/index.json                  (PEP 691 v1.1 root project list)
  - simple/<normalized-pkg>/index.html (PEP 503 package links + #sha256=...)
  - simple/<normalized-pkg>/index.json (PEP 691 v1.1 package file list)
  - packages/<wheel>                   (unless --no-copy-wheels or --dry-run)
  - manifest.json                      (compact inventory + tier0.toml allowlist)

Stdlib only; executable standalone script.
"""

from __future__ import annotations

import argparse
import hashlib
import html
import json
import os
import re
import shutil
import sys
import tomllib
import urllib.parse
import zipfile
from datetime import datetime, timezone
from pathlib import Path

RELEASE_DIR = Path(__file__).resolve().parent
DEFAULT_WHEELHOUSE = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/ports-wheelhouse"
)
DEFAULT_TIER0_CONFIG = RELEASE_DIR.parent / "ports" / "tier0.toml"
DEFAULT_OUTPUT_DIR = RELEASE_DIR / "dist-repo"
DEFAULT_WHEEL_BASE_URL = "../../packages/"
PEP691_API_VERSION = "1.1"


def normalize_name(name: str) -> str:
    """Normalize a package name per PEP 503."""
    return re.sub(r"[-_.]+", "-", name).lower().strip("-")


def parse_wheel_filename(filename: str) -> tuple[str, str, tuple[str, str, str]]:
    """Return (normalized_dist, version, (py_tag, abi_tag, plat_tag))."""
    if not filename.endswith(".whl"):
        raise ValueError(f"Not a wheel filename: {filename}")
    parts = filename[:-4].split("-")
    if len(parts) < 5:
        raise ValueError(f"Malformed wheel filename: {filename}")
    dist = normalize_name(parts[0])
    version = parts[1]
    tags = (parts[-3], parts[-2], parts[-1])
    return dist, version, tags


def read_wheel_metadata(wheel_path: Path) -> str | None:
    """Extract Requires-Python from a wheel's .dist-info/METADATA, if present."""
    try:
        with zipfile.ZipFile(wheel_path, "r") as zf:
            for name in zf.namelist():
                if name.endswith(".dist-info/METADATA"):
                    raw = zf.read(name).decode("utf-8", errors="replace")
                    for line in raw.splitlines():
                        if not line.strip():
                            break
                        if line.lower().startswith("requires-python:"):
                            val = line.split(":", 1)[1].strip()
                            return val or None
    except Exception:
        return None
    return None


def sha256_file(path: Path) -> str:
    """Compute hex SHA-256 digest of a file using chunked reads."""
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def load_tier0_allowlist(config_path: Path) -> tuple[list[str], dict[str, dict[str, object]]]:
    """Load normalized package allowlist and metadata from tier0.toml."""
    if not config_path.is_file():
        return [], {}
    raw = tomllib.loads(config_path.read_text(encoding="utf-8"))
    packages = raw.get("packages", {})
    normalized: dict[str, dict[str, object]] = {}
    for name, cfg in packages.items():
        norm = normalize_name(name)
        normalized[norm] = dict(cfg) if isinstance(cfg, dict) else {}
    return sorted(normalized.keys()), normalized


def format_wheel_url(base_url: str, filename: str) -> str:
    """Join wheel base URL and URL-encoded wheel filename."""
    base = base_url if base_url.endswith("/") else f"{base_url}/"
    return f"{base}{urllib.parse.quote(filename)}"


def render_root_html(packages: list[str]) -> str:
    """Render PEP 503 root Simple Index HTML."""
    links = "\n".join(
        f'    <a href="{html.escape(pkg, quote=True)}/">{html.escape(pkg)}</a><br/>'
        for pkg in packages
    )
    return (
        "<!DOCTYPE html>\n"
        "<html>\n"
        "  <head>\n"
        '    <meta name="pypi:repository-version" content="1.1"/>\n'
        "    <title>PyJIT Simple Package Index</title>\n"
        "  </head>\n"
        "  <body>\n"
        f"{links}\n"
        "  </body>\n"
        "</html>\n"
    )


def render_root_json(packages: list[str]) -> str:
    """Render PEP 691 v1.1 root project index JSON."""
    payload = {
        "meta": {"api-version": PEP691_API_VERSION},
        "projects": [{"name": pkg} for pkg in packages],
    }
    return json.dumps(payload, separators=(",", ":"), sort_keys=False) + "\n"


def render_package_html(norm_pkg: str, entries: list[dict[str, object]]) -> str:
    """Render PEP 503 package page HTML."""
    anchors: list[str] = []
    for item in entries:
        fn = str(item["filename"])
        url = str(item["url"])
        sha = str(item["sha256"])
        href = f"{url}#sha256={sha}"
        attrs = [f'href="{html.escape(href, quote=True)}"']
        req_py = item.get("requires_python")
        if req_py:
            attrs.append(f'data-requires-python="{html.escape(str(req_py), quote=True)}"')
        anchors.append(f"    <a {' '.join(attrs)}>{html.escape(fn)}</a><br/>")
    body = "\n".join(anchors)
    return (
        "<!DOCTYPE html>\n"
        "<html>\n"
        "  <head>\n"
        '    <meta name="pypi:repository-version" content="1.1"/>\n'
        f"    <title>Links for {html.escape(norm_pkg)}</title>\n"
        "  </head>\n"
        "  <body>\n"
        f"    <h1>Links for {html.escape(norm_pkg)}</h1>\n"
        f"{body}\n"
        "  </body>\n"
        "</html>\n"
    )


def render_package_json(norm_pkg: str, entries: list[dict[str, object]]) -> str:
    """Render PEP 691 v1.1 package index JSON."""
    versions = sorted({str(item["version"]) for item in entries})
    files = []
    for item in entries:
        file_obj: dict[str, object] = {
            "filename": item["filename"],
            "url": item["url"],
            "hashes": {"sha256": item["sha256"]},
            "size": item["size"],
        }
        if item.get("requires_python"):
            file_obj["requires-python"] = item["requires_python"]
        files.append(file_obj)
    payload = {
        "meta": {"api-version": PEP691_API_VERSION},
        "name": norm_pkg,
        "versions": versions,
        "files": files,
    }
    return json.dumps(payload, separators=(",", ":")) + "\n"


def scan_wheelhouse(
    wheelhouse: Path,
    wheel_base_url: str,
) -> dict[str, list[dict[str, object]]]:
    """Scan wheelhouse directory and return grouped package metadata."""
    if not wheelhouse.is_dir():
        raise FileNotFoundError(f"Wheelhouse directory not found: {wheelhouse}")

    grouped: dict[str, list[dict[str, object]]] = {}
    for whl in sorted(wheelhouse.glob("*.whl")):
        norm_pkg, version, tags = parse_wheel_filename(whl.name)
        entry: dict[str, object] = {
            "filename": whl.name,
            "path": whl,
            "version": version,
            "url": format_wheel_url(wheel_base_url, whl.name),
            "sha256": sha256_file(whl),
            "size": whl.stat().st_size,
            "requires_python": read_wheel_metadata(whl),
            "tags": f"{tags[0]}-{tags[1]}-{tags[2]}",
        }
        grouped.setdefault(norm_pkg, []).append(entry)
    return dict(sorted(grouped.items()))


def build_manifest(
    grouped: dict[str, list[dict[str, object]]],
    wheel_base_url: str,
    tier0_allowlist: list[str],
    tier0_meta: dict[str, dict[str, object]],
) -> dict[str, object]:
    """Build compact manifest.json structure for Worker and release automation."""
    packages_out: dict[str, dict[str, object]] = {}
    wheel_count = 0
    for norm_pkg, entries in grouped.items():
        wheel_count += len(entries)
        versions = sorted({str(e["version"]) for e in entries})
        files = []
        for e in entries:
            rec: dict[str, object] = {
                "filename": e["filename"],
                "version": e["version"],
                "url": e["url"],
                "sha256": e["sha256"],
                "size": e["size"],
                "tags": e["tags"],
            }
            if e.get("requires_python"):
                rec["requires_python"] = e["requires_python"]
            files.append(rec)
        packages_out[norm_pkg] = {
            "versions": versions,
            "files": files,
        }

    return {
        "schema_version": 1,
        "generated_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "wheel_base_url": wheel_base_url,
        "package_count": len(packages_out),
        "wheel_count": wheel_count,
        "tier0_allowlist": tier0_allowlist,
        "tier0_packages": tier0_meta,
        "packages": packages_out,
    }


def emit_static_index(
    *,
    wheelhouse: Path,
    tier0_config: Path,
    output_dir: Path,
    wheel_base_url: str,
    copy_wheels: bool,
    dry_run: bool,
) -> dict[str, object]:
    """Scan wheelhouse and emit static PEP 503/691 tree + manifest.json."""
    grouped = scan_wheelhouse(wheelhouse, wheel_base_url)
    tier0_allowlist, tier0_meta = load_tier0_allowlist(tier0_config)
    manifest = build_manifest(grouped, wheel_base_url, tier0_allowlist, tier0_meta)

    if dry_run:
        return manifest

    simple_dir = output_dir / "simple"
    simple_dir.mkdir(parents=True, exist_ok=True)
    package_names = list(grouped.keys())

    (simple_dir / "index.html").write_text(render_root_html(package_names), encoding="utf-8")
    (simple_dir / "index.json").write_text(render_root_json(package_names), encoding="utf-8")

    for norm_pkg, entries in grouped.items():
        pkg_dir = simple_dir / norm_pkg
        pkg_dir.mkdir(parents=True, exist_ok=True)
        (pkg_dir / "index.html").write_text(
            render_package_html(norm_pkg, entries), encoding="utf-8"
        )
        (pkg_dir / "index.json").write_text(
            render_package_json(norm_pkg, entries), encoding="utf-8"
        )

    if copy_wheels:
        packages_dir = output_dir / "packages"
        packages_dir.mkdir(parents=True, exist_ok=True)
        for entries in grouped.values():
            for e in entries:
                src = Path(str(e["path"]))
                dst = packages_dir / src.name
                # Skip identical existing file to keep re-runs fast.
                if dst.is_file() and dst.stat().st_size == src.stat().st_size:
                    continue
                shutil.copy2(src, dst)

    (output_dir / "manifest.json").write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
    )
    return manifest


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Generate a static PEP 503 + PEP 691 PyPI repository tree for PyJIT."
    )
    parser.add_argument(
        "--wheelhouse",
        type=Path,
        default=DEFAULT_WHEELHOUSE,
        help=f"Source wheelhouse directory (default: {DEFAULT_WHEELHOUSE})",
    )
    parser.add_argument(
        "--tier0-config",
        type=Path,
        default=DEFAULT_TIER0_CONFIG,
        help=f"Path to tier0.toml allowlist (default: {DEFAULT_TIER0_CONFIG})",
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=DEFAULT_OUTPUT_DIR,
        help=f"Output repository directory (default: {DEFAULT_OUTPUT_DIR})",
    )
    parser.add_argument(
        "--wheel-base-url",
        default=DEFAULT_WHEEL_BASE_URL,
        help=(
            "Base URL for wheel links (e.g. https://pypi.pyjit.dev/packages/ or "
            f"GitHub Releases URL; default: {DEFAULT_WHEEL_BASE_URL})"
        ),
    )
    parser.add_argument(
        "--no-copy-wheels",
        action="store_true",
        help="Emit simple/ and manifest.json without copying .whl files into packages/",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Scan and compute metadata without writing output files",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    manifest = emit_static_index(
        wheelhouse=args.wheelhouse,
        tier0_config=args.tier0_config,
        output_dir=args.output_dir,
        wheel_base_url=args.wheel_base_url,
        copy_wheels=not args.no_copy_wheels,
        dry_run=args.dry_run,
    )
    mode = "DRY-RUN" if args.dry_run else f"WROTE {args.output_dir}"
    print(
        f"[{mode}] packages={manifest['package_count']} "
        f"wheels={manifest['wheel_count']} "
        f"tier0_allowlist={len(manifest['tier0_allowlist'])} "
        f"wheel_base_url={manifest['wheel_base_url']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
