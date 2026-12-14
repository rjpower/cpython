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
import tomllib
import urllib.request
import zipfile
from pathlib import Path

PORTS_DIR = Path(__file__).resolve().parent
TIER0_CONFIG = PORTS_DIR / "tier0.toml"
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
    ("marin-dupekit", "lib/dupekit"),
]

# Local workspace / non-local cloud-controller dependency adjustments applied ONLY
# to repacked PyJIT wheel metadata (never modifying the marin checkout):
# - marin-iris: strip GCP TPU/gRPC controller-only deps (grpcio, google-cloud-tpu),
#   drop uvicorn's optional native [standard] extra (uvloop/httptools/watchfiles),
#   and relax dev-timestamp pins on local marin-iris-native / marin-finelog-server.
# - marin-finestore: relax dev-timestamp pin on local marin-rigging (0.2.0 in local pyproject.toml).
# - marin-dupekit: relax dev-timestamp pin on local marin-dupekit-native (0.1.2 in local Cargo.toml).
MARIN_REPACK_ADJUSTMENTS: dict[str, dict[str, object]] = {
    "marin-iris": {
        "strip_requires_dist": ["grpcio", "google-cloud-tpu"],
        "rewrite_requires_dist": {
            "uvicorn[standard]": "uvicorn>=0.23.0",
            "marin-iris-native": "marin-iris-native",
            "marin-finelog-server": "marin-finelog-server",
        },
    },
    "marin-finestore": {
        "rewrite_requires_dist": {
            "marin-rigging": "marin-rigging",
        },
    },
    "marin-dupekit": {
        "rewrite_requires_dist": {
            "marin-dupekit-native": "marin-dupekit-native",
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
    {"name": "ijson", "version": "3.6.0", "mode": "sdist", "env": {}},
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


_CRT_FUNCS = frozenset({
    "_init",
    "_fini",
    "deregister_tm_clones",
    "register_tm_clones",
    "__do_global_dtors_aux",
    "frame_dummy",
})
_TEXT_SEC_RE = re.compile(r"\.text\s+\S+\s+([0-9a-fA-F]+)\s+[0-9a-fA-F]+\s+([0-9a-fA-F]+)")
_O0_SPILL_RE = re.compile(
    r"mov[lqw]?\s+%(?:rdi|edi|rsi|esi|rdx|edx|rcx|ecx|r8|r8d|r9|r9d),-0x[0-9a-f]+\(%rbp\)"
)
_DWARF_O0_RE = re.compile(r"(?:^|\s)-O0(?:\s|$)")


def inspect_elf_optimization(
    elf_path: Path,
    *,
    max_text_bytes: int = 65536,
) -> dict[str, object]:
    """Fast check for accidentally unoptimized (-O0) native extension ELF binaries.

    Checks both DWARF DW_AT_producer (when present) and a bounded `.text` prologue
    argument-spill heuristic (works on stripped ELFs, bounded to `max_text_bytes` so
    even >100MB binaries finish in milliseconds).
    """
    dwarf_o0 = False
    re_dwarf = subprocess.run(
        ["readelf", "--debug-dump=info", "--dwarf-depth=1", str(elf_path)],
        capture_output=True,
        text=True,
        check=False,
    )
    if re_dwarf.returncode == 0:
        c_cus = 0
        o0_cus = 0
        for line in re_dwarf.stdout.splitlines():
            if "DW_AT_producer" not in line:
                continue
            if "rustc" in line:
                continue
            if "clang" in line or "GNU C" in line:
                c_cus += 1
                if _DWARF_O0_RE.search(line):
                    o0_cus += 1
        if c_cus > 0 and o0_cus / c_cus >= 0.5:
            dwarf_o0 = True

    total_funcs = 0
    o0_funcs = 0
    sec_res = subprocess.run(
        ["readelf", "-S", "-W", str(elf_path)],
        capture_output=True,
        text=True,
        check=False,
    )
    text_range: tuple[int, int] | None = None
    if sec_res.returncode == 0:
        for line in sec_res.stdout.splitlines():
            if " .text " in line:
                m = _TEXT_SEC_RE.search(line)
                if m:
                    start = int(m.group(1), 16)
                    size = int(m.group(2), 16)
                    if size > 0:
                        text_range = (start, start + min(size, max_text_bytes))
                    break

    if text_range is not None:
        od_res = subprocess.run(
            [
                "objdump",
                "-d",
                "--no-show-raw-insn",
                f"--start-address=0x{text_range[0]:x}",
                f"--stop-address=0x{text_range[1]:x}",
                str(elf_path),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        if od_res.returncode == 0:
            cur_name = ""
            cur_lines: list[str] = []

            def _score_func(fname: str, lines: list[str]) -> None:
                nonlocal total_funcs, o0_funcs
                if not fname or fname in _CRT_FUNCS or "@plt" in fname or ".plt" in fname:
                    return
                if len(lines) < 4:
                    return
                total_funcs += 1
                head_lines = lines[:10]
                head = "\n".join(head_lines)
                if "mov    %rsp,%rbp" in head:
                    # Exclude GCC/Clang stack-canary stores (`mov %fs:0x28,%reg; mov %reg,-0x8(%rbp)`)
                    # emitted even at -O3 when -fno-omit-frame-pointer is active.
                    non_canary = [
                        ln
                        for idx, ln in enumerate(head_lines)
                        if not (idx > 0 and "%fs:0x28" in head_lines[idx - 1])
                    ]
                    if _O0_SPILL_RE.search("\n".join(non_canary)):
                        o0_funcs += 1

            for line in od_res.stdout.splitlines():
                if line.endswith(">:"):
                    _score_func(cur_name, cur_lines)
                    lt = line.rfind("<")
                    cur_name = line[lt + 1 : -2] if lt != -1 else ""
                    cur_lines = []
                elif "\t" in line and len(cur_lines) < 12:
                    cur_lines.append(line)
            _score_func(cur_name, cur_lines)

    ratio = (o0_funcs / total_funcs) if total_funcs > 0 else 0.0
    likely_o0 = (
        dwarf_o0
        or (total_funcs >= 2 and ratio >= 0.45)
        or (total_funcs == 1 and o0_funcs == 1)
    )
    return {
        "likely_o0": likely_o0,
        "o0_funcs": o0_funcs,
        "total_funcs": total_funcs,
        "ratio": round(ratio, 3),
        "dwarf_o0": dwarf_o0,
    }


def inspect_wheel_o0_and_borrow(
    wheel_path: Path,
    *,
    max_o0_exts: int = 12,
) -> dict[str, object]:
    """Scan a wheel's native extensions for -O0 compilation and _PyBorrow_* symbol imports."""
    o0_extensions: list[dict[str, object]] = []
    borrow_symbols: set[str] = set()
    ext_count = 0

    with tempfile.TemporaryDirectory(prefix="pyjit-o0scan-") as tmpdir:
        tmp = Path(tmpdir)
        with zipfile.ZipFile(wheel_path, "r") as zf:
            so_files = [
                n for n in zf.namelist()
                if (n.endswith(".so") or ".so." in Path(n).name) and not is_bundled_shared_lib(n)
            ]
            ext_count = len(so_files)
            for idx, name in enumerate(so_files):
                zf.extract(name, tmp)
                extracted = tmp / name
                nm_res = subprocess.run(
                    ["nm", "-D", "-u", str(extracted)],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                if nm_res.returncode == 0:
                    for line in nm_res.stdout.splitlines():
                        parts = line.split()
                        if not parts:
                            continue
                        sym = parts[-1].split("@")[0]
                        if "_PyBorrow" in sym:
                            borrow_symbols.add(sym)
                if idx < max_o0_exts:
                    opt_info = inspect_elf_optimization(extracted)
                    if opt_info["likely_o0"]:
                        o0_extensions.append({"ext": name, **opt_info})

    return {
        "wheel": wheel_path.name,
        "ext_count": ext_count,
        "likely_o0": bool(o0_extensions),
        "o0_extensions": o0_extensions,
        "borrow_symbols": sorted(borrow_symbols),
    }


def verify_wheel(
    wheel_path: Path,
    python_exe: Path = DEFAULT_PYTHON,
    *,
    expect_native: bool | None = None,
    exported_syms: set[str] | None = None,
    check_o0: bool = True,
    fail_on_o0: bool = True,
) -> dict[str, object]:
    """Verify wheel ABI suffix, undefined Py* symbols, shared library linkage, and -O0 sanity."""
    info = get_python_info(python_exe)
    ext_suffix = info["ext_suffix"]
    if exported_syms is None:
        exported_syms = get_exported_python_symbols(python_exe)

    errors: list[str] = []
    warnings: list[str] = []
    ext_modules: list[str] = []
    bundled_libs: list[str] = []
    o0_findings: list[dict[str, object]] = []

    with tempfile.TemporaryDirectory(prefix="pyjit-verify-") as tmpdir:
        tmp = Path(tmpdir)
        with zipfile.ZipFile(wheel_path, "r") as zf:
            names = zf.namelist()
            so_files = [n for n in names if n.endswith(".so") or ".so." in Path(n).name]
            for name in so_files:
                zf.extract(name, tmp)

        o0_checked = 0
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
                if check_o0 and o0_checked < 12:
                    o0_checked += 1
                    opt_info = inspect_elf_optimization(extracted)
                    if opt_info["likely_o0"]:
                        finding = {"ext": name, **opt_info}
                        o0_findings.append(finding)
                        msg = (
                            f"{name} appears compiled at -O0 "
                            f"(prologue spills: {opt_info['o0_funcs']}/{opt_info['total_funcs']}="
                            f"{float(opt_info['ratio']):.0%}, dwarf_o0={opt_info['dwarf_o0']})"
                        )
                        if fail_on_o0:
                            errors.append(msg)
                        else:
                            warnings.append(msg)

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
        "o0_findings": o0_findings,
        "warnings": warnings,
    }


_PY_EXT_RE = re.compile(r"\.(?:cpython|abi3|pypy|boilvalrc)[^/]*\.so$")


def _parse_wheel_tags(filename: str) -> tuple[str, str, str] | None:
    if not filename.endswith(".whl"):
        return None
    parts = filename[:-4].split("-")
    if len(parts) < 5:
        return None
    return parts[-3], parts[-2], parts[-1]


def is_tier0_linux_wheel_filename(filename: str) -> bool:
    """Return True if wheel filename is a Tier 0 Linux x86_64 `py3-none-manylinux*` / `linux_x86_64` wheel."""
    tags = _parse_wheel_tags(filename)
    if tags is None:
        return False
    py_tag, abi_tag, plat_tag = tags
    if abi_tag != "none":
        return False
    py_parts = py_tag.split(".")
    if "py3" not in py_parts or any(p.startswith("cp") for p in py_parts):
        return False
    plat_parts = plat_tag.split(".")
    return any(
        p == "linux_x86_64" or ("manylinux" in p and "x86_64" in p)
        for p in plat_parts
    )


def is_tier0_wheel_filename(filename: str) -> bool:
    """Return True if wheel filename is eligible for Tier 0 verification (Linux x86_64 or none-any)."""
    if filename.endswith("-none-any.whl"):
        return True
    return is_tier0_linux_wheel_filename(filename)


def verify_tier0_wheel(wheel_path: Path) -> dict[str, object]:
    """Verify a Tier 0 wheel has `none` ABI, zero Python C-API extensions, and zero `Py*`/`_Py*` imports."""
    if not is_tier0_wheel_filename(wheel_path.name):
        raise ValueError(
            f"Tier 0 rejected {wheel_path.name}: must be a py3-none-manylinux*x86_64*, "
            f"py3-none-linux_x86_64, or *-none-any wheel (never cp3*/abi3)."
        )

    errors: list[str] = []
    elf_files: list[str] = []

    with tempfile.TemporaryDirectory(prefix="pyjit-tier0-") as tmpdir:
        tmp = Path(tmpdir)
        with zipfile.ZipFile(wheel_path, "r") as zf:
            for name in zf.namelist():
                if name.endswith("/"):
                    continue
                if _PY_EXT_RE.search(name):
                    errors.append(f"Python C-API extension filename found: {name}")
                if name.endswith(".dist-info/WHEEL"):
                    wheel_meta = zf.read(name).decode("utf-8", errors="replace")
                    for line in wheel_meta.splitlines():
                        if line.startswith("Tag:"):
                            tag_val = line.split(":", 1)[1].strip()
                            tparts = tag_val.split("-")
                            if len(tparts) != 3 or tparts[1] != "none" or tparts[0].startswith("cp"):
                                errors.append(f"Disallowed WHEEL Tag in metadata: {tag_val}")
                with zf.open(name, "r") as fp:
                    magic = fp.read(4)
                if magic == b"\x7fELF":
                    elf_files.append(name)
                    zf.extract(name, tmp)

        for name in elf_files:
            extracted = tmp / name
            # Check undefined dynamic symbols via `nm -D -u` (works on stripped ELFs too;
            # static binaries have no .dynsym and therefore zero dynamic Py* imports).
            nm_res = subprocess.run(
                ["nm", "-D", "-u", str(extracted)],
                capture_output=True,
                text=True,
                check=False,
            )
            if nm_res.returncode == 0:
                py_syms: list[str] = []
                for line in nm_res.stdout.splitlines():
                    parts = line.split()
                    if not parts:
                        continue
                    sym = parts[-1].split("@")[0]
                    if sym.startswith("Py") or sym.startswith("_Py"):
                        py_syms.append(sym)
                if py_syms:
                    errors.append(
                        f"ELF {name} imports {len(py_syms)} Python C-API symbol(s): "
                        + ", ".join(sorted(set(py_syms))[:15])
                    )
            else:
                # Confirm static / non-dynamic ELF via `readelf -d` before allowing `nm` non-zero exit.
                re_res = subprocess.run(
                    ["readelf", "-d", str(extracted)],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                if "There is no dynamic section in this file" not in re_res.stdout:
                    # Also check if `nm` just reported "no symbols" on a dynamic ELF without dynsym
                    if "no symbols" not in nm_res.stderr.lower():
                        errors.append(
                            f"Failed to inspect ELF dynamic symbols for {name}: {nm_res.stderr.strip()}"
                        )

    if errors:
        raise ValueError(
            f"Tier 0 verification failed for {wheel_path.name}:\n  - " + "\n  - ".join(errors)
        )

    return {
        "wheel": str(wheel_path),
        "tier0_verified": True,
        "elf_files": elf_files,
        "py_symbols": 0,
    }


def load_tier0_config(config_path: Path = TIER0_CONFIG) -> dict[str, dict[str, object]]:
    """Load declarative Tier 0 allowlist from `tier0.toml`."""
    if not config_path.is_file():
        return {}
    raw = tomllib.loads(config_path.read_text(encoding="utf-8"))
    pkgs = raw.get("packages", {})
    out: dict[str, dict[str, object]] = {}
    for name, cfg in pkgs.items():
        norm = re.sub(r"[-_.]+", "-", name).lower().strip("-")
        out[norm] = dict(cfg) if isinstance(cfg, dict) else {}
    return out


def fetch_tier0_wheels(
    out_dir: Path = DEFAULT_WHEELHOUSE,
    work_dir: Path = DEFAULT_WORK,
    config_path: Path = TIER0_CONFIG,
    only: set[str] | None = None,
) -> list[Path]:
    """Fetch, verify (zero Py* symbols), and publish pinned Tier 0 wheels from `tier0.toml`."""
    cfg = load_tier0_config(config_path)
    out_dir.mkdir(parents=True, exist_ok=True)
    cache_dir = work_dir / "tier0-cache"
    cache_dir.mkdir(parents=True, exist_ok=True)

    norm_only = {re.sub(r"[-_.]+", "-", n).lower().strip("-") for n in only} if only else None
    fetched: list[Path] = []

    for norm_name, entry in sorted(cfg.items()):
        if norm_only and norm_name not in norm_only:
            continue
        version = entry.get("version")
        if not version:
            if norm_only:
                raise ValueError(f"Tier 0 package '{norm_name}' has no pinned version in {config_path}")
            continue
        version = str(version)

        norm_dist = norm_name.replace("-", "_")
        existing = [
            whl
            for whl in sorted(out_dir.glob("*.whl"))
            if whl.name.split("-")[0].lower() == norm_dist
            and whl.name.split("-")[1] == version
            and is_tier0_wheel_filename(whl.name)
        ]
        if existing:
            res = verify_tier0_wheel(existing[0])
            print(
                f"[tier0] {norm_name}=={version} already present: {existing[0].name} "
                f"(ELFs={len(res['elf_files'])}, Py*=0)"
            )
            fetched.append(existing[0])
            continue

        url = f"https://pypi.org/pypi/{norm_name}/{version}/json"
        req = urllib.request.Request(url, headers={"User-Agent": "pyjit-ports/1.0"})
        with urllib.request.urlopen(req, timeout=60) as resp:
            meta = json.loads(resp.read().decode("utf-8"))

        linux_candidates = []
        any_candidates = []
        for item in meta.get("urls", []):
            fn = item.get("filename", "")
            if is_tier0_linux_wheel_filename(fn):
                linux_candidates.append(item)
            elif fn.endswith("-none-any.whl"):
                any_candidates.append(item)

        # Prefer manylinux2014 / lower glibc manylinux_2_17 if multiple exist
        def _plat_rank(item: dict) -> tuple[int, str]:
            fn = item["filename"]
            if "manylinux2014" in fn or "manylinux_2_17" in fn:
                return (0, fn)
            if "manylinux" in fn:
                return (1, fn)
            return (2, fn)

        selected = None
        if linux_candidates:
            linux_candidates.sort(key=_plat_rank)
            selected = linux_candidates[0]
        elif any_candidates:
            selected = any_candidates[0]
        else:
            raise RuntimeError(
                f"No Tier 0 py3-none-manylinux*x86_64* or *-none-any wheel found on PyPI for {norm_name}=={version}"
            )

        target_cache = cache_dir / selected["filename"]
        expected_sha = selected.get("digests", {}).get("sha256")
        if not (
            target_cache.is_file()
            and (not expected_sha or hashlib.sha256(target_cache.read_bytes()).hexdigest() == expected_sha)
        ):
            req = urllib.request.Request(selected["url"], headers={"User-Agent": "pyjit-ports/1.0"})
            with urllib.request.urlopen(req, timeout=180) as resp:
                data = resp.read()
            if expected_sha:
                actual = hashlib.sha256(data).hexdigest()
                if actual != expected_sha:
                    raise RuntimeError(f"SHA256 mismatch for {selected['filename']}")
            tmp = target_cache.with_suffix(".whl.tmp")
            tmp.write_bytes(data)
            tmp.replace(target_cache)

        res = verify_tier0_wheel(target_cache)
        for old in out_dir.glob("*.whl"):
            if old.name.split("-")[0].lower() == norm_dist:
                old.unlink()
        dst = out_dir / target_cache.name
        shutil.copy2(target_cache, dst)
        print(
            f"[tier0] {norm_name}=={version} -> {dst.name} "
            f"(ELFs={len(res['elf_files'])}, Py*=0)"
        )
        fetched.append(dst)

    return fetched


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
                            if ";" in line and ";" not in replacement:
                                marker = line.split(";", 1)[1]
                                new_lines.append(f"Requires-Dist: {replacement};{marker}")
                            else:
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
        # Skip if a native PyJIT wheel already exists in out_dir for this package
        existing_native = [
            whl
            for whl in out_dir.glob("*.whl")
            if whl.name.split("-")[0].lower() == norm.lower()
            and not whl.name.endswith("-none-any.whl")
        ]
        if existing_native:
            print(f"[pure-fallback] {name}=={version} skipped (native wheel present: {existing_native[0].name})")
            built.append(existing_native[0])
            continue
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

    p_ver = sub.add_parser("verify", help="Verify wheel ABI suffix, symbols, and -O0 sanity against PyJIT")
    p_ver.add_argument("wheel", type=Path)
    p_ver.add_argument("--python", type=Path, default=DEFAULT_PYTHON)
    p_ver.add_argument("--expect-native", action="store_true", default=None)
    p_ver.add_argument("--expect-pure", action="store_true")
    p_ver.add_argument("--allow-o0", action="store_true", help="Warn instead of failing if -O0 ELF is detected")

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

    p_t0v = sub.add_parser("verify-tier0", help="Verify a Tier 0 wheel has zero Py* symbols")
    p_t0v.add_argument("wheel", type=Path)

    p_t0f = sub.add_parser("fetch-tier0", help="Fetch and verify pinned Tier 0 wheels from tier0.toml")
    p_t0f.add_argument("packages", nargs="*", help="Optional subset of Tier 0 packages")
    p_t0f.add_argument("--outdir", type=Path, default=DEFAULT_WHEELHOUSE)
    p_t0f.add_argument("--work-dir", type=Path, default=DEFAULT_WORK)
    p_t0f.add_argument("--config", type=Path, default=TIER0_CONFIG)

    args = parser.parse_args()
    if args.cmd == "verify":
        expect = False if args.expect_pure else args.expect_native
        res = verify_wheel(args.wheel, args.python, expect_native=expect, fail_on_o0=not args.allow_o0)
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
    elif args.cmd == "verify-tier0":
        res = verify_tier0_wheel(args.wheel)
        print(json.dumps(res, indent=2))
    elif args.cmd == "fetch-tier0":
        only = set(args.packages) if args.packages else None
        fetch_tier0_wheels(args.outdir, args.work_dir, args.config, only=only)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
