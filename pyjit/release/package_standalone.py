#!/usr/bin/env python3
"""Package a python-jit (PyJIT) install prefix into a relocatable standalone tarball + manifests.

Produces a `python-build-standalone`-style `python/` archive (.tar.zst or .tar.gz),
audits `python3.16`, `lib-dynload/*.so`, and any bundled shared libraries via the
shared fail-closed `elf_audit` module (`ldd` + `readelf -h -V`), enforces `--max-glibc`
(e.g. `--max-glibc 2.34` for manylinux_2_34), bundles non-glibc shared libraries with
`patchelf` (`$ORIGIN/../lib`), computes SHA-256, and emits both `python-downloads.json`
and `runtime-manifest.json`.

Stdlib only; executable standalone script.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.parse
from datetime import datetime, timezone
from pathlib import Path

RELEASE_DIR = Path(__file__).resolve().parent
if str(RELEASE_DIR) not in sys.path:
    sys.path.insert(0, str(RELEASE_DIR))

import elf_audit  # noqa: E402
import runtime_manifest  # noqa: E402

DEFAULT_PREFIX = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-manylinux-prefix"
)
DEFAULT_OUTPUT_DIR = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/release-dist"
)
DEFAULT_GITHUB_RELEASE = "rjpower/cpython@python-jit-v0.1.0"
DEFAULT_BASE_URL = "https://pypi.python-jit.dev/releases"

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


def format_prerelease(level: str, serial: int) -> str:
    if level == "alpha":
        return f"a{serial}"
    if level == "beta":
        return f"b{serial}"
    if level == "candidate":
        return f"rc{serial}"
    return ""


def audit_prefix_elfs(prefix: Path, python_exe: Path, minor: int) -> dict[str, object]:
    """Fail-closed `ldd` (recursive across non-glibc deps) + `elf_audit` across python + lib-dynload/*.so."""
    dynload_dir = prefix / "lib" / f"python3.{minor}" / "lib-dynload"
    targets = [python_exe]
    if dynload_dir.is_dir():
        targets.extend(sorted(dynload_dir.glob("*.so")))

    glibc_libs: set[str] = set()
    external_libs: dict[str, str] = {}
    missing_libs: dict[str, list[str]] = {}
    per_elf_glibc: dict[str, str] = {}
    max_glibc: str | None = None
    max_glibc_owner: str | None = None

    for target in targets:
        g_libs, e_libs, m_libs = elf_audit.inspect_ldd_deps(
            target, baseline_libs=GLIBC_BASELINE_LIBS
        )
        glibc_libs.update(g_libs)
        for soname, resolved in e_libs.items():
            external_libs.setdefault(soname, resolved)
        if m_libs:
            missing_libs[target.name] = m_libs

        elf_rec = elf_audit.audit_elf_file(target, rel_path=target.name)
        if elf_rec.max_glibc:
            per_elf_glibc[target.name] = elf_rec.max_glibc
            if max_glibc is None or elf_audit.parse_glibc_version(
                elf_rec.max_glibc
            ) > elf_audit.parse_glibc_version(max_glibc):
                max_glibc = elf_rec.max_glibc
                max_glibc_owner = target.name

    # Recursively discover transitive non-glibc dependencies of external libs.
    queue = list(external_libs.items())
    seen: set[str] = set(external_libs.keys())
    while queue:
        soname, resolved_str = queue.pop(0)
        lib_path = Path(resolved_str)
        if not lib_path.is_file():
            missing_libs.setdefault(soname, []).append(resolved_str)
            continue
        g_libs, sub_ext, m_libs = elf_audit.inspect_ldd_deps(
            lib_path, baseline_libs=GLIBC_BASELINE_LIBS
        )
        glibc_libs.update(g_libs)
        if m_libs:
            missing_libs[soname] = m_libs
        for sub_soname, sub_resolved in sub_ext.items():
            if sub_soname not in seen:
                seen.add(sub_soname)
                external_libs[sub_soname] = sub_resolved
                queue.append((sub_soname, sub_resolved))

    if missing_libs:
        raise elf_audit.ElfAuditError(
            f"Unresolved shared-library dependencies in prefix {prefix}: {json.dumps(missing_libs)}"
        )

    return {
        "audited_elf_count": len(targets),
        "dynload_dir": str(dynload_dir),
        "glibc_floor": f"GLIBC_{max_glibc}" if max_glibc else "none",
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
    limit = elf_audit.parse_glibc_version(max_glibc)
    violations: list[tuple[str, str]] = []
    for name, ver in sorted(elf_versions.items()):
        if elf_audit.parse_glibc_version(ver) > limit:
            violations.append((name, ver))
    return violations


def _strip_elfs(root: Path) -> int:
    strip_bin = shutil.which("strip")
    if not strip_bin:
        return 0
    count = 0
    for path in sorted(root.rglob("*")):
        if not path.is_file() or path.is_symlink():
            continue
        with path.open("rb") as f:
            if f.read(4) != b"\x7fELF":
                continue
        subprocess.run([strip_bin, "--strip-unneeded", str(path)], check=True, timeout=60)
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
            raise FileNotFoundError(f"Bundled shared library source missing: {soname} -> {src}")
        dst = lib_dir / soname
        shutil.copy2(src.resolve(), dst)
        dst.chmod(0o755)
        # Set $ORIGIN RPATH on each bundled shared library so transitive deps resolve locally.
        subprocess.run([patchelf, "--set-rpath", "$ORIGIN", str(dst)], check=True, timeout=30)
        copied.append(soname)

    for bin_name in (f"python3.{minor}", "python3"):
        cand = python_root / "bin" / bin_name
        if cand.is_file() and not cand.is_symlink():
            subprocess.run([patchelf, "--set-rpath", "$ORIGIN/../lib", str(cand)], check=True, timeout=30)

    dynload_dir = python_root / "lib" / f"python3.{minor}" / "lib-dynload"
    if dynload_dir.is_dir():
        for so in sorted(dynload_dir.glob("*.so")):
            subprocess.run([patchelf, "--set-rpath", "$ORIGIN/../..", str(so)], check=True, timeout=30)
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
            timeout=300,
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
    print(f"Git              : {runtime.get('_git')}")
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


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    default_fmt = "tar.zst" if shutil.which("zstd") else "tar.gz"
    parser = argparse.ArgumentParser(
        description="Package a python-jit prefix into a relocatable manylinux tarball + uv & runtime manifests."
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
        help=f"Directory for packaged archive, python-downloads.json, and runtime-manifest.json (default: {DEFAULT_OUTPUT_DIR})",
    )
    parser.add_argument(
        "--manifest-out",
        type=Path,
        default=None,
        help="Optional explicit path for python-downloads.json (default: <output-dir>/python-downloads.json)",
    )
    parser.add_argument(
        "--runtime-manifest-out",
        type=Path,
        default=None,
        help=f"Optional explicit path for {runtime_manifest.RUNTIME_MANIFEST_FILENAME} (default: <output-dir>/{runtime_manifest.RUNTIME_MANIFEST_FILENAME})",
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
        help="Run audit and emit manifests without creating the tarball",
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
    runtime = runtime_manifest.probe_runtime(python_exe)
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
    tarball_size: int | None = None
    bundled: list[str] = []
    staged_elf_count: int = int(audit["audited_elf_count"])
    staged_glibc_max: str = str(audit["glibc_floor"] or "none")
    packaged_python_bin_sha256: str | None = None

    if args.dry_run or args.manifest_only:
        if archive_path.is_file():
            sha256_hex = runtime_manifest.sha256_file(archive_path)
            tarball_size = archive_path.stat().st_size
            tb_audit = elf_audit.audit_tarball(archive_path, max_glibc=args.max_glibc)
            staged_elf_count = tb_audit.elf_count
            staged_glibc_max = tb_audit.max_glibc_label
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

            if not args.no_strip:
                stripped = _strip_elfs(stage_python)
                print(f"Stripped ELFs    : {stripped}")

            # Final fail-closed ELF & GLIBC audit on the exact staged tree (after bundling & stripping).
            staged_audit = elf_audit.audit_directory(
                stage_python,
                source_label=archive_name,
                max_glibc=args.max_glibc,
            )
            staged_elf_count = staged_audit.elf_count
            staged_glibc_max = staged_audit.max_glibc_label
            print(
                f"Staged GLIBC chk : PASS ({staged_elf_count} total ELFs, "
                f"max {staged_glibc_max}"
                + (f" <= GLIBC_{args.max_glibc})" if args.max_glibc else ")")
            )

            staged_py_bin = find_python_exe(stage_python)
            packaged_python_bin_sha256 = runtime_manifest.sha256_file(staged_py_bin)

            _create_archive(stage_parent, archive_path, args.format)
            sha256_hex = runtime_manifest.sha256_file(archive_path)
            tarball_size = archive_path.stat().st_size
            size_mib = tarball_size / (1024 * 1024)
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

    if sha256_hex is not None and tarball_size is not None:
        rt_manifest = runtime_manifest.build_runtime_manifest(
            prefix=args.prefix,
            python_exe=python_exe,
            runtime=runtime,
            tarball_name=archive_name,
            tarball_sha256=sha256_hex,
            tarball_size=tarball_size,
            glibc_max=staged_glibc_max,
            glibc_limit=args.max_glibc,
            elf_count=staged_elf_count,
            bundled_libs=bundled,
            packaged_python_bin_sha256=packaged_python_bin_sha256,
        )
        rt_manifest_path = args.runtime_manifest_out or (
            args.output_dir / runtime_manifest.RUNTIME_MANIFEST_FILENAME
        )
        rt_manifest_path.parent.mkdir(parents=True, exist_ok=True)
        rt_manifest_path.write_text(json.dumps(rt_manifest, indent=2) + "\n", encoding="utf-8")
        print(f"Runtime manifest : {rt_manifest_path} (commit={rt_manifest['runtime_commit']}, headers={str(rt_manifest['headers_tree_sha256'])[:12]}...)")

    if args.manifest_only:
        print(manifest_json, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
