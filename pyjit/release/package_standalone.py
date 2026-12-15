#!/usr/bin/env python3
"""Package a PyJIT install prefix into a relocatable standalone tarball + uv manifest.

Produces a `python-build-standalone`-style `python/` archive (.tar.zst or .tar.gz),
audits `python3.16` and `lib-dynload/*.so` via `ldd` and `readelf -V` for host glibc
floor & non-glibc shared library dependencies, computes SHA-256, and emits a
`uv`-compatible `python-downloads.json` entry.

Stdlib only; executable standalone script.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from datetime import datetime, timezone
from pathlib import Path

RELEASE_DIR = Path(__file__).resolve().parent
DEFAULT_PREFIX = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix"
)
DEFAULT_OUTPUT_DIR = RELEASE_DIR / "dist-standalone"
DEFAULT_BASE_URL = "https://releases.pyjit.dev"

GLIBC_BASELINE_LIBS = frozenset(
    {
        "libc.so.6",
        "libm.so.6",
        "libpthread.so.2",
        "libdl.so.2",
        "librt.so.1",
        "libutil.so.1",
        "libresolv.so.2",
        "libanl.so.1",
        "libnsl.so.1",
        "libgcc_s.so.1",
        "ld-linux-x86-64.so.2",
        "linux-vdso.so.1",
    }
)

_LDD_LINE_RE = re.compile(r"^\s*(\S+)\s*=>\s*(.+?)\s*(?:\(0x[0-9a-fA-F]+\))?\s*$")
_LDD_DIRECT_RE = re.compile(r"^\s*(/\S+)\s*\(0x[0-9a-fA-F]+\)\s*$")
_GLIBC_VER_RE = re.compile(r"GLIBC_(\d+)\.(\d+)(?:\.(\d+))?")


def find_python_exe(prefix: Path) -> Path:
    for rel in ("bin/python3.16", "bin/python3"):
        cand = prefix / rel
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    raise FileNotFoundError(f"Could not find bin/python3.16 or bin/python3 under {prefix}")


def probe_runtime(python_exe: Path) -> dict[str, object]:
    """Query version, SOABI, architecture, and git info from the PyJIT binary."""
    code = (
        "import json, platform, sys, sysconfig; "
        "vi = sys.version_info; "
        "print(json.dumps({"
        "'major': vi.major, 'minor': vi.minor, 'patch': vi.micro, "
        "'releaselevel': vi.releaselevel, 'serial': vi.serial, "
        "'version': sys.version, "
        "'_git': list(getattr(sys, '_git', ())), "
        "'soabi': sysconfig.get_config_var('SOABI'), "
        "'ext_suffix': sysconfig.get_config_var('EXT_SUFFIX'), "
        "'machine': platform.machine()"
        "}))"
    )
    out = subprocess.check_output([str(python_exe), "-c", code], text=True)
    return json.loads(out.strip())


def format_prerelease(level: str, serial: int) -> str:
    if level == "alpha":
        return f"a{serial}"
    if level == "beta":
        return f"b{serial}"
    if level == "candidate":
        return f"rc{serial}"
    return ""


def _parse_ver_tuple(ver_str: str) -> tuple[int, ...]:
    return tuple(int(p) for p in ver_str.split("."))


def _max_glibc_for_elf(elf_path: Path) -> str | None:
    readelf = shutil.which("readelf")
    if not readelf:
        return None
    res = subprocess.run(
        [readelf, "-V", str(elf_path)],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode != 0:
        return None
    versions = set()
    for m in _GLIBC_VER_RE.finditer(res.stdout):
        ver = f"{m.group(1)}.{m.group(2)}" + (f".{m.group(3)}" if m.group(3) else "")
        versions.add(ver)
    if not versions:
        return None
    return max(versions, key=_parse_ver_tuple)


def audit_prefix_elfs(prefix: Path, python_exe: Path, minor: int) -> dict[str, object]:
    """Run `ldd` and `readelf -V` across python binary and lib-dynload/*.so."""
    dynload_dir = prefix / "lib" / f"python3.{minor}" / "lib-dynload"
    targets = [python_exe]
    if dynload_dir.is_dir():
        targets.extend(sorted(dynload_dir.glob("*.so")))

    ldd_bin = shutil.which("ldd")
    if not ldd_bin:
        raise RuntimeError("`ldd` binary not found in PATH")

    glibc_libs: set[str] = set()
    external_libs: dict[str, str] = {}
    missing_libs: dict[str, list[str]] = {}
    max_glibc: str | None = None
    max_glibc_owner: str | None = None

    for target in targets:
        res = subprocess.run([ldd_bin, str(target)], capture_output=True, text=True, check=False)
        if res.returncode != 0:
            continue
        for line in res.stdout.splitlines():
            m = _LDD_LINE_RE.match(line)
            if m:
                soname, rhs = m.group(1), m.group(2).strip()
                if rhs == "not found":
                    missing_libs.setdefault(target.name, []).append(soname)
                elif soname in GLIBC_BASELINE_LIBS:
                    glibc_libs.add(soname)
                else:
                    external_libs.setdefault(soname, rhs)
                continue
            dm = _LDD_DIRECT_RE.match(line)
            if dm:
                lib_name = Path(dm.group(1)).name
                if lib_name in GLIBC_BASELINE_LIBS:
                    glibc_libs.add(lib_name)

        elf_glibc = _max_glibc_for_elf(target)
        if elf_glibc and (
            max_glibc is None or _parse_ver_tuple(elf_glibc) > _parse_ver_tuple(max_glibc)
        ):
            max_glibc = elf_glibc
            max_glibc_owner = target.name

    return {
        "audited_elf_count": len(targets),
        "dynload_dir": str(dynload_dir),
        "glibc_floor": f"GLIBC_{max_glibc}" if max_glibc else None,
        "glibc_floor_binary": max_glibc_owner,
        "glibc_baseline_libs": sorted(glibc_libs),
        "external_libs": dict(sorted(external_libs.items())),
        "missing_libs": missing_libs,
    }


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def _strip_elfs(root: Path) -> int:
    strip_bin = shutil.which("strip")
    if not strip_bin:
        return 0
    count = 0
    for path in root.rglob("*"):
        if not path.is_file() or path.is_symlink():
            continue
        try:
            with path.open("rb") as f:
                if f.read(4) != b"\x7fELF":
                    continue
        except OSError:
            continue
        res = subprocess.run([strip_bin, "--strip-unneeded", str(path)], check=False)
        if res.returncode == 0:
            count += 1
    return count


def _bundle_external_libs(
    python_root: Path,
    minor: int,
    external_libs: dict[str, str],
) -> list[str]:
    patchelf = shutil.which("patchelf")
    if not patchelf:
        raise RuntimeError("--bundle-libs requires `patchelf` in PATH")
    lib_dir = python_root / "lib"
    lib_dir.mkdir(parents=True, exist_ok=True)
    copied: list[str] = []
    for soname, src_str in external_libs.items():
        src = Path(src_str)
        if not src.is_file():
            continue
        dst = lib_dir / soname
        shutil.copy2(src.resolve(), dst)
        copied.append(soname)

    for bin_name in ("python3.16", "python3"):
        cand = python_root / "bin" / bin_name
        if cand.is_file() and not cand.is_symlink():
            subprocess.run([patchelf, "--set-rpath", "$ORIGIN/../lib", str(cand)], check=True)

    dynload_dir = python_root / "lib" / f"python3.{minor}" / "lib-dynload"
    if dynload_dir.is_dir():
        for so in dynload_dir.glob("*.so"):
            subprocess.run([patchelf, "--set-rpath", "$ORIGIN/../..", str(so)], check=True)
    return copied


def _create_archive(stage_parent: Path, archive_path: Path, fmt: str) -> None:
    archive_path.parent.mkdir(parents=True, exist_ok=True)
    if fmt == "tar.zst":
        tar_bin = shutil.which("tar")
        zstd_bin = shutil.which("zstd")
        if not tar_bin or not zstd_bin:
            raise RuntimeError("Creating .tar.zst requires `tar` and `zstd` in PATH")
        subprocess.run(
            [
                tar_bin,
                "--sort=name",
                "--owner=0",
                "--group=0",
                "--numeric-owner",
                "-I",
                "zstd -19 -T0",
                "-cf",
                str(archive_path),
                "-C",
                str(stage_parent),
                "python",
            ],
            check=True,
        )
        return
    if fmt == "tar.gz":
        with tarfile.open(archive_path, "w:gz") as tf:
            tf.add(stage_parent / "python", arcname="python")
        return
    raise ValueError(f"Unsupported archive format: {fmt}")


def build_uv_manifest_entry(
    runtime: dict[str, object],
    *,
    build_tag: str,
    archive_name: str,
    base_url: str,
    sha256_hex: str | None,
) -> dict[str, object]:
    """Build a `uv python install --python-downloads-json-url` manifest dictionary."""
    major = int(runtime["major"])
    minor = int(runtime["minor"])
    patch = int(runtime["patch"])
    prerelease = format_prerelease(str(runtime["releaselevel"]), int(runtime["serial"]))
    machine = str(runtime["machine"]) or "x86_64"
    ver_str = f"{major}.{minor}.{patch}{prerelease}"
    key = f"cpython-{ver_str}-linux-{machine}-gnu"
    clean_base = base_url.rstrip("/")

    return {
        key: {
            "name": "cpython",
            "major": major,
            "minor": minor,
            "patch": patch,
            "prerelease": prerelease,
            "build": build_tag,
            "os": "linux",
            "libc": "gnu",
            "arch": {
                "family": machine,
                "variant": None,
            },
            "variant": None,
            "url": f"{clean_base}/{archive_name}",
            "sha256": sha256_hex,
        }
    }


def print_audit_report(runtime: dict[str, object], audit: dict[str, object]) -> None:
    print(f"Runtime          : {runtime['version']}")
    print(f"SOABI            : {runtime['soabi']}")
    print(f"Audited ELFs     : {audit['audited_elf_count']} (python + lib-dynload/*.so)")
    print(
        f"Host glibc floor : {audit['glibc_floor'] or 'unknown'} "
        f"(highest symbol in {audit['glibc_floor_binary']})"
    )
    ext = audit["external_libs"]
    print(f"Non-glibc libs   : {len(ext)}")
    for soname, resolved in ext.items():  # type: ignore[union-attr]
        print(f"  - {soname} -> {resolved}")
    if audit["missing_libs"]:
        print(f"MISSING libs     : {json.dumps(audit['missing_libs'])}")


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    default_fmt = "tar.zst" if shutil.which("zstd") else "tar.gz"
    parser = argparse.ArgumentParser(
        description="Package a PyJIT prefix into a relocatable tarball + uv python-downloads.json."
    )
    parser.add_argument(
        "--prefix",
        type=Path,
        default=DEFAULT_PREFIX,
        help=f"PyJIT install prefix (default: {DEFAULT_PREFIX})",
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=DEFAULT_OUTPUT_DIR,
        help=f"Directory for packaged archive and python-downloads.json (default: {DEFAULT_OUTPUT_DIR})",
    )
    parser.add_argument(
        "--manifest-out",
        type=Path,
        default=None,
        help="Optional explicit path for python-downloads.json (default: <output-dir>/python-downloads.json)",
    )
    parser.add_argument(
        "--format",
        choices=("tar.zst", "tar.gz"),
        default=default_fmt,
        help=f"Archive format (default: {default_fmt})",
    )
    parser.add_argument(
        "--base-url",
        default=DEFAULT_BASE_URL,
        help=f"Base download URL for python-downloads.json (default: {DEFAULT_BASE_URL})",
    )
    parser.add_argument(
        "--build-tag",
        default=datetime.now(timezone.utc).strftime("%Y%m%d"),
        help="Build date/tag included in archive filename & manifest (default: UTC YYYYMMDD)",
    )
    parser.add_argument(
        "--bundle-libs",
        action="store_true",
        help="Bundle non-glibc shared libraries into python/lib and patch RPATH via patchelf",
    )
    parser.add_argument(
        "--keep-tests",
        action="store_true",
        help="Keep Lib/test directories in the archive instead of stripping them",
    )
    parser.add_argument(
        "--no-strip",
        action="store_true",
        help="Do not run strip --strip-unneeded on ELF binaries",
    )
    parser.add_argument(
        "--manifest-only",
        action="store_true",
        help="Run audit and emit python-downloads.json without creating the tarball",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Run audit and print python-downloads.json without writing any files",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    if not args.prefix.is_dir():
        raise SystemExit(f"Prefix directory does not exist: {args.prefix}")

    python_exe = find_python_exe(args.prefix)
    runtime = probe_runtime(python_exe)
    minor = int(runtime["minor"])
    audit = audit_prefix_elfs(args.prefix, python_exe, minor)
    print_audit_report(runtime, audit)

    major = int(runtime["major"])
    patch = int(runtime["patch"])
    prerelease = format_prerelease(str(runtime["releaselevel"]), int(runtime["serial"]))
    machine = str(runtime["machine"]) or "x86_64"
    ver_str = f"{major}.{minor}.{patch}{prerelease}"
    variant = "install_only_stripped" if not args.no_strip else "install_only"
    archive_name = (
        f"pyjit-{ver_str}+{args.build_tag}-{machine}-unknown-linux-gnu-{variant}.{args.format}"
    )
    archive_path = args.output_dir / archive_name

    sha256_hex: str | None = None
    if args.dry_run or args.manifest_only:
        if archive_path.is_file():
            sha256_hex = sha256_file(archive_path)
    else:
        with tempfile.TemporaryDirectory(prefix="pyjit-pkg-") as tmp_str:
            stage_parent = Path(tmp_str)
            stage_python = stage_parent / "python"
            shutil.copytree(args.prefix, stage_python, symlinks=True)

            if not args.keep_tests:
                for rel_test in (
                    f"lib/python3.{minor}/test",
                    f"lib/python3.{minor}/idlelib/idle_test",
                    f"lib/python3.{minor}/tkinter/test",
                ):
                    p = stage_python / rel_test
                    if p.is_dir():
                        shutil.rmtree(p)

            if args.bundle_libs and audit["external_libs"]:
                bundled = _bundle_external_libs(
                    stage_python, minor, audit["external_libs"]  # type: ignore[arg-type]
                )
                print(f"Bundled libs     : {len(bundled)}")

            if not args.no_strip:
                stripped = _strip_elfs(stage_python)
                print(f"Stripped ELFs    : {stripped}")

            _create_archive(stage_parent, archive_path, args.format)
            sha256_hex = sha256_file(archive_path)
            size_mib = archive_path.stat().st_size / (1024 * 1024)
            print(f"Archive          : {archive_path} ({size_mib:.2f} MiB)")
            print(f"SHA-256          : {sha256_hex}")

    manifest = build_uv_manifest_entry(
        runtime,
        build_tag=args.build_tag,
        archive_name=archive_name,
        base_url=args.base_url,
        sha256_hex=sha256_hex,
    )
    manifest_json = json.dumps(manifest, indent=2) + "\n"

    if args.dry_run:
        print("\n[dry-run] python-downloads.json:")
        print(manifest_json, end="")
        return 0

    manifest_path = args.manifest_out or (args.output_dir / "python-downloads.json")
    manifest_path.parent.mkdir(parents=True, exist_ok=True)
    manifest_path.write_text(manifest_json, encoding="utf-8")
    print(f"Manifest         : {manifest_path}")
    if args.manifest_only:
        print(manifest_json, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
