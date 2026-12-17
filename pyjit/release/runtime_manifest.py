#!/usr/bin/env python3
"""Runtime-to-wheel identity manifest and verification helpers for python-jit R2 releases.

Emits and verifies `runtime-manifest.json` alongside standalone runtime tarballs,
verifies wheel ABI tags & extension suffixes after `auditwheel repair`, and validates
ordered per-wheel stage proofs in `.stamps/<port>.stamp.json`.

Stdlib only.
"""

from __future__ import annotations

import hashlib
import json
import subprocess
import zipfile
from datetime import datetime, timezone
from pathlib import Path

RUNTIME_MANIFEST_FILENAME = "runtime-manifest.json"
REQUIRED_STAGE_ORDER = (
    "built",
    "repaired",
    "abi_verified",
    "elf_verified",
    "smoke_verified",
    "releasable",
)
REQUIRED_RUNTIME_MANIFEST_KEYS = (
    "runtime_commit",
    "tarball",
    "tarball_sha256",
    "python_bin_sha256",
    "headers_tree_sha256",
    "soabi",
    "ext_suffix",
    "glibc_max",
    "elf_count",
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def compute_headers_tree_sha256(prefix: Path) -> tuple[str, int]:
    """Deterministically hash all files under `<prefix>/include/`."""
    include_dir = prefix / "include"
    if not include_dir.is_dir():
        raise FileNotFoundError(f"Runtime include directory not found: {include_dir}")

    h = hashlib.sha256()
    count = 0
    for path in sorted(include_dir.rglob("*")):
        if path.is_dir() or path.is_symlink():
            continue
        rel = path.relative_to(include_dir).as_posix()
        data = path.read_bytes()
        h.update(rel.encode("utf-8"))
        h.update(b"\x00")
        h.update(str(len(data)).encode("ascii"))
        h.update(b"\x00")
        h.update(data)
        h.update(b"\x00")
        count += 1

    if count == 0:
        raise RuntimeError(f"No header files found under {include_dir}")
    return h.hexdigest(), count


def probe_runtime(python_exe: Path, *, timeout: int = 30) -> dict[str, object]:
    """Query version, SOABI, EXT_SUFFIX, architecture, and git info from `python_exe`."""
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
    out = subprocess.check_output([str(python_exe), "-c", code], text=True, timeout=timeout)
    return json.loads(out.strip())


def extract_runtime_commit(runtime: dict[str, object]) -> str:
    git_info = runtime.get("_git")
    if isinstance(git_info, (list, tuple)) and len(git_info) >= 3 and str(git_info[2]).strip():
        return str(git_info[2]).strip()
    raise RuntimeError(f"Could not extract runtime commit from sys._git={git_info!r}")


def build_runtime_manifest(
    *,
    prefix: Path,
    python_exe: Path,
    runtime: dict[str, object],
    tarball_name: str,
    tarball_sha256: str,
    tarball_size: int,
    glibc_max: str,
    glibc_limit: str | None,
    elf_count: int,
    bundled_libs: list[str],
    packaged_python_bin_sha256: str | None = None,
) -> dict[str, object]:
    headers_sha, headers_count = compute_headers_tree_sha256(prefix)
    commit = extract_runtime_commit(runtime)
    soabi = str(runtime.get("soabi") or "")
    ext_suffix = str(runtime.get("ext_suffix") or "")
    if not soabi or not ext_suffix:
        raise RuntimeError(f"Runtime missing SOABI/EXT_SUFFIX: soabi={soabi!r}, ext_suffix={ext_suffix!r}")

    manifest: dict[str, object] = {
        "schema_version": 1,
        "generated_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "runtime_commit": commit,
        "runtime_git": list(runtime.get("_git") or []),  # type: ignore[arg-type]
        "python_version": str(runtime.get("version") or ""),
        "tarball": tarball_name,
        "tarball_sha256": tarball_sha256,
        "tarball_size": tarball_size,
        "python_bin_sha256": sha256_file(python_exe),
        "headers_tree_sha256": headers_sha,
        "headers_file_count": headers_count,
        "soabi": soabi,
        "ext_suffix": ext_suffix,
        "glibc_max": glibc_max,
        "glibc_limit": f"GLIBC_{glibc_limit}" if glibc_limit else None,
        "elf_count": elf_count,
        "bundled_libs": list(bundled_libs),
    }
    if packaged_python_bin_sha256:
        manifest["packaged_python_bin_sha256"] = packaged_python_bin_sha256
    return manifest


def load_runtime_manifest(path: Path) -> dict[str, object]:
    if not path.is_file():
        raise FileNotFoundError(f"runtime-manifest.json not found: {path}")
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise RuntimeError(f"Malformed runtime-manifest.json at {path}: {exc}") from exc
    if not isinstance(data, dict):
        raise RuntimeError(f"runtime-manifest.json must be a JSON object: {path}")
    missing = [k for k in REQUIRED_RUNTIME_MANIFEST_KEYS if k not in data or data[k] in (None, "")]
    if missing:
        raise RuntimeError(f"runtime-manifest.json at {path} missing required keys: {', '.join(missing)}")
    return data


def verify_python_matches_manifest(python_exe: Path, manifest: dict[str, object]) -> dict[str, object]:
    """Prove that `python_exe` and its prefix headers match `runtime-manifest.json`."""
    python_resolved = python_exe.resolve()
    prefix = python_resolved.parent.parent
    runtime = probe_runtime(python_resolved)
    commit = extract_runtime_commit(runtime)
    soabi = str(runtime.get("soabi") or "")
    ext_suffix = str(runtime.get("ext_suffix") or "")
    bin_sha = sha256_file(python_resolved)
    headers_sha, _ = compute_headers_tree_sha256(prefix)

    checks = [
        ("runtime_commit", commit, str(manifest["runtime_commit"])),
        ("soabi", soabi, str(manifest["soabi"])),
        ("ext_suffix", ext_suffix, str(manifest["ext_suffix"])),
        ("python_bin_sha256", bin_sha, str(manifest["python_bin_sha256"])),
        ("headers_tree_sha256", headers_sha, str(manifest["headers_tree_sha256"])),
    ]
    mismatches = [f"{k}: actual={a} != manifest={m}" for k, a, m in checks if a != m]
    if mismatches:
        raise RuntimeError(
            f"Target interpreter {python_resolved} does not match runtime-manifest.json: "
            + "; ".join(mismatches)
        )
    return runtime


def verify_wheel_abi(
    wheel_path: Path,
    *,
    soabi: str,
    ext_suffix: str,
) -> dict[str, object]:
    """Verify wheel filename tags and every contained extension `.so` suffix."""
    if not wheel_path.is_file():
        raise RuntimeError(f"Wheel file not found for ABI verification: {wheel_path}")
    name = wheel_path.name
    if not name.endswith(".whl"):
        raise RuntimeError(f"Not a wheel filename: {name}")
    parts = name[:-4].split("-")
    if len(parts) < 5:
        raise RuntimeError(f"Malformed wheel filename: {name}")
    py_tag, abi_tag, plat_tag = parts[-3], parts[-2], parts[-1]
    is_pure = (abi_tag == "none" and plat_tag == "any")

    ext_modules: list[str] = []
    bundled_libs: list[str] = []
    violations: list[str] = []

    with zipfile.ZipFile(wheel_path, "r") as zf:
        for member in sorted(zf.namelist()):
            base = Path(member).name
            if not (base.endswith(".so") or ".so." in base):
                continue
            if ".abi3.so" in base:
                violations.append(f"forbidden abi3 extension: {member}")
                continue
            if member.endswith(ext_suffix):
                ext_modules.append(member)
                continue
            if ".libs/" in member or "/lib/" in member or base.startswith("lib"):
                bundled_libs.append(member)
                continue
            violations.append(f"unexpected extension suffix (expected *{ext_suffix}): {member}")

    if not is_pure:
        if "manylinux" not in plat_tag:
            violations.append(f"non-manylinux platform tag on native wheel: {plat_tag}")
        if not ext_modules and not bundled_libs:
            violations.append("native-tagged wheel contains zero .so binaries")
    else:
        if ext_modules or bundled_libs:
            violations.append(f"pure-Python wheel unexpectedly contains .so binaries: {ext_modules + bundled_libs}")

    if violations:
        raise RuntimeError(f"Wheel ABI verification failed for {name} (soabi={soabi}): " + "; ".join(violations))

    return {
        "wheel": name,
        "is_pure": is_pure,
        "tags": f"{py_tag}-{abi_tag}-{plat_tag}",
        "ext_module_count": len(ext_modules),
        "bundled_lib_count": len(bundled_libs),
    }


def validate_wheel_stamp(
    stamp_path: Path,
    *,
    runtime_manifest: dict[str, object],
    expected_wheel_sha256: str | None = None,
) -> dict[str, object]:
    """Validate a `.stamp.json` file against `runtime-manifest.json` and ordered stage proofs."""
    if not stamp_path.is_file():
        raise RuntimeError(f"Missing wheel stamp: {stamp_path}")
    try:
        data = json.loads(stamp_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise RuntimeError(f"Malformed wheel stamp {stamp_path}: {exc}") from exc
    if not isinstance(data, dict):
        raise RuntimeError(f"Wheel stamp must be a JSON object: {stamp_path}")

    for key in ("runtime_commit", "headers_tree_sha256", "soabi"):
        if str(data.get(key) or "") != str(runtime_manifest[key]):
            raise RuntimeError(
                f"Stamp {stamp_path.name} {key} mismatch: "
                f"stamp={data.get(key)!r} != runtime-manifest={runtime_manifest[key]!r}"
            )

    stages = data.get("stages")
    if not isinstance(stages, dict):
        raise RuntimeError(f"Stamp {stamp_path.name} missing 'stages' proof object")
    for stage in REQUIRED_STAGE_ORDER:
        if stages.get(stage) is not True:
            raise RuntimeError(
                f"Stamp {stamp_path.name} failed ordered stage proof: stages.{stage}={stages.get(stage)!r}"
            )
    if data.get("releasable") is not True:
        raise RuntimeError(f"Stamp {stamp_path.name} is not releasable (releasable={data.get('releasable')!r})")

    if expected_wheel_sha256 is not None:
        stamp_sha = str(data.get("wheel_sha256") or "")
        if stamp_sha.lower() != expected_wheel_sha256.lower():
            raise RuntimeError(
                f"Stamp {stamp_path.name} wheel_sha256 mismatch: "
                f"stamp={stamp_sha} != actual={expected_wheel_sha256}"
            )

    return data
