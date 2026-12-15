#!/usr/bin/env python3
"""Package a python-jit (PyJIT) install prefix into a relocatable standalone tarball + uv manifest.

Produces a `python-build-standalone`-style `python/` archive (.tar.zst or .tar.gz),
audits `python3.16`, `lib-dynload/*.so`, and any bundled shared libraries via `ldd`
and `readelf -V` for host glibc floor & non-glibc dependencies, enforces `--max-glibc`
(e.g. `--max-glibc 2.34` for manylinux_2_34), bundles non-glibc shared libraries with
`patchelf` (`$ORIGIN/../lib`), computes SHA-256, and emits a `uv`-compatible
`python-downloads.json` pointing at GitHub Releases.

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
import urllib.parse
from datetime import datetime, timezone
from pathlib import Path

RELEASE_DIR = Path(__file__).resolve().parent
DEFAULT_PREFIX = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-manylinux-prefix"
)
DEFAULT_OUTPUT_DIR = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/release-dist"
)
DEFAULT_GITHUB_RELEASE = "rjpower/cpython@python-jit-v0.1.0"
DEFAULT_BASE_URL = "https://github.com/rjpower/cpython/releases/download/python-jit-v0.1.0"

# Standard manylinux/glibc baseline libraries provided by every target Linux distro.
GLIBC_BASELINE_LIBS = frozenset(
    {
        "libc.so.6",
        "libm.so.6",
        "libpthread.so.0",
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


def parse_github_release_base(spec: str) -> str:
    """Parse `owner/repo@tag` into GitHub Releases download base URL."""
    if "@" not in spec:
        raise ValueError(f"Invalid --github-release '{spec}': expected 'owner/repo@tag'")
    repo_part, tag = spec.split("@", 1)
    parts = repo_part.split("/")
    if len(parts) != 2 or not parts[0] or not parts[1] or not tag:
        raise ValueError(f"Invalid --github-release '{spec}': expected 'owner/repo@tag'")
    owner, repo = parts
    return f"https://github.com/{owner}/{repo}/releases/download/{urllib.parse.quote(tag, safe='')}"


def find_python_exe(prefix: Path) -> Path:
    for rel in ("bin/python3.16", "bin/python3"):
        cand = prefix / rel
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    raise FileNotFoundError(f"Could not find bin/python3.16 or bin/python3 under {prefix}")


def probe_runtime(python_exe: Path) -> dict[str, object]:
    """Query version, SOABI, architecture, and git info from the python-jit binary."""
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
    clean = ver_str.strip()
    if clean.upper().startswith("GLIBC_"):
        clean = clean[6:]
    return tuple(int(p) for p in clean.split("."))


def _max_glibc_for_elf(elf_path: Path) -> str | None:
    readelf = shutil.which("readelf")
    if not readelf:
        raise RuntimeError("`readelf` binary not found in PATH (install binutils)")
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


def _ldd_deps(elf_path: Path, ldd_bin: str) -> tuple[set[str], dict[str, str], list[str]]:
    """Return (glibc_libs, external_libs{soname: path}, missing_sonames) for one ELF."""
    glibc_libs: set[str] = set()
    external_libs: dict[str, str] = {}
    missing: list[str] = []
    res = subprocess.run([ldd_bin, str(elf_path)], capture_output=True, text=True, check=False)
    if res.returncode != 0:
        return glibc_libs, external_libs, missing
    for line in res.stdout.splitlines():
        m = _LDD_LINE_RE.match(line)
        if m:
            soname, rhs = m.group(1), m.group(2).strip()
            if rhs == "not found":
                missing.append(soname)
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
    return glibc_libs, external_libs, missing


def audit_prefix_elfs(prefix: Path, python_exe: Path, minor: int) -> dict[str, object]:
    """Run `ldd` (recursively across non-glibc deps) and `readelf -V` across python + lib-dynload/*.so."""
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
    per_elf_glibc: dict[str, str] = {}
    max_glibc: str | None = None
    max_glibc_owner: str | None = None

    for target in targets:
        g_libs, e_libs, m_libs = _ldd_deps(target, ldd_bin)
        glibc_libs.update(g_libs)
        for soname, resolved in e_libs.items():
            external_libs.setdefault(soname, resolved)
        if m_libs:
            missing_libs[target.name] = m_libs

        elf_glibc = _max_glibc_for_elf(target)
        if elf_glibc:
            per_elf_glibc[target.name] = elf_glibc
            if max_glibc is None or _parse_ver_tuple(elf_glibc) > _parse_ver_tuple(max_glibc):
                max_glibc = elf_glibc
                max_glibc_owner = target.name

    # Recursively discover transitive non-glibc dependencies of external libs.
    queue = list(external_libs.items())
    seen: set[str] = set(external_libs.keys())
    while queue:
        soname, resolved_str = queue.pop(0)
        lib_path = Path(resolved_str)
        if not lib_path.is_file():
            continue
        g_libs, sub_ext, m_libs = _ldd_deps(lib_path, ldd_bin)
        glibc_libs.update(g_libs)
        if m_libs:
            missing_libs[soname] = m_libs
        for sub_soname, sub_resolved in sub_ext.items():
            if sub_soname not in seen:
                seen.add(sub_soname)
                external_libs[sub_soname] = sub_resolved
                queue.append((sub_soname, sub_resolved))

    return {
        "audited_elf_count": len(targets),
        "dynload_dir": str(dynload_dir),
        "glibc_floor": f"GLIBC_{max_glibc}" if max_glibc else None,
        "glibc_floor_version": max_glibc,
        "glibc_floor_binary": max_glibc_owner,
        "per_elf_glibc": per_elf_glibc,
        "glibc_baseline_libs": sorted(glibc_libs),
        "external_libs": dict(sorted(external_libs.items())),
        "missing_libs": missing_libs,
    }


def check_max_glibc(
    elf_versions: dict[str, str],
    max_glibc: str,
) -> list[tuple[str, str]]:
    """Return list of (elf_name, glibc_ver) violating `<= max_glibc`."""
    limit = _parse_ver_tuple(max_glibc)
    violations: list[tuple[str, str]] = []
    for name, ver in sorted(elf_versions.items()):
        if _parse_ver_tuple(ver) > limit:
            violations.append((name, ver))
    return violations


def audit_staged_elfs_glibc(stage_python: Path) -> dict[str, str]:
    """Check readelf -V GLIBC max version across ALL ELF files in a staged python/ tree."""
    results: dict[str, str] = {}
    for path in sorted(stage_python.rglob("*")):
        if not path.is_file() or path.is_symlink():
            continue
        try:
            with path.open("rb") as f:
                if f.read(4) != b"\x7fELF":
                    continue
        except OSError:
            continue
        ver = _max_glibc_for_elf(path)
        if ver:
            results[path.relative_to(stage_python).as_posix()] = ver
    return results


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
    for soname, src_str in sorted(external_libs.items()):
        src = Path(src_str)
        if not src.is_file():
            continue
        dst = lib_dir / soname
        shutil.copy2(src.resolve(), dst)
        dst.chmod(0o755)
        # Set $ORIGIN RPATH on each bundled shared library so transitive deps resolve locally.
        subprocess.run([patchelf, "--set-rpath", "$ORIGIN", str(dst)], check=True)
        copied.append(soname)

    for bin_name in (f"python3.{minor}", "python3"):
        cand = python_root / "bin" / bin_name
        if cand.is_file() and not cand.is_symlink():
            subprocess.run([patchelf, "--set-rpath", "$ORIGIN/../lib", str(cand)], check=True)

    dynload_dir = python_root / "lib" / f"python3.{minor}" / "lib-dynload"
    if dynload_dir.is_dir():
        for so in sorted(dynload_dir.glob("*.so")):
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
                "zstd -19 -T4",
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
        description="Package a python-jit prefix into a relocatable manylinux tarball + uv python-downloads.json."
    )
    parser.add_argument(
        "--prefix",
        type=Path,
        default=DEFAULT_PREFIX,
        help=f"python-jit install prefix (default: {DEFAULT_PREFIX})",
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
        "--github-release",
        default=None,
        metavar="OWNER/REPO@TAG",
        help=(
            f"GitHub Release target (e.g. {DEFAULT_GITHUB_RELEASE}). "
            "Sets --base-url to https://github.com/<owner>/<repo>/releases/download/<tag>."
        ),
    )
    parser.add_argument(
        "--base-url",
        default=None,
        help=f"Base download URL for python-downloads.json (default: {DEFAULT_BASE_URL})",
    )
    parser.add_argument(
        "--archive-name",
        default=None,
        help="Override archive filename (default: python-jit-<major>.<minor>-<arch>-manylinux_2_34.<format>)",
    )
    parser.add_argument(
        "--build-tag",
        default=datetime.now(timezone.utc).strftime("%Y%m%d"),
        help="Build date/tag recorded in python-downloads.json (default: UTC YYYYMMDD)",
    )
    parser.add_argument(
        "--max-glibc",
        default=None,
        metavar="VER",
        help="Fail with non-zero exit code if any ELF requires a GLIBC version above VER (e.g. 2.34)",
    )
    parser.add_argument(
        "--bundle-libs",
        action="store_true",
        help="Bundle non-glibc shared libraries (and transitive deps) into python/lib and patch RPATH via patchelf",
    )
    parser.add_argument(
        "--keep-tests",
        action="store_true",
        help="Keep Lib/test directories in the archive instead of stripping them",
    )
    parser.add_argument(
        "--keep-static-libpython",
        action="store_true",
        help="Keep libpython3.X.a static archives (omitted by default like python-build-standalone install_only_stripped)",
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

    base_url = args.base_url
    if base_url is None:
        if args.github_release:
            base_url = parse_github_release_base(args.github_release)
        else:
            base_url = DEFAULT_BASE_URL

    python_exe = find_python_exe(args.prefix)
    runtime = probe_runtime(python_exe)
    minor = int(runtime["minor"])
    audit = audit_prefix_elfs(args.prefix, python_exe, minor)
    print_audit_report(runtime, audit)

    if args.max_glibc:
        violations = check_max_glibc(
            audit["per_elf_glibc"],  # type: ignore[arg-type]
            args.max_glibc,
        )
        if violations:
            print(
                f"GLIBC floor check: FAIL (limit GLIBC_{args.max_glibc}, "
                f"{len(violations)} offending ELFs):",
                file=sys.stderr,
            )
            for name, ver in violations:
                print(f"  - {name}: requires GLIBC_{ver}", file=sys.stderr)
            return 2
        print(
            f"GLIBC floor check: PASS (all {audit['audited_elf_count']} prefix ELFs <= GLIBC_{args.max_glibc})"
        )

    major = int(runtime["major"])
    machine = str(runtime["machine"]) or "x86_64"
    archive_name = (
        args.archive_name
        or f"python-jit-{major}.{minor}-{machine}-manylinux_2_34.{args.format}"
    )
    archive_path = args.output_dir / archive_name

    sha256_hex: str | None = None
    if args.dry_run or args.manifest_only:
        if archive_path.is_file():
            sha256_hex = sha256_file(archive_path)
    else:
        with tempfile.TemporaryDirectory(prefix="python-jit-pkg-") as tmp_str:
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

            if not args.keep_static_libpython:
                for static_a in list((stage_python / "lib").glob("libpython*.a")) + list(
                    (stage_python / "lib" / f"python3.{minor}").glob("config-*/libpython*.a")
                ):
                    if static_a.is_file() or static_a.is_symlink():
                        static_a.unlink()

            if args.bundle_libs and audit["external_libs"]:
                bundled = _bundle_external_libs(
                    stage_python, minor, audit["external_libs"]  # type: ignore[arg-type]
                )
                print(f"Bundled libs     : {len(bundled)} ({', '.join(bundled)})")

            if args.max_glibc:
                staged_glibc = audit_staged_elfs_glibc(stage_python)
                staged_violations = check_max_glibc(staged_glibc, args.max_glibc)
                if staged_violations:
                    print(
                        f"Staged GLIBC check: FAIL (limit GLIBC_{args.max_glibc}, "
                        f"{len(staged_violations)} offending ELFs including bundled libs):",
                        file=sys.stderr,
                    )
                    for name, ver in staged_violations:
                        print(f"  - {name}: requires GLIBC_{ver}", file=sys.stderr)
                    return 2
                max_staged = max(staged_glibc.values(), key=_parse_ver_tuple) if staged_glibc else "none"
                print(
                    f"Staged GLIBC chk : PASS ({len(staged_glibc)} total ELFs, max GLIBC_{max_staged} <= GLIBC_{args.max_glibc})"
                )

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
        base_url=base_url,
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
