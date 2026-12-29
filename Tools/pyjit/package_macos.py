#!/usr/bin/env python3
"""Package a PyJIT macOS arm64 install prefix into a relocatable standalone tarball.

Produces `python-jit-3.16-macos-arm64.tar.gz` (a `python-build-standalone`-style
top-level `python/` archive), `<archive>.sha256`, and `python-downloads-macos-arm64.json`
(`uv`-compatible `cpython-3.16.0a1-macos-aarch64-none` entry).

Steps performed:
  1. Stage `<prefix>` into a temporary `python/` tree, stripping stdlib tests
     and static `libpython*.a` archives (unless overridden).
  2. Recursively trace `otool -L` starting from `bin/python3.16` and
     `lib/python3.16/lib-dynload/*.so`, collecting all non-system dylibs
     (outside `/usr/lib/` and `/System/Library/`) and copying them into
     `python/lib/`.
  3. Rewrite Mach-O load paths via `install_name_tool`:
       - Bundled dylibs (`python/lib/<name>`): `-id @loader_path/<name>` and
         inter-dylib deps -> `@loader_path/<dep>`.
       - `bin/python3.16`: deps -> `@executable_path/../lib/<name>`.
       - `lib/python3.16/lib-dynload/*.so`: deps -> `@loader_path/../../<name>`.
       - Remove any lingering Homebrew/local `LC_RPATH` entries.
  4. Fail-closed Mach-O audit: re-run `otool -L`, `otool -l`, and `lipo -archs`
     on every Mach-O file in `python/`; fail if any `/opt/homebrew/`,
     `/usr/local/`, non-system absolute path, or non-`arm64` slice remains.
  5. Ad-hoc re-sign every `.dylib` and `.so` (`codesign --force --sign -`) and
     sign `bin/python3.16` with `--entitlements Tools/pyjit/macos-entitlements.plist`
     (`com.apple.security.cs.allow-jit = true`), then verify signatures.
  6. Emit deterministic `.tar.gz`, `.sha256`, and `python-downloads-macos-arm64.json`.
  7. Optional `--smoke-test`: extract into a clean temporary directory with
     `DYLD_LIBRARY_PATH` unset and verify stdlib native modules, `venv`, and
     3-mode JIT execution (`PYTHON_JIT=off`/`on`/`always`).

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

DEFAULT_BASE_URL = "https://pyjit.rjp.io/releases"
DEFAULT_ENTITLEMENTS = Path(__file__).resolve().parent / "macos-entitlements.plist"
DEFAULT_EXPECTED_ARCH = "arm64"

MACHO_MAGICS = frozenset(
    {
        b"\xfe\xed\xfa\xce",  # MH_MAGIC
        b"\xce\xfa\xed\xfe",  # MH_CIGAM
        b"\xfe\xed\xfa\xcf",  # MH_MAGIC_64
        b"\xcf\xfa\xed\xfe",  # MH_CIGAM_64
        b"\xca\xfe\xba\xbe",  # FAT_MAGIC
        b"\xbe\xba\xfe\xca",  # FAT_CIGAM
        b"\xca\xfe\xba\xbf",  # FAT_MAGIC_64
        b"\xbf\xba\xfe\xca",  # FAT_CIGAM_64
    }
)

SYSTEM_PREFIXES = ("/usr/lib/", "/System/Library/")
FORBIDDEN_PREFIXES = ("/opt/homebrew/", "/usr/local/", "/Users/", "/Library/", "/opt/local/")
RELATIVE_PREFIXES = ("@loader_path/", "@executable_path/", "@rpath/")

_OTOOL_DEP_RE = re.compile(r"^\s+(.+?)\s+\(compatibility version ")


class MachOAuditError(RuntimeError):
    """Raised when fail-closed Mach-O verification fails."""


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def is_macho_file(path: Path) -> bool:
    if not path.is_file() or path.is_symlink():
        return False
    try:
        with path.open("rb") as f:
            magic = f.read(4)
    except OSError:
        return False
    return magic in MACHO_MAGICS


def is_system_dylib(dep_path: str) -> bool:
    return dep_path.startswith(SYSTEM_PREFIXES)


def is_allowed_packaged_dep(dep_path: str) -> bool:
    if dep_path.startswith(SYSTEM_PREFIXES):
        return True
    if any(bad in dep_path for bad in FORBIDDEN_PREFIXES):
        return False
    return dep_path.startswith(RELATIVE_PREFIXES)


def parse_otool_l_output(text: str, *, skip_self_id: bool = False) -> list[str]:
    """Parse `otool -L` output into dependency load-path strings."""
    deps: list[str] = []
    lines = text.splitlines()
    for line in lines[1:]:
        m = _OTOOL_DEP_RE.match(line)
        if m:
            deps.append(m.group(1).strip())
    if skip_self_id and deps:
        return deps[1:]
    return deps


def parse_otool_rpaths(text: str) -> list[str]:
    """Parse `LC_RPATH` path entries from `otool -l` output."""
    rpaths: list[str] = []
    in_rpath = False
    for line in text.splitlines():
        stripped = line.strip()
        if stripped.startswith("cmd "):
            in_rpath = stripped == "cmd LC_RPATH"
            continue
        if in_rpath and stripped.startswith("path "):
            rest = stripped[len("path ") :]
            if " (offset " in rest:
                rest = rest.split(" (offset ", 1)[0]
            rpaths.append(rest.strip())
            in_rpath = False
    return rpaths


def parse_lipo_archs(text: str) -> list[str]:
    """Parse `lipo -archs` output into a list of architecture names."""
    return [tok for tok in text.strip().split() if tok]


def format_prerelease(level: str, serial: int) -> str:
    if level == "alpha":
        return f"a{serial}"
    if level == "beta":
        return f"b{serial}"
    if level == "candidate":
        return f"rc{serial}"
    return ""


def build_macos_downloads_manifest(
    runtime: dict[str, object],
    *,
    build_tag: str,
    archive_name: str,
    base_url: str,
    sha256_hex: str | None,
) -> dict[str, object]:
    """Build a `uv`-compatible `python-downloads-macos-arm64.json` dictionary."""
    major = int(runtime["major"])
    minor = int(runtime["minor"])
    patch = int(runtime["patch"])
    prerelease = format_prerelease(str(runtime["releaselevel"]), int(runtime["serial"]))
    ver_str = f"{major}.{minor}.{patch}{prerelease}"
    key = f"cpython-{ver_str}-macos-aarch64-none"
    clean_base = base_url.rstrip("/")

    return {
        key: {
            "name": "cpython",
            "major": major,
            "minor": minor,
            "patch": patch,
            "prerelease": prerelease,
            "build": build_tag,
            "os": "macos",
            "libc": "none",
            "arch": {
                "family": "aarch64",
                "variant": None,
            },
            "variant": None,
            "url": f"{clean_base}/{archive_name}",
            "sha256": sha256_hex,
        }
    }


def _run_cmd(cmd: list[str], *, timeout: int = 60, env: dict[str, str] | None = None) -> str:
    proc = subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        stdin=subprocess.DEVNULL,
        timeout=timeout,
        env=env,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"Command failed (exit {proc.returncode}): {' '.join(cmd)}\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc.stdout


def otool_deps(path: Path, *, is_dylib: bool = False) -> list[str]:
    out = _run_cmd(["otool", "-L", str(path)])
    return parse_otool_l_output(out, skip_self_id=is_dylib)


def otool_rpaths(path: Path) -> list[str]:
    out = _run_cmd(["otool", "-l", str(path)])
    return parse_otool_rpaths(out)


def lipo_archs(path: Path) -> list[str]:
    out = _run_cmd(["lipo", "-archs", str(path)])
    return parse_lipo_archs(out)


def find_python_exe(prefix: Path) -> Path:
    for rel in ("bin/python3.16", "bin/python3"):
        cand = prefix / rel
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    raise FileNotFoundError(f"Could not find bin/python3.16 or bin/python3 under {prefix}")


def probe_runtime(python_exe: Path) -> dict[str, object]:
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
    out = _run_cmd([str(python_exe), "-c", code], timeout=30)
    return json.loads(out.strip())


def _resolve_dep_path(
    dep_ref: str,
    owner_path: Path,
    owner_rpaths: list[str],
    executable_dir: Path,
    extra_search_dirs: list[Path],
) -> Path | None:
    """Resolve a Mach-O dependency reference to an existing dylib file on disk."""
    if dep_ref.startswith("@loader_path/"):
        rel = dep_ref[len("@loader_path/") :]
        cand = (owner_path.parent / rel).resolve()
        if cand.is_file():
            return cand
    elif dep_ref.startswith("@executable_path/"):
        rel = dep_ref[len("@executable_path/") :]
        cand = (executable_dir / rel).resolve()
        if cand.is_file():
            return cand
    elif dep_ref.startswith("@rpath/"):
        rel = dep_ref[len("@rpath/") :]
        for rp in owner_rpaths:
            if rp.startswith("@loader_path/"):
                base = owner_path.parent / rp[len("@loader_path/") :]
            elif rp == "@loader_path":
                base = owner_path.parent
            elif rp.startswith("@executable_path/"):
                base = executable_dir / rp[len("@executable_path/") :]
            elif rp == "@executable_path":
                base = executable_dir
            else:
                base = Path(rp)
            cand = (base / rel).resolve()
            if cand.is_file():
                return cand
    else:
        p = Path(dep_ref)
        if p.is_file():
            return p.resolve()

    basename = Path(dep_ref).name
    for d in extra_search_dirs:
        cand = (d / basename).resolve()
        if cand.is_file():
            return cand
    return None


def _default_search_dirs(orig_prefix: Path) -> list[Path]:
    dirs: list[Path] = [orig_prefix / "lib"]
    for cand in (
        Path("/opt/homebrew/lib"),
        Path("/usr/local/lib"),
    ):
        if cand.is_dir():
            dirs.append(cand)
    opt_dir = Path("/opt/homebrew/opt")
    if opt_dir.is_dir():
        for pkg in sorted(opt_dir.iterdir()):
            lib = pkg / "lib"
            if lib.is_dir():
                dirs.append(lib)
    return dirs


def _discover_macho_files(root: Path) -> list[Path]:
    return [p for p in sorted(root.rglob("*")) if is_macho_file(p)]


def _delete_non_relative_rpaths(macho_path: Path) -> None:
    for rp in otool_rpaths(macho_path):
        if not rp.startswith(("@loader_path", "@executable_path")):
            _run_cmd(["install_name_tool", "-delete_rpath", rp, str(macho_path)])


def relocate_and_bundle_dylibs(
    stage_python: Path,
    minor: int,
    orig_prefix: Path,
) -> list[str]:
    """Recursively trace non-system dylibs, copy into `python/lib/`, and rewrite load paths."""
    lib_dir = stage_python / "lib"
    lib_dir.mkdir(parents=True, exist_ok=True)
    bin_dir = stage_python / "bin"
    dynload_dir = lib_dir / f"python3.{minor}" / "lib-dynload"
    search_dirs = _default_search_dirs(orig_prefix)

    # Seed Mach-O roots: primary executables + lib-dynload/*.so + any pre-existing dylibs in prefix/lib.
    seed_bins: list[Path] = []
    for p in sorted(bin_dir.iterdir()) if bin_dir.is_dir() else []:
        if is_macho_file(p):
            seed_bins.append(p)
    seed_sos: list[Path] = []
    if dynload_dir.is_dir():
        for p in sorted(dynload_dir.glob("*.so")):
            if is_macho_file(p):
                seed_sos.append(p)
    preexisting_dylibs: list[Path] = [
        p for p in sorted(lib_dir.glob("*.dylib")) if is_macho_file(p)
    ]

    # Map bundled basename -> resolved source Path (outside stage_python, or inside lib_dir).
    bundled_by_name: dict[str, Path] = {}
    # Queue of (source_path_for_resolution, staged_path_to_inspect, is_dylib)
    queue: list[tuple[Path, Path, bool]] = []
    for b in seed_bins:
        orig = orig_prefix / b.relative_to(stage_python)
        queue.append((orig if orig.is_file() else b, b, False))
    for s in seed_sos:
        orig = orig_prefix / s.relative_to(stage_python)
        queue.append((orig if orig.is_file() else s, s, False))
    for d in preexisting_dylibs:
        bundled_by_name[d.name] = d
        queue.append((d, d, True))

    inspected: set[Path] = set()
    while queue:
        res_owner, inspect_path, is_dylib = queue.pop(0)
        if inspect_path in inspected:
            continue
        inspected.add(inspect_path)

        rpaths = otool_rpaths(inspect_path)
        for dep_ref in otool_deps(inspect_path, is_dylib=is_dylib):
            if is_system_dylib(dep_ref):
                continue
            dep_basename = Path(dep_ref).name
            # Skip self-references (install name matches file basename).
            if is_dylib and dep_basename == inspect_path.name:
                continue
            dst = lib_dir / dep_basename
            if dep_basename not in bundled_by_name:
                resolved = _resolve_dep_path(
                    dep_ref,
                    res_owner,
                    rpaths,
                    orig_prefix / "bin",
                    search_dirs,
                )
                if resolved is None:
                    raise MachOAuditError(
                        f"Could not resolve non-system dylib dependency '{dep_ref}' "
                        f"referenced by {inspect_path.relative_to(stage_python)}"
                    )
                if not dst.exists() or dst.is_symlink():
                    if dst.is_symlink() or dst.exists():
                        dst.unlink()
                    shutil.copy2(resolved, dst)
                dst.chmod(0o755)
                bundled_by_name[dep_basename] = resolved
                queue.append((resolved, dst, True))

    # Rewrite install names & load paths.
    # 1) Bundled dylibs in python/lib/
    for name in sorted(bundled_by_name):
        dylib = lib_dir / name
        dylib.chmod(0o755)
        _run_cmd(["install_name_tool", "-id", f"@loader_path/{name}", str(dylib)])
        for dep_ref in otool_deps(dylib, is_dylib=True):
            if is_system_dylib(dep_ref):
                continue
            dep_basename = Path(dep_ref).name
            if dep_basename == name:
                continue
            target_ref = f"@loader_path/{dep_basename}"
            if dep_ref != target_ref:
                _run_cmd(["install_name_tool", "-change", dep_ref, target_ref, str(dylib)])
        _delete_non_relative_rpaths(dylib)

    # 2) Executables in python/bin/
    for exe in seed_bins:
        exe.chmod(0o755)
        for dep_ref in otool_deps(exe, is_dylib=False):
            if is_system_dylib(dep_ref):
                continue
            dep_basename = Path(dep_ref).name
            target_ref = f"@executable_path/../lib/{dep_basename}"
            if dep_ref != target_ref:
                _run_cmd(["install_name_tool", "-change", dep_ref, target_ref, str(exe)])
        _delete_non_relative_rpaths(exe)

    # 3) Extension modules in python/lib/python3.<minor>/lib-dynload/*.so
    for so in seed_sos:
        so.chmod(0o755)
        for dep_ref in otool_deps(so, is_dylib=False):
            if is_system_dylib(dep_ref):
                continue
            dep_basename = Path(dep_ref).name
            target_ref = f"@loader_path/../../{dep_basename}"
            if dep_ref != target_ref:
                _run_cmd(["install_name_tool", "-change", dep_ref, target_ref, str(so)])
        _delete_non_relative_rpaths(so)

    return sorted(bundled_by_name.keys())


def audit_macho_tree(
    stage_python: Path,
    *,
    expected_arch: str = DEFAULT_EXPECTED_ARCH,
) -> dict[str, object]:
    """Fail-closed Mach-O audit across every Mach-O binary in `stage_python`."""
    macho_files = _discover_macho_files(stage_python)
    if not macho_files:
        raise MachOAuditError(f"No Mach-O binaries found under {stage_python}")

    violations: list[str] = []
    lib_dir = stage_python / "lib"

    for macho in macho_files:
        rel = macho.relative_to(stage_python).as_posix()
        is_dylib = macho.suffix == ".dylib"

        archs = lipo_archs(macho)
        if archs != [expected_arch]:
            violations.append(
                f"{rel}: unexpected Mach-O archs {archs!r} (expected [{expected_arch!r}])"
            )

        deps = otool_deps(macho, is_dylib=is_dylib)
        for dep in deps:
            if not is_allowed_packaged_dep(dep):
                violations.append(f"{rel}: disallowed dylib dependency '{dep}'")
                continue
            if dep.startswith("@loader_path/"):
                target = (macho.parent / dep[len("@loader_path/") :]).resolve()
                if not target.is_file():
                    violations.append(f"{rel}: broken @loader_path dependency '{dep}'")
            elif dep.startswith("@executable_path/"):
                target = (stage_python / "bin" / dep[len("@executable_path/") :]).resolve()
                if not target.is_file():
                    violations.append(f"{rel}: broken @executable_path dependency '{dep}'")
            elif dep.startswith("@rpath/"):
                cand = (lib_dir / dep[len("@rpath/") :]).resolve()
                if not cand.is_file():
                    violations.append(f"{rel}: unresolved @rpath dependency '{dep}'")

        for rp in otool_rpaths(macho):
            if any(bad in rp for bad in FORBIDDEN_PREFIXES):
                violations.append(f"{rel}: forbidden LC_RPATH '{rp}'")

    if violations:
        detail = "\n  - ".join(violations)
        raise MachOAuditError(
            f"Fail-closed Mach-O audit FAILED ({len(violations)} violation(s)):\n  - {detail}"
        )

    return {
        "macho_count": len(macho_files),
        "expected_arch": expected_arch,
        "status": "PASS",
    }


def codesign_tree(
    stage_python: Path,
    entitlements: Path,
    minor: int,
) -> int:
    """Ad-hoc codesign every Mach-O binary; apply allow-jit entitlements to python3.<minor>."""
    if not entitlements.is_file():
        raise FileNotFoundError(f"Entitlements plist not found: {entitlements}")

    macho_files = _discover_macho_files(stage_python)
    primary_names = {f"bin/python3.{minor}", "bin/python3"}
    primary_bins: list[Path] = []
    other_machos: list[Path] = []
    for p in macho_files:
        rel = p.relative_to(stage_python).as_posix()
        if rel in primary_names:
            primary_bins.append(p)
        else:
            other_machos.append(p)

    # Sign shared libraries and extension modules first, then main executable(s).
    for p in other_machos:
        _run_cmd(["codesign", "--force", "--sign", "-", str(p)])
        _run_cmd(["codesign", "--verify", "--strict", str(p)])

    for exe in primary_bins:
        _run_cmd(
            [
                "codesign",
                "--force",
                "--sign",
                "-",
                "--entitlements",
                str(entitlements),
                str(exe),
            ]
        )
        _run_cmd(["codesign", "--verify", "--strict", str(exe)])

    return len(other_machos) + len(primary_bins)


def _tar_normalize(tarinfo: tarfile.TarInfo) -> tarfile.TarInfo:
    tarinfo.uid = 0
    tarinfo.gid = 0
    tarinfo.uname = "root"
    tarinfo.gname = "wheel"
    return tarinfo


def create_deterministic_targz(stage_parent: Path, archive_path: Path) -> None:
    """Create a deterministic `.tar.gz` archive rooted at `python/`."""
    archive_path.parent.mkdir(parents=True, exist_ok=True)
    root = stage_parent / "python"
    all_entries = [root] + sorted(root.rglob("*"), key=lambda p: p.relative_to(stage_parent).as_posix())
    with tarfile.open(archive_path, "w:gz", compresslevel=9) as tf:
        for entry in all_entries:
            arcname = entry.relative_to(stage_parent).as_posix()
            tf.add(entry, arcname=arcname, recursive=False, filter=_tar_normalize)


def run_smoke_test(archive_path: Path, minor: int) -> None:
    """Extract archive into a clean temp dir and verify relocatability, stdlib, venv, and JIT."""
    print(f"[smoke] Extracting {archive_path.name} into clean temporary directory...")
    with tempfile.TemporaryDirectory(prefix="pyjit-macos-smoke-") as tmp_str:
        tmp = Path(tmp_str)
        extract_dir = tmp / "reloc"
        extract_dir.mkdir()
        with tarfile.open(archive_path, "r:gz") as tf:
            if sys.version_info >= (3, 12):
                tf.extractall(extract_dir, filter="data")
            else:
                tf.extractall(extract_dir)

        py_bin = extract_dir / "python" / "bin" / f"python3.{minor}"
        if not py_bin.is_file():
            raise RuntimeError(f"Smoke test: missing {py_bin}")

        clean_env = {
            k: v
            for k, v in os.environ.items()
            if not k.startswith(("DYLD_", "PYTHON"))
        }

        # 1. Native stdlib modules check
        stdlib_code = r"""
import bz2, ctypes, decimal, lzma, sqlite3, ssl, sys, zlib
from compression import zstd
assert ssl.OPENSSL_VERSION, "missing OpenSSL version"
conn = sqlite3.connect(":memory:")
assert conn.execute("SELECT 40 + 2").fetchone() == (42,)
conn.close()
assert lzma.decompress(lzma.compress(b"pyjit-lzma")) == b"pyjit-lzma"
assert bz2.decompress(bz2.compress(b"pyjit-bz2")) == b"pyjit-bz2"
assert zlib.decompress(zlib.compress(b"pyjit-zlib")) == b"pyjit-zlib"
assert zstd.decompress(zstd.compress(b"pyjit-zstd")) == b"pyjit-zstd"
assert decimal.Decimal("1.1") + decimal.Decimal("2.2") == decimal.Decimal("3.3")
assert ctypes.sizeof(ctypes.c_void_p) == 8
print("STDLIB_OK", ssl.OPENSSL_VERSION, sqlite3.sqlite_version)
"""
        out = _run_cmd([str(py_bin), "-c", stdlib_code], env=clean_env, timeout=60)
        print(f"[smoke] {out.strip()}")

        # 2. venv check
        venv_dir = tmp / "test-venv"
        _run_cmd([str(py_bin), "-m", "venv", "--without-pip", str(venv_dir)], env=clean_env, timeout=60)
        venv_py = venv_dir / "bin" / "python"
        venv_out = _run_cmd(
            [str(venv_py), "-c", "import ssl, sqlite3, sys; print('VENV_OK', sys.prefix)"],
            env=clean_env,
            timeout=60,
        )
        print(f"[smoke] {venv_out.strip()}")

        # 3. 3-mode JIT check (off, on, always)
        jit_code = r"""
import os, sys

def work(n):
    acc = 0
    for i in range(n):
        acc += (i * i) ^ (i >> 1)
    return acc

res = sum(work(400) for _ in range(30))
jit = getattr(sys, "_jit", None)
print(
    os.environ.get("PYTHON_JIT"),
    res,
    jit.is_available() if jit else None,
    jit.is_enabled() if jit else None,
)
"""
        results_by_mode: dict[str, str] = {}
        for mode in ("off", "on", "always"):
            mode_env = dict(clean_env)
            mode_env["PYTHON_JIT"] = mode
            mode_env["PYTHON_TRACE"] = "off" if mode == "off" else "on"
            out = _run_cmd([str(py_bin), "-c", jit_code], env=mode_env, timeout=120).strip()
            print(f"[smoke] JIT={mode}: {out}")
            parts = out.split()
            results_by_mode[mode] = parts[1]
            if mode in ("on", "always") and parts[2] != "True":
                raise RuntimeError(f"Smoke test: sys._jit.is_available() was {parts[2]} in mode={mode}")
        if len(set(results_by_mode.values())) != 1:
            raise RuntimeError(f"Smoke test: checksum mismatch across JIT modes: {results_by_mode}")
    print("[smoke] All macOS relocatability, stdlib, venv, and 3-mode JIT checks PASSED.")


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Package a PyJIT macOS arm64 install prefix into a relocatable standalone .tar.gz."
    )
    parser.add_argument(
        "--prefix",
        type=Path,
        required=True,
        help="Path to the installed PyJIT prefix (containing bin/python3.16 and lib/)",
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=Path("dist"),
        help="Output directory for tarball, .sha256, and python-downloads-macos-arm64.json",
    )
    parser.add_argument(
        "--entitlements",
        type=Path,
        default=DEFAULT_ENTITLEMENTS,
        help=f"Entitlements plist for codesigning python3.16 (default: {DEFAULT_ENTITLEMENTS})",
    )
    parser.add_argument(
        "--archive-name",
        default=None,
        help="Override output archive name (default: python-jit-<major>.<minor>-macos-arm64.tar.gz)",
    )
    parser.add_argument(
        "--base-url",
        default=DEFAULT_BASE_URL,
        help=f"Public base URL for python-downloads-macos-arm64.json (default: {DEFAULT_BASE_URL})",
    )
    parser.add_argument(
        "--build-tag",
        default=datetime.now(timezone.utc).strftime("%Y%m%d"),
        help="Build date/tag for python-downloads-macos-arm64.json (default: UTC YYYYMMDD)",
    )
    parser.add_argument(
        "--downloads-out",
        type=Path,
        default=None,
        help="Explicit path for python-downloads-macos-arm64.json",
    )
    parser.add_argument(
        "--expected-arch",
        default=DEFAULT_EXPECTED_ARCH,
        help=f"Required single Mach-O architecture (default: {DEFAULT_EXPECTED_ARCH})",
    )
    parser.add_argument(
        "--keep-tests",
        action="store_true",
        help="Keep Lib/test directories instead of stripping them",
    )
    parser.add_argument(
        "--keep-static-libpython",
        action="store_true",
        help="Keep static libpython*.a archives",
    )
    parser.add_argument(
        "--smoke-test",
        action="store_true",
        help="Extract packaged tarball into a clean temp dir and run relocatability & JIT smoke tests",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Probe prefix and print python-downloads-macos-arm64.json without writing files",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    prefix = args.prefix.resolve()
    if not prefix.is_dir():
        raise SystemExit(f"Prefix directory does not exist: {prefix}")

    python_exe = find_python_exe(prefix)
    runtime = probe_runtime(python_exe)
    major = int(runtime["major"])
    minor = int(runtime["minor"])
    archive_name = args.archive_name or f"python-jit-{major}.{minor}-macos-arm64.tar.gz"

    print(f"Runtime          : {runtime['version']}")
    print(f"Git              : {runtime.get('_git')}")
    print(f"SOABI            : {runtime['soabi']}")
    print(f"Archive name     : {archive_name}")

    if args.dry_run:
        manifest = build_macos_downloads_manifest(
            runtime,
            build_tag=args.build_tag,
            archive_name=archive_name,
            base_url=args.base_url,
            sha256_hex=None,
        )
        print("\n[dry-run] python-downloads-macos-arm64.json:")
        print(json.dumps(manifest, indent=2))
        return 0

    output_dir = args.output_dir.resolve()
    output_dir.mkdir(parents=True, exist_ok=True)
    archive_path = output_dir / archive_name

    with tempfile.TemporaryDirectory(prefix="pyjit-macos-stage-") as tmp_str:
        stage_parent = Path(tmp_str)
        stage_python = stage_parent / "python"
        shutil.copytree(prefix, stage_python, symlinks=True)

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

        bundled = relocate_and_bundle_dylibs(stage_python, minor, prefix)
        print(f"Bundled dylibs   : {len(bundled)} ({', '.join(bundled) if bundled else 'none'})")

        audit = audit_macho_tree(stage_python, expected_arch=args.expected_arch)
        print(
            f"Mach-O audit     : {audit['status']} "
            f"({audit['macho_count']} Mach-O binaries verified, arch={audit['expected_arch']})"
        )

        signed_count = codesign_tree(stage_python, args.entitlements.resolve(), minor)
        print(f"Codesigned       : {signed_count} Mach-O binaries (allow-jit on python3.{minor})")

        create_deterministic_targz(stage_parent, archive_path)

    sha256_hex = sha256_file(archive_path)
    size_mib = archive_path.stat().st_size / (1024 * 1024)
    print(f"Archive          : {archive_path} ({size_mib:.2f} MiB)")
    print(f"SHA-256          : {sha256_hex}")

    sha_path = output_dir / f"{archive_name}.sha256"
    sha_path.write_text(f"{sha256_hex}  {archive_name}\n", encoding="utf-8")
    print(f"SHA-256 file     : {sha_path}")

    downloads = build_macos_downloads_manifest(
        runtime,
        build_tag=args.build_tag,
        archive_name=archive_name,
        base_url=args.base_url,
        sha256_hex=sha256_hex,
    )
    downloads_path = args.downloads_out or (output_dir / "python-downloads-macos-arm64.json")
    downloads_path.parent.mkdir(parents=True, exist_ok=True)
    downloads_path.write_text(json.dumps(downloads, indent=2) + "\n", encoding="utf-8")
    print(f"Downloads JSON   : {downloads_path}")

    if args.smoke_test:
        run_smoke_test(archive_path, minor)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
