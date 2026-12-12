#!/usr/bin/env python3
"""PyJIT wheel verifier, retagger, local marin-* repacker, and pure-Python fallback builder."""

from __future__ import annotations

import argparse
import base64
import csv
import email.parser
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.request
import zipfile
from pathlib import Path

DEFAULT_BASE = Path("/home/power/code/cpython/.worktrees/python-boil-the-ocean/build")
DEFAULT_PYTHON = DEFAULT_BASE / "tj95-ports-prefix" / "bin" / "python3"
DEFAULT_BUILDTOOLS = DEFAULT_BASE / "ports-buildtools" / "bin" / "python"
DEFAULT_WHEELHOUSE = DEFAULT_BASE / "ports-wheelhouse"
DEFAULT_WORK = DEFAULT_BASE / "ports-work"
DEFAULT_MARIN_ROOT = Path("/home/power/code/marin")

MARIN_PACKAGES = [
    ("marin-zephyr", "lib/zephyr"),
    ("marin-fray", "lib/fray"),
    ("marin-rigging", "lib/rigging"),
    ("marin-iris", "lib/iris"),
    ("marin-finelog", "lib/finelog"),
    ("marin-finestore", "lib/finestore"),
]

# Local workspace / non-local cloud-controller dependency adjustments applied ONLY
# to repacked PyJIT wheel metadata (never modifying the marin checkout):
# - marin-iris: strip GCP TPU/gRPC controller-only deps (grpcio, google-cloud-tpu),
#   drop uvicorn's optional native [standard] extra (uvloop/httptools/watchfiles),
#   and relax dev-timestamp pin on local marin-iris-native (0.1.3 in local Cargo.toml).
# - marin-finestore: relax dev-timestamp pin on local marin-rigging (0.2.0 in local pyproject.toml).
MARIN_REPACK_ADJUSTMENTS: dict[str, dict[str, object]] = {
    "marin-iris": {
        "strip_requires_dist": ["grpcio", "google-cloud-tpu"],
        "rewrite_requires_dist": {
            "uvicorn[standard]": "uvicorn>=0.23.0",
            "marin-iris-native": "marin-iris-native",
        },
    },
    "marin-finestore": {
        "rewrite_requires_dist": {
            "marin-rigging": "marin-rigging",
        },
    },
}

# Optional C-extension packages with clean pure-Python fallbacks (versions pinned to marin/uv.lock)
PURE_PY_FALLBACKS: list[dict[str, object]] = [
    {"name": "aiohttp", "version": "3.14.5", "mode": "sdist", "env": {"AIOHTTP_NO_EXTENSIONS": "1"}},
    {"name": "multidict", "version": "6.9.1", "mode": "sdist", "env": {"MULTIDICT_NO_EXTENSIONS": "1"}},
    {"name": "yarl", "version": "1.25.1", "mode": "sdist", "env": {"YARL_NO_EXTENSIONS": "1"}},
    {"name": "frozenlist", "version": "1.8.0", "mode": "sdist", "env": {"FROZENLIST_NO_EXTENSIONS": "1"}},
    {"name": "propcache", "version": "0.4.1", "mode": "sdist", "env": {"PROPCACHE_NO_EXTENSIONS": "1"}},
    {"name": "charset-normalizer", "version": "3.4.4", "mode": "wheel"},
    {"name": "protobuf", "version": "6.33.6", "mode": "wheel"},
    {"name": "sqlalchemy", "version": "2.0.46", "mode": "sdist", "env": {"DISABLE_SQLALCHEMY_CEXT": "1"}, "strip_requires_dist": ["greenlet"]},
    {"name": "websockets", "version": "15.0.1", "mode": "sdist", "env": {"BUILD_EXTENSION": "no"}},
    {"name": "wrapt", "version": "1.17.3", "mode": "sdist", "env": {"WRAPT_INSTALL_EXTENSIONS": "false"}},
    {"name": "pyyaml", "version": "6.0.3", "mode": "sdist", "env": {"PYYAML_FORCE_LIBYAML": "0", "PYYAML_NO_LIBYAML": "1"}},
    {"name": "google-crc32c", "version": "1.8.0", "mode": "sdist", "env": {"CRC32C_PURE_PYTHON": "1"}},
]


def get_python_info(python_exe: Path) -> dict[str, str]:
    code = (
        "import json, sys, sysconfig; "
        "print(json.dumps({"
        "'ext_suffix': sysconfig.get_config_var('EXT_SUFFIX'), "
        "'soabi': sysconfig.get_config_var('SOABI'), "
        "'py_tag': f'cp{sys.version_info.major}{sys.version_info.minor}', "
        "'include': sysconfig.get_path('include')"
        "}))"
    )
    out = subprocess.check_output([str(python_exe), "-c", code], text=True).strip()
    return json.loads(out)


def get_exported_python_symbols(python_exe: Path) -> set[str]:
    out = subprocess.check_output(
        ["nm", "-D", "--defined-only", str(python_exe)], text=True
    )
    syms: set[str] = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            syms.add(parts[2])
    return syms


def is_bundled_shared_lib(arcname: str) -> bool:
    """Return True for bundled C/C++ shared libs (e.g. *.libs/libfoo.so.1) vs Python extensions."""
    parts = Path(arcname).parts
    fname = parts[-1]
    if any(p.endswith(".libs") or p == "libs" for p in parts[:-1]):
        return True
    if fname.startswith("lib") and (".so." in fname or fname.endswith(".so")):
        return True
    return False


def verify_wheel(
    wheel_path: Path,
    python_exe: Path = DEFAULT_PYTHON,
    *,
    expect_native: bool | None = None,
    exported_syms: set[str] | None = None,
) -> dict[str, object]:
    """Verify wheel ABI suffix, undefined Py* symbols, and shared library linkage."""
    info = get_python_info(python_exe)
    ext_suffix = info["ext_suffix"]
    if exported_syms is None:
        exported_syms = get_exported_python_symbols(python_exe)

    errors: list[str] = []
    ext_modules: list[str] = []
    bundled_libs: list[str] = []

    with tempfile.TemporaryDirectory(prefix="pyjit-verify-") as tmpdir:
        tmp = Path(tmpdir)
        with zipfile.ZipFile(wheel_path, "r") as zf:
            names = zf.namelist()
            so_files = [n for n in names if n.endswith(".so") or ".so." in Path(n).name]
            for name in so_files:
                zf.extract(name, tmp)

        for name in so_files:
            extracted = tmp / name
            if is_bundled_shared_lib(name):
                bundled_libs.append(name)
            else:
                ext_modules.append(name)
                if not name.endswith(ext_suffix):
                    errors.append(
                        f"Extension {name} does not end with expected EXT_SUFFIX '{ext_suffix}'"
                    )

            # Check undefined Py* / _Py* symbols
            nm_out = subprocess.check_output(["nm", "-D", "-u", str(extracted)], text=True)
            missing = []
            for line in nm_out.splitlines():
                parts = line.split()
                if not parts:
                    continue
                sym = parts[-1].split("@")[0]
                if (sym.startswith("Py") or sym.startswith("_Py")) and sym not in exported_syms:
                    missing.append(sym)
            if missing:
                errors.append(
                    f"{name} has {len(missing)} undefined Py* symbol(s) missing in {python_exe}: "
                    + ", ".join(sorted(set(missing))[:15])
                )

            # Check ldd for unresolved non-Python shared library deps
            ldd_res = subprocess.run(
                ["ldd", str(extracted)], capture_output=True, text=True, check=False
            )
            if ldd_res.returncode == 0:
                for line in ldd_res.stdout.splitlines():
                    if "=> not found" in line:
                        libname = line.strip().split()[0]
                        # Allow libs bundled inside the same wheel
                        if not any(Path(b).name == libname for b in bundled_libs):
                            errors.append(f"{name}: unresolved shared library {line.strip()}")

    if expect_native is True and not ext_modules:
        errors.append(f"Expected native extension(s) in {wheel_path.name}, found none")
    if expect_native is False and ext_modules:
        errors.append(f"Expected pure-Python wheel {wheel_path.name}, found native ext(s): {ext_modules}")

    if errors:
        raise ValueError(
            f"Wheel verification failed for {wheel_path.name}:\n  - " + "\n  - ".join(errors)
        )

    return {
        "wheel": str(wheel_path),
        "ext_modules": ext_modules,
        "bundled_libs": bundled_libs,
        "ext_suffix": ext_suffix,
    }


def _record_hash(data: bytes) -> tuple[str, str]:
    digest = hashlib.sha256(data).digest()
    b64 = base64.urlsafe_b64encode(digest).rstrip(b"=").decode("ascii")
    return f"sha256={b64}", str(len(data))


def retag_wheel(
    wheel_path: Path,
    out_dir: Path,
    *,
    python_exe: Path = DEFAULT_PYTHON,
    retag_abi3: bool = False,
    normalize_pyjit_tag: bool = False,
    force_pure_py: bool = False,
    requires_python: str | None = None,
    strip_requires_dist: list[str] | None = None,
    rewrite_requires_dist: dict[str, str] | None = None,
) -> Path:
    """Repack a wheel, optionally renaming *.abi3.so, retagging, and rewriting Requires-Python."""
    out_dir.mkdir(parents=True, exist_ok=True)
    info = get_python_info(python_exe)
    ext_suffix = info["ext_suffix"]
    py_tag = info["py_tag"]

    stem = wheel_path.name[:-4]
    parts = stem.split("-")
    if len(parts) < 5:
        raise ValueError(f"Invalid wheel filename: {wheel_path.name}")
    # Handle optional build tag (6 parts) vs standard (5 parts)
    if len(parts) == 6:
        dist, ver, build_tag, orig_py, orig_abi, orig_plat = parts
        prefix_parts = [dist, ver, build_tag]
    else:
        dist, ver, orig_py, orig_abi, orig_plat = parts[:5]
        prefix_parts = [dist, ver]

    new_py, new_abi, new_plat = orig_py, orig_abi, orig_plat
    if retag_abi3 or normalize_pyjit_tag:
        new_py = py_tag
        new_abi = py_tag
        if orig_plat == "any" or "manylinux" in orig_plat or "linux" in orig_plat:
            new_plat = "linux_x86_64"
    elif force_pure_py:
        new_py = "py3"
        new_abi = "none"
        new_plat = "any"

    new_name = "-".join([*prefix_parts, new_py, new_abi, new_plat]) + ".whl"
    out_path = out_dir / new_name

    entries: list[tuple[zipfile.ZipInfo, bytes]] = []
    record_name: str | None = None

    with zipfile.ZipFile(wheel_path, "r") as zin:
        for zi in zin.infolist():
            arc = zi.filename
            data = zin.read(arc)

            if arc.endswith(".dist-info/RECORD"):
                record_name = arc
                continue

            if retag_abi3 and arc.endswith(".abi3.so"):
                arc = arc[: -len(".abi3.so")] + ext_suffix

            if arc.endswith(".dist-info/METADATA") and (
                requires_python is not None or strip_requires_dist or rewrite_requires_dist
            ):
                text = data.decode("utf-8")
                header_part, sep, body_part = text.partition("\n\n")
                lines = header_part.splitlines()
                new_lines = []
                replaced = False
                strip_prefixes = tuple(
                    f"requires-dist: {pkg.lower()}" for pkg in (strip_requires_dist or [])
                )
                rewrite_items = [
                    (f"requires-dist: {k.lower()}", v)
                    for k, v in (rewrite_requires_dist or {}).items()
                ]
                for line in lines:
                    low = line.lower()
                    if strip_prefixes and any(
                        low.startswith(pref)
                        and (len(low) == len(pref) or low[len(pref)] in " ;>=<!~[(")
                        for pref in strip_prefixes
                    ):
                        continue
                    rewritten = False
                    for pref, replacement in rewrite_items:
                        if low.startswith(pref) and (
                            len(low) == len(pref) or low[len(pref)] in " ;>=<!~[("
                        ):
                            new_lines.append(f"Requires-Dist: {replacement}")
                            rewritten = True
                            break
                    if rewritten:
                        continue
                    if requires_python is not None and low.startswith("requires-python:"):
                        new_lines.append(f"Requires-Python: {requires_python}")
                        replaced = True
                    else:
                        new_lines.append(line)
                if requires_python is not None and not replaced:
                    new_lines.append(f"Requires-Python: {requires_python}")
                text = "\n".join(new_lines) + (sep + body_part if sep else "\n")
                data = text.encode("utf-8")

            if arc.endswith(".dist-info/WHEEL") and (retag_abi3 or normalize_pyjit_tag or force_pure_py):
                text = data.decode("utf-8")
                lines = text.splitlines()
                new_lines = []
                for line in lines:
                    if line.startswith("Tag:"):
                        continue
                    if force_pure_py and line.startswith("Root-Is-Purelib:"):
                        new_lines.append("Root-Is-Purelib: true")
                    elif (retag_abi3 or normalize_pyjit_tag) and line.startswith("Root-Is-Purelib:"):
                        new_lines.append("Root-Is-Purelib: false")
                    else:
                        new_lines.append(line)
                new_lines.append(f"Tag: {new_py}-{new_abi}-{new_plat}")
                data = ("\n".join(new_lines) + "\n").encode("utf-8")

            new_zi = zipfile.ZipInfo(filename=arc, date_time=zi.date_time)
            new_zi.compress_type = zipfile.ZIP_DEFLATED
            new_zi.external_attr = zi.external_attr
            entries.append((new_zi, data))

    if record_name is None:
        raise ValueError(f"No .dist-info/RECORD found in {wheel_path}")

    # Write new wheel with fresh RECORD
    tmp_out = out_path.with_suffix(".whl.tmp")
    buf = io.StringIO()
    writer = csv.writer(buf, lineterminator="\n")

    with zipfile.ZipFile(tmp_out, "w", compression=zipfile.ZIP_DEFLATED) as zout:
        for zi, data in entries:
            zout.writestr(zi, data)
            h, sz = _record_hash(data)
            writer.writerow([zi.filename, h, sz])
        writer.writerow([record_name, "", ""])
        rec_zi = zipfile.ZipInfo(filename=record_name)
        rec_zi.compress_type = zipfile.ZIP_DEFLATED
        rec_zi.external_attr = 0o644 << 16
        zout.writestr(rec_zi, buf.getvalue().encode("utf-8"))

    tmp_out.replace(out_path)
    return out_path


def repack_marin_packages(
    marin_root: Path = DEFAULT_MARIN_ROOT,
    out_dir: Path = DEFAULT_WHEELHOUSE,
    buildtools_python: Path = DEFAULT_BUILDTOOLS,
    work_dir: Path = DEFAULT_WORK,
    requires_python: str = ">=3.12",
) -> list[Path]:
    """Build all 6 local marin-* pure-Python wheels without touching marin_root."""
    out_dir.mkdir(parents=True, exist_ok=True)
    marin_work = work_dir / "marin-repack"
    if marin_work.exists():
        shutil.rmtree(marin_work)
    marin_work.mkdir(parents=True, exist_ok=True)

    built: list[Path] = []
    env = os.environ.copy()
    env["PYTHONDONTWRITEBYTECODE"] = "1"

    for pkg_name, rel_path in MARIN_PACKAGES:
        src_dir = marin_root / rel_path
        if not (src_dir / "pyproject.toml").is_file():
            raise FileNotFoundError(f"Missing pyproject.toml at {src_dir}")

        # Hatchling builds wheels read-only from src_dir into --outdir (preserving
        # relative force-include paths like ../../config and git revision hooks).
        wheel_stage = marin_work / f"dist-{pkg_name}"
        wheel_stage.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            [
                str(buildtools_python),
                "-B",
                "-m",
                "build",
                "--wheel",
                "--no-isolation",
                "--outdir",
                str(wheel_stage),
                str(src_dir),
            ],
            env=env,
            check=True,
        )
        wheels = list(wheel_stage.glob("*.whl"))
        if len(wheels) != 1:
            raise RuntimeError(f"Expected 1 wheel for {pkg_name}, got {wheels}")

        adj = MARIN_REPACK_ADJUSTMENTS.get(pkg_name, {})
        repacked = retag_wheel(
            wheels[0],
            out_dir,
            force_pure_py=True,
            requires_python=requires_python,
            strip_requires_dist=list(adj.get("strip_requires_dist", [])) or None,
            rewrite_requires_dist=dict(adj.get("rewrite_requires_dist", {})) or None,
        )
        verify_wheel(repacked, expect_native=False)
        print(f"[marin-repack] {pkg_name} -> {repacked.name} (Requires-Python: {requires_python})")
        built.append(repacked)

    return built


def _fetch_pypi_file(name: str, version: str, kind: str, dst_dir: Path) -> Path:
    """Download sdist or py3-none-any wheel for name==version from PyPI JSON API."""
    dst_dir.mkdir(parents=True, exist_ok=True)
    url = f"https://pypi.org/pypi/{name}/{version}/json"
    req = urllib.request.Request(url, headers={"User-Agent": "pyjit-ports/1.0"})
    with urllib.request.urlopen(req, timeout=60) as resp:
        meta = json.loads(resp.read().decode("utf-8"))

    selected = None
    for item in meta.get("urls", []):
        fn = item["filename"]
        if kind == "sdist" and item.get("packagetype") == "sdist":
            selected = item
            break
        if kind == "wheel" and fn.endswith("-none-any.whl"):
            selected = item
            break

    if not selected:
        raise RuntimeError(f"Could not find {kind} for {name}=={version} on PyPI")

    target = dst_dir / selected["filename"]
    expected_sha = selected.get("digests", {}).get("sha256")
    if target.is_file() and expected_sha:
        actual = hashlib.sha256(target.read_bytes()).hexdigest()
        if actual == expected_sha:
            return target

    req = urllib.request.Request(selected["url"], headers={"User-Agent": "pyjit-ports/1.0"})
    with urllib.request.urlopen(req, timeout=120) as resp:
        data = resp.read()
    if expected_sha:
        actual = hashlib.sha256(data).hexdigest()
        if actual != expected_sha:
            raise RuntimeError(f"SHA256 mismatch for {selected['filename']}")
    target.write_bytes(data)
    return target


def _strip_cython_build_reqs(src_dir: Path) -> None:
    """Placeholder hook for sdist-specific pure-Python build adjustments."""
    _ = src_dir


def build_pure_py_fallbacks(
    out_dir: Path = DEFAULT_WHEELHOUSE,
    buildtools_python: Path = DEFAULT_BUILDTOOLS,
    work_dir: Path = DEFAULT_WORK,
    only: set[str] | None = None,
) -> list[Path]:
    """Fetch or build all pure-Python fallback wheels into out_dir."""
    out_dir.mkdir(parents=True, exist_ok=True)
    src_cache = work_dir / "pure-py-src"
    build_root = work_dir / "pure-py-build"
    src_cache.mkdir(parents=True, exist_ok=True)
    build_root.mkdir(parents=True, exist_ok=True)

    built: list[Path] = []
    for entry in PURE_PY_FALLBACKS:
        name = str(entry["name"])
        version = str(entry["version"])
        mode = str(entry["mode"])
        if only and name not in only:
            continue

        norm = name.replace("-", "_")
        existing = list(out_dir.glob(f"{norm}-{version}-*none-any.whl")) + list(
            out_dir.glob(f"{name}-{version}-*none-any.whl")
        )
        # Also case-insensitive check (e.g., PyYAML, SQLAlchemy)
        if not existing:
            for whl in out_dir.glob("*.whl"):
                if whl.name.lower().startswith(f"{norm.lower()}-{version.lower()}-") and whl.name.endswith(
                    "-none-any.whl"
                ):
                    existing.append(whl)
        if existing:
            verify_wheel(existing[0], expect_native=False)
            print(f"[pure-fallback] {name}=={version} already present: {existing[0].name}")
            built.append(existing[0])
            continue

        if mode == "wheel":
            whl = _fetch_pypi_file(name, version, "wheel", src_cache)
            dst = out_dir / whl.name
            shutil.copy2(whl, dst)
            verify_wheel(dst, expect_native=False)
            print(f"[pure-fallback] {name}=={version} (upstream pure-py) -> {dst.name}")
            built.append(dst)
            continue

        sdist = _fetch_pypi_file(name, version, "sdist", src_cache)
        pkg_build = build_root / f"{name}-{version}"
        if pkg_build.exists():
            shutil.rmtree(pkg_build)
        pkg_build.mkdir(parents=True)

        subprocess.run(["tar", "-xf", str(sdist), "-C", str(pkg_build)], check=True)
        subdirs = [p for p in pkg_build.iterdir() if p.is_dir()]
        if len(subdirs) != 1:
            raise RuntimeError(f"Unexpected sdist layout for {sdist}: {subdirs}")
        src_dir = subdirs[0]
        _strip_cython_build_reqs(src_dir)

        wheel_stage = pkg_build / "dist"
        wheel_stage.mkdir()
        env = os.environ.copy()
        for k, v in dict(entry.get("env", {})).items():
            env[str(k)] = str(v)

        cmd = [
            str(buildtools_python),
            "-m",
            "build",
            "--wheel",
            "--no-isolation",
            "--skip-dependency-check",
            "--outdir",
            str(wheel_stage),
            str(src_dir),
        ]
        if name == "pyyaml":
            cmd.extend(["-C--global-option=--without-libyaml"])
            # Actually setuptools PEP 517 doesn't forward --global-option; use setup.py bdist_wheel directly for pyyaml
            subprocess.run(
                [
                    str(buildtools_python),
                    "setup.py",
                    "--without-libyaml",
                    "bdist_wheel",
                    "--dist-dir",
                    str(wheel_stage),
                ],
                cwd=src_dir,
                env=env,
                check=True,
            )
        else:
            subprocess.run(cmd, env=env, check=True)

        wheels = list(wheel_stage.glob("*.whl"))
        if len(wheels) != 1:
            raise RuntimeError(f"Expected 1 wheel for {name}=={version}, got {wheels}")

        strip_reqs = list(entry.get("strip_requires_dist", []))
        repacked_stage = retag_wheel(
            wheels[0],
            wheel_stage / "repacked",
            force_pure_py=True,
            strip_requires_dist=strip_reqs or None,
        )
        verify_wheel(repacked_stage, expect_native=False)
        repacked = out_dir / repacked_stage.name
        shutil.copy2(repacked_stage, repacked)
        print(f"[pure-fallback] {name}=={version} (pure-py sdist) -> {repacked.name}")
        built.append(repacked)

    return built


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_ver = sub.add_parser("verify", help="Verify wheel ABI suffix & symbols against PyJIT")
    p_ver.add_argument("wheel", type=Path)
    p_ver.add_argument("--python", type=Path, default=DEFAULT_PYTHON)
    p_ver.add_argument("--expect-native", action="store_true", default=None)
    p_ver.add_argument("--expect-pure", action="store_true")

    p_ret = sub.add_parser("retag", help="Retag/repack a wheel")
    p_ret.add_argument("wheel", type=Path)
    p_ret.add_argument("--outdir", type=Path, required=True)
    p_ret.add_argument("--python", type=Path, default=DEFAULT_PYTHON)
    p_ret.add_argument("--retag-abi3", action="store_true")
    p_ret.add_argument("--force-pure-py", action="store_true")
    p_ret.add_argument("--requires-python", default=None)

    p_mar = sub.add_parser("repack-marin", help="Repack all 6 local marin-* pure-Python wheels")
    p_mar.add_argument("--marin-root", type=Path, default=DEFAULT_MARIN_ROOT)
    p_mar.add_argument("--outdir", type=Path, default=DEFAULT_WHEELHOUSE)
    p_mar.add_argument("--buildtools-python", type=Path, default=DEFAULT_BUILDTOOLS)
    p_mar.add_argument("--work-dir", type=Path, default=DEFAULT_WORK)
    p_mar.add_argument("--requires-python", default=">=3.12")

    p_pure = sub.add_parser("pure-fallbacks", help="Build/fetch pure-Python fallback wheels")
    p_pure.add_argument("packages", nargs="*", help="Optional subset of fallback packages")
    p_pure.add_argument("--outdir", type=Path, default=DEFAULT_WHEELHOUSE)
    p_pure.add_argument("--buildtools-python", type=Path, default=DEFAULT_BUILDTOOLS)
    p_pure.add_argument("--work-dir", type=Path, default=DEFAULT_WORK)

    args = parser.parse_args()
    if args.cmd == "verify":
        expect = False if args.expect_pure else args.expect_native
        res = verify_wheel(args.wheel, args.python, expect_native=expect)
        print(json.dumps(res, indent=2))
    elif args.cmd == "retag":
        out = retag_wheel(
            args.wheel,
            args.outdir,
            python_exe=args.python,
            retag_abi3=args.retag_abi3,
            force_pure_py=args.force_pure_py,
            requires_python=args.requires_python,
        )
        print(out)
    elif args.cmd == "repack-marin":
        repack_marin_packages(
            args.marin_root,
            args.outdir,
            args.buildtools_python,
            args.work_dir,
            args.requires_python,
        )
    elif args.cmd == "pure-fallbacks":
        only = set(args.packages) if args.packages else None
        build_pure_py_fallbacks(args.outdir, args.buildtools_python, args.work_dir, only=only)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
