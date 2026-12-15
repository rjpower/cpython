#!/usr/bin/env python3
"""Generate a static PEP 503 (HTML) + PEP 691 (JSON) PyPI repository tree for python-jit.

Scans a wheelhouse directory and writes a GitHub Pages (`docs/` / `site/`) or R2-ready tree:
  - index.html                         (landing page with `uvx python-jit` quickstart)
  - .nojekyll                          (disables GitHub Pages Jekyll processing)
  - simple/index.html                  (PEP 503 root project list)
  - simple/index.json                  (PEP 691 v1.1 root project list)
  - simple/<normalized-pkg>/index.html (PEP 503 package links + #sha256=...)
  - simple/<normalized-pkg>/index.json (PEP 691 v1.1 package file list)
  - packages/<wheel>                   (unless --no-copy-wheels, --github-release, or --dry-run)
  - manifest.json                      (compact inventory + tier0.toml allowlist)
  - release_assets.txt                 (upload list for `gh release create` / `gh release upload`)

Stdlib only; executable standalone script.
"""

from __future__ import annotations

import argparse
import hashlib
import html
import json
import re
import shutil
import tomllib
import urllib.parse
import zipfile
from datetime import datetime, timezone
from pathlib import Path

RELEASE_DIR = Path(__file__).resolve().parent
BUILD_BASE = Path("/home/power/code/cpython/.worktrees/python-boil-the-ocean/build")
DEFAULT_WHEELHOUSE = (
    BUILD_BASE / "ports-wheelhouse-manylinux"
    if (BUILD_BASE / "ports-wheelhouse-manylinux").is_dir()
    else BUILD_BASE / "ports-wheelhouse"
)
DEFAULT_TIER0_CONFIG = RELEASE_DIR.parent / "ports" / "tier0.toml"
DEFAULT_OUTPUT_DIR = RELEASE_DIR / "site"
DEFAULT_WHEEL_BASE_URL = "../../packages/"
PEP691_API_VERSION = "1.1"


def normalize_name(name: str) -> str:
    """Normalize a package name per PEP 503."""
    return re.sub(r"[-_.]+", "-", name).lower().strip("-")


def parse_github_release(spec: str) -> tuple[str, str, str, str]:
    """Parse `owner/repo@tag` and return (owner, repo, tag, download_base_url)."""
    if "@" not in spec:
        raise ValueError(f"Invalid --github-release '{spec}': expected 'owner/repo@tag'")
    repo_part, tag = spec.split("@", 1)
    parts = repo_part.split("/")
    if len(parts) != 2 or not parts[0] or not parts[1] or not tag:
        raise ValueError(f"Invalid --github-release '{spec}': expected 'owner/repo@tag'")
    owner, repo = parts
    base_url = f"https://github.com/{owner}/{repo}/releases/download/{urllib.parse.quote(tag, safe='')}/"
    return owner, repo, tag, base_url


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


def render_landing_html(
    *,
    package_count: int,
    wheel_count: int,
    wheel_base_url: str,
    github_release: dict[str, str] | None,
) -> str:
    """Render root landing index.html for GitHub Pages."""
    release_line = ""
    if github_release:
        owner = github_release["owner"]
        repo = github_release["repo"]
        tag = github_release["tag"]
        rel_url = f"https://github.com/{owner}/{repo}/releases/tag/{urllib.parse.quote(tag, safe='')}"
        release_line = (
            f'    <p>Release assets hosted on GitHub Releases: '
            f'<a href="{html.escape(rel_url, quote=True)}">{html.escape(owner)}/{html.escape(repo)}@{html.escape(tag)}</a></p>\n'
        )
    else:
        release_line = (
            f"    <p>Wheel base URL: <code>{html.escape(wheel_base_url)}</code></p>\n"
        )

    return (
        "<!DOCTYPE html>\n"
        '<html lang="en">\n'
        "  <head>\n"
        '    <meta charset="utf-8"/>\n'
        "    <title>python-jit Package Index (manylinux_2_34)</title>\n"
        "    <style>\n"
        "      body { font-family: system-ui, -apple-system, sans-serif; max-width: 820px; margin: 2.5rem auto; padding: 0 1.25rem; line-height: 1.55; color: #1b1f23; }\n"
        "      pre { background: #f6f8fa; padding: 1rem; border-radius: 6px; overflow-x: auto; }\n"
        "      code { font-family: ui-monospace, SFMono-Regular, Menlo, monospace; }\n"
        "    </style>\n"
        "  </head>\n"
        "  <body>\n"
        "    <h1>python-jit Package Index (<code>manylinux_2_34</code>)</h1>\n"
        f"    <p>Static PEP 503 (HTML) + PEP 691 (JSON) index serving <strong>{package_count}</strong> packages "
        f"(<strong>{wheel_count}</strong> portable <code>manylinux_2_34</code> wheels) built for <code>python-jit</code> 3.16.</p>\n"
        f"{release_line}"
        "    <h2>Quickstart</h2>\n"
        "    <pre><code>uvx python-jit doctor\n"
        "uvx python-jit run --with numpy --with scipy script.py\n"
        'uvx python-jit python -c "import sys; print(sys.version, sys._jit.is_enabled())"</code></pre>\n'
        "    <h2>Endpoints</h2>\n"
        "    <ul>\n"
        '      <li><a href="simple/"><code>simple/</code></a> &mdash; PEP 503 HTML simple index</li>\n'
        '      <li><a href="simple/index.json"><code>simple/index.json</code></a> &mdash; PEP 691 JSON simple index</li>\n'
        '      <li><a href="manifest.json"><code>manifest.json</code></a> &mdash; Inventory &amp; Tier-0 allowlist</li>\n'
        "    </ul>\n"
        "  </body>\n"
        "</html>\n"
    )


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
        "    <title>python-jit Simple Package Index</title>\n"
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
    github_release: dict[str, str] | None = None,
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

    manifest: dict[str, object] = {
        "schema_version": 1,
        "generated_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "wheel_base_url": wheel_base_url,
        "package_count": len(packages_out),
        "wheel_count": wheel_count,
        "tier0_allowlist": tier0_allowlist,
        "tier0_packages": tier0_meta,
        "packages": packages_out,
    }
    if github_release:
        manifest["github_release"] = github_release
    return manifest


def emit_static_index(
    *,
    wheelhouse: Path,
    tier0_config: Path,
    output_dir: Path,
    wheel_base_url: str,
    copy_wheels: bool,
    dry_run: bool,
    github_release: dict[str, str] | None = None,
    extra_assets: list[Path] | None = None,
) -> dict[str, object]:
    """Scan wheelhouse and emit static PEP 503/691 tree + landing page + release_assets.txt."""
    grouped = scan_wheelhouse(wheelhouse, wheel_base_url)
    tier0_allowlist, tier0_meta = load_tier0_allowlist(tier0_config)
    manifest = build_manifest(
        grouped, wheel_base_url, tier0_allowlist, tier0_meta, github_release=github_release
    )

    if dry_run:
        return manifest

    output_dir.mkdir(parents=True, exist_ok=True)
    simple_dir = output_dir / "simple"
    simple_dir.mkdir(parents=True, exist_ok=True)
    package_names = list(grouped.keys())

    # GitHub Pages landing page & .nojekyll
    (output_dir / ".nojekyll").write_text("", encoding="utf-8")
    (output_dir / "index.html").write_text(
        render_landing_html(
            package_count=int(manifest["package_count"]),
            wheel_count=int(manifest["wheel_count"]),
            wheel_base_url=wheel_base_url,
            github_release=github_release,
        ),
        encoding="utf-8",
    )

    (simple_dir / "index.html").write_text(render_root_html(package_names), encoding="utf-8")
    (simple_dir / "index.json").write_text(render_root_json(package_names), encoding="utf-8")

    asset_paths: list[Path] = []
    for norm_pkg, entries in grouped.items():
        pkg_dir = simple_dir / norm_pkg
        pkg_dir.mkdir(parents=True, exist_ok=True)
        (pkg_dir / "index.html").write_text(
            render_package_html(norm_pkg, entries), encoding="utf-8"
        )
        (pkg_dir / "index.json").write_text(
            render_package_json(norm_pkg, entries), encoding="utf-8"
        )
        for e in entries:
            asset_paths.append(Path(str(e["path"])).resolve())

    if copy_wheels:
        packages_dir = output_dir / "packages"
        packages_dir.mkdir(parents=True, exist_ok=True)
        for src in asset_paths:
            dst = packages_dir / src.name
            if dst.is_file() and dst.stat().st_size == src.stat().st_size:
                continue
            shutil.copy2(src, dst)

    if extra_assets:
        for extra in extra_assets:
            p = extra.resolve()
            if p not in asset_paths:
                asset_paths.append(p)

    # Ready-to-upload asset list for `gh release create <tag> $(cat release_assets.txt)`
    (output_dir / "release_assets.txt").write_text(
        "".join(f"{p}\n" for p in asset_paths),
        encoding="utf-8",
    )

    (output_dir / "manifest.json").write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
    )
    return manifest


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Generate a static PEP 503 + PEP 691 PyPI repository tree for python-jit."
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
        help=f"Output site/docs directory (default: {DEFAULT_OUTPUT_DIR})",
    )
    parser.add_argument(
        "--github-release",
        default=None,
        metavar="OWNER/REPO@TAG",
        help=(
            "GitHub Release target (e.g. rjpower/cpython@python-jit-v0.1.0). "
            "Sets --wheel-base-url to https://github.com/<owner>/<repo>/releases/download/<tag>/ "
            "and skips copying .whl binaries into output-dir/packages/ unless --copy-wheels is passed."
        ),
    )
    parser.add_argument(
        "--wheel-base-url",
        default=None,
        help=(
            "Base URL for wheel links (overrides --github-release if explicitly set; "
            f"default: {DEFAULT_WHEEL_BASE_URL})"
        ),
    )
    parser.add_argument(
        "--extra-asset",
        type=Path,
        action="append",
        default=[],
        help="Additional asset file (e.g. standalone .tar.zst, python-downloads.json) to append to release_assets.txt",
    )
    copy_grp = parser.add_mutually_exclusive_group()
    copy_grp.add_argument(
        "--no-copy-wheels",
        action="store_true",
        help="Emit simple/, index.html, manifest.json, and release_assets.txt without copying .whl files",
    )
    copy_grp.add_argument(
        "--copy-wheels",
        action="store_true",
        help="Force copying .whl files into output-dir/packages/ even when --github-release is set",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Scan and compute metadata without writing output files",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)

    github_release: dict[str, str] | None = None
    wheel_base_url = args.wheel_base_url
    if args.github_release:
        owner, repo, tag, gh_base = parse_github_release(args.github_release)
        github_release = {"owner": owner, "repo": repo, "tag": tag, "download_base_url": gh_base}
        if wheel_base_url is None:
            wheel_base_url = gh_base
    if wheel_base_url is None:
        wheel_base_url = DEFAULT_WHEEL_BASE_URL

    if args.copy_wheels:
        copy_wheels = True
    elif args.no_copy_wheels or args.github_release:
        copy_wheels = False
    else:
        copy_wheels = True

    manifest = emit_static_index(
        wheelhouse=args.wheelhouse,
        tier0_config=args.tier0_config,
        output_dir=args.output_dir,
        wheel_base_url=wheel_base_url,
        copy_wheels=copy_wheels,
        dry_run=args.dry_run,
        github_release=github_release,
        extra_assets=args.extra_asset,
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
