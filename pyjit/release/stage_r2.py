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
  - runtime-manifest.json              (runtime identity manifest bound to all staged wheels)
  - manifest.json                      (inventory, release metadata & tier0.toml allowlist)

Fail-closed validation guarantees:
  - Requires `runtime-manifest.json` matching the staged standalone tarball (SHA-256 + ELF audit).
  - Refuses to stage ANY wheel without a valid `.stamp.json` matching `runtime-manifest.json`
    (`runtime_commit` + `headers_tree_sha256` + `soabi` + `wheel_sha256`) and `releasable == true`
    (all ordered stage proofs: built -> repaired -> abi_verified -> elf_verified -> smoke_verified).
  - Validates every SHA-256 digest across manifest.json, PEP 691 index.json, and PEP 503 index.html.
  - Audits every ELF in the standalone tarball and every staged wheel via the shared fail-closed
    `elf_audit` module (`GLIBC <= 2.34`).

Stdlib only; executable standalone script.
"""

from __future__ import annotations

import argparse
import errno
import json
import os
import shutil
import sys
from pathlib import Path

RELEASE_DIR = Path(__file__).resolve().parent
if str(RELEASE_DIR) not in sys.path:
    sys.path.insert(0, str(RELEASE_DIR))

import elf_audit  # noqa: E402
import gen_static_index  # noqa: E402
import runtime_manifest  # noqa: E402

BUILD_BASE = Path("/home/power/code/cpython/.worktrees/python-boil-the-ocean/build")
DEFAULT_WHEELHOUSE = BUILD_BASE / "ports-wheelhouse-manylinux"
DEFAULT_RELEASE_DIST = BUILD_BASE / "release-dist"
DEFAULT_OUTPUT_DIR = DEFAULT_RELEASE_DIST / "r2-staging"
DEFAULT_TIER0_CONFIG = RELEASE_DIR.parent / "ports" / "tier0.toml"
DEFAULT_ORIGIN = "https://pypi.python-jit.dev"
DEFAULT_BUCKET = "python-jit-pypi"
DEFAULT_RCLONE_REMOTE = "r2"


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


def load_verified_stamp_index(
    wheelhouse: Path,
    rt_manifest: dict[str, object],
) -> dict[str, tuple[Path, dict[str, object]]]:
    """Load and strictly parse every `.stamp.json` under `<wheelhouse>/.stamps/`."""
    stamps_dir = wheelhouse / ".stamps"
    if not stamps_dir.is_dir():
        raise SystemExit(f"Wheelhouse stamps directory not found: {stamps_dir}")

    by_wheel: dict[str, tuple[Path, dict[str, object]]] = {}
    stamp_files = sorted(stamps_dir.glob("*.stamp.json"))
    if not stamp_files:
        raise SystemExit(f"No .stamp.json files found in {stamps_dir}")

    for sf in stamp_files:
        try:
            sdata = json.loads(sf.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            raise SystemExit(f"Malformed wheel stamp {sf}: {exc}") from exc
        if not isinstance(sdata, dict) or not sdata.get("wheel"):
            raise SystemExit(f"Wheel stamp {sf} missing 'wheel' field")
        wname = str(sdata["wheel"])
        if wname in by_wheel:
            raise SystemExit(f"Duplicate .stamp.json entries referencing wheel {wname}: {by_wheel[wname][0].name} and {sf.name}")
        by_wheel[wname] = (sf, sdata)
    return by_wheel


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
        help=f"Directory containing standalone tarball, python-downloads.json & runtime-manifest.json (default: {DEFAULT_RELEASE_DIST})",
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
        "--runtime-manifest",
        type=Path,
        default=None,
        help=f"Explicit runtime-manifest.json path (default: <release-dist>/{runtime_manifest.RUNTIME_MANIFEST_FILENAME})",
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
        help="Maximum allowed GLIBC symbol version in staged tarball and wheels (default: 2.34)",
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

    rt_manifest_src = (
        args.runtime_manifest.resolve()
        if args.runtime_manifest is not None
        else (release_dist / runtime_manifest.RUNTIME_MANIFEST_FILENAME).resolve()
    )
    rt_manifest = runtime_manifest.load_runtime_manifest(rt_manifest_src)

    # Pre-flight: validate every wheel in wheelhouse has a releasable stamp matching runtime-manifest.json
    # BEFORE writing/modifying r2-staging/.
    stamp_index = load_verified_stamp_index(wheelhouse, rt_manifest)
    source_wheels = sorted(wheelhouse.glob("*.whl"))
    if not source_wheels:
        raise SystemExit(f"No .whl files found in {wheelhouse}")

    preflight_errors: list[str] = []
    for src_whl in source_wheels:
        entry = stamp_index.get(src_whl.name)
        if entry is None:
            preflight_errors.append(f"{src_whl.name}: missing .stamp.json")
            continue
        sf, _ = entry
        try:
            whl_sha = runtime_manifest.sha256_file(src_whl)
            runtime_manifest.validate_wheel_stamp(
                sf,
                runtime_manifest=rt_manifest,
                expected_wheel_sha256=whl_sha,
            )
        except Exception as exc:
            preflight_errors.append(f"{src_whl.name}: {exc}")

    if preflight_errors:
        detail = "\n  - ".join(preflight_errors)
        raise SystemExit(
            f"Refusing to stage R2: {len(preflight_errors)} wheel(s) failed runtime-manifest / stage verification:\n"
            f"  - {detail}"
        )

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
        extra_assets=[*tarballs, downloads_src, rt_manifest_src],
    )

    # 3. Hardlink/copy wheelhouse/*.whl into r2-staging/packages/ and prune stale wheels.
    packages_dir = out_dir / "packages"
    packages_dir.mkdir(parents=True, exist_ok=True)
    expected_wheels: set[str] = set()
    link_modes: dict[str, int] = {}
    for src_whl in source_wheels:
        expected_wheels.add(src_whl.name)
        mode = link_or_copy(src_whl, packages_dir / src_whl.name)
        link_modes[mode] = link_modes.get(mode, 0) + 1
    for existing in list(packages_dir.glob("*.whl")):
        if existing.name not in expected_wheels:
            existing.unlink()

    # 4. Hardlink/copy standalone runtime tarballs into r2-staging/releases/ and run fail-closed ELF audit.
    releases_dir = out_dir / "releases"
    releases_dir.mkdir(parents=True, exist_ok=True)
    staged_releases: dict[str, dict[str, object]] = {}
    expected_tarballs: set[str] = set()
    tarball_elf_total = 0
    for tb in tarballs:
        dst_tb = releases_dir / tb.name
        expected_tarballs.add(tb.name)
        link_or_copy(tb, dst_tb)
        tb_sha = runtime_manifest.sha256_file(dst_tb)
        tb_size = dst_tb.stat().st_size
        tb_audit = elf_audit.audit_tarball(dst_tb, max_glibc=args.max_glibc)
        tarball_elf_total += tb_audit.elf_count
        if tb.name == str(rt_manifest["tarball"]):
            if tb_sha.lower() != str(rt_manifest["tarball_sha256"]).lower():
                raise SystemExit(
                    f"Tarball SHA-256 mismatch vs runtime-manifest.json for {tb.name}: "
                    f"manifest={rt_manifest['tarball_sha256']} actual={tb_sha}"
                )
            if tb_audit.elf_count != int(rt_manifest["elf_count"]):
                raise SystemExit(
                    f"Tarball ELF count mismatch vs runtime-manifest.json for {tb.name}: "
                    f"manifest={rt_manifest['elf_count']} actual={tb_audit.elf_count}"
                )
        staged_releases[tb.name] = {
            "filename": tb.name,
            "url": f"{origin}/releases/{tb.name}",
            "sha256": tb_sha,
            "size": tb_size,
            "elf_count": tb_audit.elf_count,
            "max_glibc": tb_audit.max_glibc_label,
        }
    if str(rt_manifest["tarball"]) not in staged_releases:
        raise SystemExit(
            f"runtime-manifest.json references tarball '{rt_manifest['tarball']}', "
            f"which is not among staged releases: {sorted(staged_releases)}"
        )
    for existing in list(releases_dir.iterdir()):
        if existing.is_file() and existing.name not in expected_tarballs:
            existing.unlink()

    # 5. Stage python-downloads.json & runtime-manifest.json.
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
    shutil.copy2(rt_manifest_src, out_dir / runtime_manifest.RUNTIME_MANIFEST_FILENAME)

    # 6. Augment manifest.json with R2 origin, releases & runtime provenance metadata.
    manifest["origin"] = origin
    manifest["r2_bucket"] = args.bucket
    manifest["python_downloads_url"] = f"{origin}/python-downloads.json"
    manifest["runtime_manifest"] = {
        "runtime_commit": rt_manifest["runtime_commit"],
        "headers_tree_sha256": rt_manifest["headers_tree_sha256"],
        "python_bin_sha256": rt_manifest["python_bin_sha256"],
        "soabi": rt_manifest["soabi"],
        "ext_suffix": rt_manifest["ext_suffix"],
        "glibc_max": rt_manifest["glibc_max"],
        "elf_count": rt_manifest["elf_count"],
    }
    manifest["releases"] = list(staged_releases.values())
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    # 7. Validate every staged wheel's SHA-256 (manifest + PEP 691 + PEP 503), ABI, stamp & fail-closed ELF audit.
    root_json = json.loads((simple_dir / "index.json").read_text(encoding="utf-8"))
    root_projects = {p["name"] for p in root_json.get("projects", [])}
    manifest_packages: dict[str, dict[str, object]] = manifest["packages"]  # type: ignore[assignment]
    if root_projects != set(manifest_packages.keys()):
        raise SystemExit("simple/index.json projects do not match manifest.json packages")

    total_wheels = 0
    total_elfs = 0
    total_wheel_bytes = 0
    highest_glibc: str | None = None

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

            actual_sha = runtime_manifest.sha256_file(staged_whl)
            if actual_sha != expected_sha:
                raise SystemExit(
                    f"SHA-256 mismatch for {fname}: manifest={expected_sha} actual={actual_sha}"
                )
            jfile = json_by_file.get(fname)
            if not jfile or jfile.get("hashes", {}).get("sha256") != actual_sha:
                raise SystemExit(f"PEP 691 index.json SHA-256 mismatch for {norm_pkg}/{fname}")
            if f"#sha256={actual_sha}" not in pkg_html:
                raise SystemExit(f"PEP 503 index.html missing SHA-256 fragment for {norm_pkg}/{fname}")

            runtime_manifest.verify_wheel_abi(
                staged_whl,
                soabi=str(rt_manifest["soabi"]),
                ext_suffix=str(rt_manifest["ext_suffix"]),
            )
            whl_audit = elf_audit.audit_wheel(staged_whl, max_glibc=args.max_glibc)
            total_elfs += whl_audit.elf_count
            if whl_audit.max_glibc is not None:
                if highest_glibc is None or elf_audit.parse_glibc_version(
                    whl_audit.max_glibc
                ) > elf_audit.parse_glibc_version(highest_glibc):
                    highest_glibc = whl_audit.max_glibc

            total_wheels += 1
            total_wheel_bytes += staged_whl.stat().st_size

    # 8. Print verification summary + exact deploy commands.
    total_release_bytes = sum(int(r["size"]) for r in staged_releases.values())
    print("=== Cloudflare R2 Staging Summary ===")
    print(f"Staging dir      : {out_dir}")
    print(f"Public origin    : {origin}")
    print(
        f"Runtime manifest : commit={rt_manifest['runtime_commit']}, "
        f"soabi={rt_manifest['soabi']}, headers={str(rt_manifest['headers_tree_sha256'])[:12]}..."
    )
    print(f"Packages         : {len(manifest_packages)} (tier0 allowlist: {len(manifest['tier0_allowlist'])})")
    print(
        f"Wheels verified  : {total_wheels}/{len(expected_wheels)} "
        f"({total_wheel_bytes / (1024 * 1024):.2f} MiB, link modes: {link_modes})"
    )
    print(
        f"GLIBC audit      : PASS ({tarball_elf_total} tarball ELFs + {total_elfs} wheel ELFs audited, "
        f"max={f'GLIBC_{highest_glibc}' if highest_glibc else 'none'} <= GLIBC_{args.max_glibc})"
    )
    print(f"Stamp coverage   : {total_wheels}/{total_wheels} releasable & bound to {rt_manifest['runtime_commit']}")
    for tb_name, info in staged_releases.items():
        print(
            f"Release tarball  : releases/{tb_name} "
            f"({int(info['size']) / (1024 * 1024):.2f} MiB, {info['elf_count']} ELFs, "
            f"max={info['max_glibc']}, sha256={info['sha256']})"
        )
    print(f"Downloads JSON   : python-downloads.json ({len(downloads_data)} entry, SHA-256 verified)")
    print(f"Total staged     : {(total_wheel_bytes + total_release_bytes) / (1024 * 1024):.2f} MiB")

    worker_dir = RELEASE_DIR / "worker"
    print("\n=== One-Line Cloudflare R2 + Workers Deploy Commands ===")
    print("# 1. Sync staged bucket to Cloudflare R2 (immutable blobs + fresh simple/ metadata):")
    print(
        f"rclone sync --copy-links --transfers 8 --checkers 16 --fast-list "
        f"{out_dir} {args.rclone_remote}:{args.bucket}"
    )
    print("# 2. Deploy Cloudflare Worker fronting R2:")
    print(f"(cd {worker_dir} && npx wrangler deploy)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
