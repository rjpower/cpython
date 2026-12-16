#!/usr/bin/env python3
"""Stage and validate a complete Cloudflare R2 bucket tree for python-jit.

Builds a single ready-to-sync R2 staging directory matching the exact bucket key layout:
  - index.html                         (landing page)
  - simple/index.html                  (PEP 503 root index)
  - simple/index.json                  (PEP 691 v1.1 root index)
  - simple/<pkg>/index.html            (PEP 503 package links -> ../../packages/<whl>#sha256=...)
  - simple/<pkg>/index.json            (PEP 691 v1.1 package file list)
  - packages/<wheel>.whl               (hardlinked/copied manylinux_2_34 wheels)
  - releases/python-jit-*.tar.zst      (hardlinked/copied standalone runtime tarball)
  - python-downloads.json              (uv python install manifest pointing at <origin>/releases/...)
  - manifest.json                      (inventory, release metadata & tier0.toml allowlist)

Validates every SHA-256 digest and verifies every ELF inside every staged wheel satisfies
GLIBC <= 2.34 (via `readelf -V`), then prints exact one-line `rclone sync` and `wrangler`
deploy commands.

Stdlib only; executable standalone script.
"""

from __future__ import annotations

import argparse
import errno
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

RELEASE_DIR = Path(__file__).resolve().parent
if str(RELEASE_DIR) not in sys.path:
    sys.path.insert(0, str(RELEASE_DIR))

import gen_static_index  # noqa: E402

BUILD_BASE = Path("/home/power/code/cpython/.worktrees/python-boil-the-ocean/build")
DEFAULT_WHEELHOUSE = BUILD_BASE / "ports-wheelhouse-manylinux"
DEFAULT_RELEASE_DIST = BUILD_BASE / "release-dist"
DEFAULT_OUTPUT_DIR = DEFAULT_RELEASE_DIST / "r2-staging"
DEFAULT_TIER0_CONFIG = RELEASE_DIR.parent / "ports" / "tier0.toml"
DEFAULT_ORIGIN = "https://pypi.python-jit.dev"
DEFAULT_BUCKET = "python-jit-pypi"
DEFAULT_RCLONE_REMOTE = "r2"

_GLIBC_VER_RE = re.compile(r"GLIBC_(\d+)\.(\d+)(?:\.(\d+))?")


def _parse_ver_tuple(ver: str) -> tuple[int, ...]:
    return tuple(int(p) for p in ver.strip().removeprefix("GLIBC_").split("."))


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def link_or_copy(src: Path, dst: Path) -> str:
    """Hardlink `src` to `dst`, falling back to `shutil.copy2` across filesystems."""
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists() or dst.is_symlink():
        try:
            if src.stat().st_ino == dst.stat().st_ino and src.stat().st_dev == dst.stat().st_dev:
                return "hardlink-cached"
        except OSError:
            pass
        dst.unlink()
    try:
        os.link(src, dst)
        return "hardlink"
    except OSError as exc:
        if exc.errno not in (errno.EXDEV, errno.EPERM, errno.EACCES, errno.EMLINK):
            raise
        shutil.copy2(src, dst)
        return "copy"


def audit_wheel_glibc(wheel_path: Path, max_glibc: str) -> tuple[int, str]:
    """Return (elf_count, max_glibc_seen) or raise RuntimeError on GLIBC violation."""
    readelf = shutil.which("readelf")
    if not readelf:
        raise RuntimeError("`readelf` not found in PATH (install binutils)")
    limit = _parse_ver_tuple(max_glibc)
    elf_count = 0
    max_seen: str | None = None
    violations: list[tuple[str, str]] = []

    with tempfile.TemporaryDirectory(prefix="pyjit-r2-glibc-") as tmp_str:
        tmp = Path(tmp_str)
        with zipfile.ZipFile(wheel_path, "r") as zf:
            zf.extractall(tmp)
        for path in sorted(tmp.rglob("*")):
            if not path.is_file() or path.is_symlink():
                continue
            try:
                with path.open("rb") as f:
                    if f.read(4) != b"\x7fELF":
                        continue
            except OSError:
                continue
            elf_count += 1
            res = subprocess.run([readelf, "-V", str(path)], capture_output=True, text=True, check=False)
            versions = {
                f"{m.group(1)}.{m.group(2)}" + (f".{m.group(3)}" if m.group(3) else "")
                for m in _GLIBC_VER_RE.finditer(res.stdout)
            }
            if versions:
                hi = max(versions, key=_parse_ver_tuple)
                if max_seen is None or _parse_ver_tuple(hi) > _parse_ver_tuple(max_seen):
                    max_seen = hi
                if _parse_ver_tuple(hi) > limit:
                    violations.append((path.relative_to(tmp).as_posix(), hi))

    if violations:
        detail = ", ".join(f"{p}=GLIBC_{v}" for p, v in violations)
        raise RuntimeError(
            f"GLIBC floor violation in {wheel_path.name} (limit GLIBC_{max_glibc}): {detail}"
        )
    return elf_count, (f"GLIBC_{max_seen}" if max_seen else "none")


def discover_tarballs(release_dist: Path, explicit_tarball: Path | None) -> list[Path]:
    if explicit_tarball is not None:
        if not explicit_tarball.is_file():
            raise FileNotFoundError(f"Tarball not found: {explicit_tarball}")
        return [explicit_tarball]
    found = sorted(release_dist.glob("python-jit-*.tar.zst")) + sorted(
        release_dist.glob("python-jit-*.tar.gz")
    )
    if not found:
        raise FileNotFoundError(
            f"No python-jit-*.tar.zst/.tar.gz archive found in {release_dist}"
        )
    return found


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Stage and validate a complete Cloudflare R2 bucket directory for python-jit."
    )
    parser.add_argument(
        "--wheelhouse",
        type=Path,
        default=DEFAULT_WHEELHOUSE,
        help=f"Source manylinux wheelhouse (default: {DEFAULT_WHEELHOUSE})",
    )
    parser.add_argument(
        "--release-dist",
        type=Path,
        default=DEFAULT_RELEASE_DIST,
        help=f"Directory containing standalone tarball & python-downloads.json (default: {DEFAULT_RELEASE_DIST})",
    )
    parser.add_argument(
        "--tarball",
        type=Path,
        default=None,
        help="Explicit standalone runtime tarball path (default: auto-discover in --release-dist)",
    )
    parser.add_argument(
        "--downloads-json",
        type=Path,
        default=None,
        help="Explicit python-downloads.json path (default: <release-dist>/python-downloads.json)",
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
        help=f"R2 staging output directory (default: {DEFAULT_OUTPUT_DIR})",
    )
    parser.add_argument(
        "--origin",
        default=DEFAULT_ORIGIN,
        help=f"Public Cloudflare Worker / R2 origin URL (default: {DEFAULT_ORIGIN})",
    )
    parser.add_argument(
        "--bucket",
        default=DEFAULT_BUCKET,
        help=f"Cloudflare R2 bucket name for printed rclone/wrangler commands (default: {DEFAULT_BUCKET})",
    )
    parser.add_argument(
        "--rclone-remote",
        default=DEFAULT_RCLONE_REMOTE,
        help=f"rclone remote name for R2 (default: {DEFAULT_RCLONE_REMOTE})",
    )
    parser.add_argument(
        "--max-glibc",
        default="2.34",
        help="Maximum allowed GLIBC symbol version in staged wheels (default: 2.34)",
    )
    parser.add_argument(
        "--preserve-downloads-url",
        action="store_true",
        help="Do not rewrite python-downloads.json URLs to <origin>/releases/<tarball>",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    origin = args.origin.rstrip("/")
    out_dir: Path = args.output_dir.resolve()
    wheelhouse: Path = args.wheelhouse.resolve()
    release_dist: Path = args.release_dist.resolve()

    if not wheelhouse.is_dir():
        raise SystemExit(f"Wheelhouse directory not found: {wheelhouse}")

    tarballs = discover_tarballs(release_dist, args.tarball)
    downloads_src = (
        args.downloads_json.resolve()
        if args.downloads_json is not None
        else (release_dist / "python-downloads.json").resolve()
    )
    if not downloads_src.is_file():
        raise SystemExit(f"python-downloads.json not found: {downloads_src}")

    # 1. Clean simple/ so deleted wheels do not leave stale index pages behind.
    simple_dir = out_dir / "simple"
    if simple_dir.exists():
        shutil.rmtree(simple_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    # 2. Emit static PEP 503 + PEP 691 index + manifest.json using gen_static_index.py.
    manifest = gen_static_index.emit_static_index(
        wheelhouse=wheelhouse,
        tier0_config=args.tier0_config,
        output_dir=out_dir,
        wheel_base_url="../../packages/",
        copy_wheels=False,
        dry_run=False,
        github_release=None,
        extra_assets=[*tarballs, downloads_src],
    )

    # 3. Hardlink/copy wheelhouse/*.whl into r2-staging/packages/ and prune stale wheels.
    packages_dir = out_dir / "packages"
    packages_dir.mkdir(parents=True, exist_ok=True)
    expected_wheels: set[str] = set()
    link_modes: dict[str, int] = {}
    for src_whl in sorted(wheelhouse.glob("*.whl")):
        expected_wheels.add(src_whl.name)
        mode = link_or_copy(src_whl, packages_dir / src_whl.name)
        link_modes[mode] = link_modes.get(mode, 0) + 1
    for existing in list(packages_dir.glob("*.whl")):
        if existing.name not in expected_wheels:
            existing.unlink()

    # 4. Hardlink/copy standalone runtime tarballs into r2-staging/releases/.
    releases_dir = out_dir / "releases"
    releases_dir.mkdir(parents=True, exist_ok=True)
    staged_releases: dict[str, dict[str, object]] = {}
    expected_tarballs: set[str] = set()
    for tb in tarballs:
        dst_tb = releases_dir / tb.name
        expected_tarballs.add(tb.name)
        link_or_copy(tb, dst_tb)
        tb_sha = sha256_file(dst_tb)
        staged_releases[tb.name] = {
            "filename": tb.name,
            "url": f"{origin}/releases/{tb.name}",
            "sha256": tb_sha,
            "size": dst_tb.stat().st_size,
        }
    for existing in list(releases_dir.iterdir()):
        if existing.is_file() and existing.name not in expected_tarballs:
            existing.unlink()

    # 5. Stage python-downloads.json and rewrite URLs to <origin>/releases/<name> unless preserved.
    downloads_data = json.loads(downloads_src.read_text(encoding="utf-8"))
    if not isinstance(downloads_data, dict) or not downloads_data:
        raise SystemExit(f"Invalid python-downloads.json: {downloads_src}")
    for key, entry in downloads_data.items():
        if not isinstance(entry, dict) or "url" not in entry:
            raise SystemExit(f"Malformed python-downloads.json entry: {key}")
        url_name = Path(str(entry["url"]).split("?", 1)[0]).name
        if url_name not in staged_releases:
            raise SystemExit(
                f"python-downloads.json entry '{key}' references '{url_name}', "
                f"which is not among staged releases: {sorted(staged_releases)}"
            )
        actual_sha = str(staged_releases[url_name]["sha256"])
        expected_sha = str(entry.get("sha256") or "")
        if not expected_sha or expected_sha.lower() != actual_sha.lower():
            raise SystemExit(
                f"SHA-256 mismatch in python-downloads.json for {url_name}: "
                f"manifest={expected_sha} vs actual={actual_sha}"
            )
        if not args.preserve_downloads_url:
            entry["url"] = f"{origin}/releases/{url_name}"

    staged_downloads_path = out_dir / "python-downloads.json"
    staged_downloads_path.write_text(json.dumps(downloads_data, indent=2) + "\n", encoding="utf-8")

    # 6. Augment manifest.json with R2 origin + releases metadata.
    manifest["origin"] = origin
    manifest["r2_bucket"] = args.bucket
    manifest["python_downloads_url"] = f"{origin}/python-downloads.json"
    manifest["releases"] = list(staged_releases.values())
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    # 7. Validate every staged wheel's SHA-256 (against manifest + PEP 691 + PEP 503) & GLIBC floor.
    stamps_dir = wheelhouse / ".stamps"
    stamped_wheels: set[str] = set()
    if stamps_dir.is_dir():
        for sf in stamps_dir.glob("*.stamp"):
            try:
                sdata = json.loads(sf.read_text(encoding="utf-8"))
                if "wheel" in sdata:
                    stamped_wheels.add(str(sdata["wheel"]))
            except Exception:
                pass

    root_json = json.loads((simple_dir / "index.json").read_text(encoding="utf-8"))
    root_projects = {p["name"] for p in root_json.get("projects", [])}
    manifest_packages: dict[str, dict[str, object]] = manifest["packages"]  # type: ignore[assignment]
    if root_projects != set(manifest_packages.keys()):
        raise SystemExit("simple/index.json projects do not match manifest.json packages")

    total_wheels = 0
    total_elfs = 0
    total_wheel_bytes = 0
    highest_glibc: str | None = None
    unstamped: list[str] = []

    for norm_pkg, pkg_info in sorted(manifest_packages.items()):
        pkg_json_path = simple_dir / norm_pkg / "index.json"
        pkg_html_path = simple_dir / norm_pkg / "index.html"
        if not pkg_json_path.is_file() or not pkg_html_path.is_file():
            raise SystemExit(f"Missing PEP 503/691 index files for package '{norm_pkg}'")
        pkg_json = json.loads(pkg_json_path.read_text(encoding="utf-8"))
        pkg_html = pkg_html_path.read_text(encoding="utf-8")
        json_by_file = {f["filename"]: f for f in pkg_json.get("files", [])}

        for rec in pkg_info["files"]:  # type: ignore[index]
            fname = str(rec["filename"])
            expected_sha = str(rec["sha256"])
            staged_whl = packages_dir / fname
            if not staged_whl.is_file():
                raise SystemExit(f"Staged wheel missing: {staged_whl}")

            actual_sha = sha256_file(staged_whl)
            if actual_sha != expected_sha:
                raise SystemExit(
                    f"SHA-256 mismatch for {fname}: manifest={expected_sha} actual={actual_sha}"
                )
            jfile = json_by_file.get(fname)
            if not jfile or jfile.get("hashes", {}).get("sha256") != actual_sha:
                raise SystemExit(f"PEP 691 index.json SHA-256 mismatch for {norm_pkg}/{fname}")
            if f"#sha256={actual_sha}" not in pkg_html:
                raise SystemExit(f"PEP 503 index.html missing SHA-256 fragment for {norm_pkg}/{fname}")

            elf_count, max_ver = audit_wheel_glibc(staged_whl, args.max_glibc)
            total_elfs += elf_count
            if max_ver != "none":
                if highest_glibc is None or _parse_ver_tuple(max_ver) > _parse_ver_tuple(highest_glibc):
                    highest_glibc = max_ver

            if fname not in stamped_wheels:
                unstamped.append(fname)
            total_wheels += 1
            total_wheel_bytes += staged_whl.stat().st_size

    # 8. Print verification summary + exact deploy commands.
    total_release_bytes = sum(int(r["size"]) for r in staged_releases.values())
    print("=== Cloudflare R2 Staging Summary ===")
    print(f"Staging dir      : {out_dir}")
    print(f"Public origin    : {origin}")
    print(f"Packages         : {len(manifest_packages)} (tier0 allowlist: {len(manifest['tier0_allowlist'])})")
    print(
        f"Wheels verified  : {total_wheels}/{len(expected_wheels)} "
        f"({total_wheel_bytes / (1024 * 1024):.2f} MiB, link modes: {link_modes})"
    )
    print(
        f"GLIBC audit      : PASS ({total_elfs} wheel ELFs audited, "
        f"max={highest_glibc or 'none'} <= GLIBC_{args.max_glibc})"
    )
    print(
        f"Stamp coverage   : {total_wheels - len(unstamped)}/{total_wheels} stamped"
        + (f" (unstamped: {', '.join(unstamped)})" if unstamped else "")
    )
    for tb_name, info in staged_releases.items():
        print(
            f"Release tarball  : releases/{tb_name} "
            f"({int(info['size']) / (1024 * 1024):.2f} MiB, sha256={info['sha256']})"
        )
    print(f"Downloads JSON   : python-downloads.json ({len(downloads_data)} entry, SHA-256 verified)")
    print(f"Total staged     : {(total_wheel_bytes + total_release_bytes) / (1024 * 1024):.2f} MiB")

    worker_dir = RELEASE_DIR / "worker"
    print("\n=== One-Line Cloudflare R2 + Workers Deploy Commands ===")
    print(f"# 1. Sync staged bucket to Cloudflare R2 (immutable blobs + fresh simple/ metadata):")
    print(
        f"rclone sync --copy-links --transfers 8 --checkers 16 --fast-list "
        f"{out_dir} {args.rclone_remote}:{args.bucket}"
    )
    print(f"# 2. Deploy Cloudflare Worker fronting R2:")
    print(f"(cd {worker_dir} && npx wrangler deploy)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
