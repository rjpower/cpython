#!/usr/bin/env python3
"""Fail-closed ELF and GLIBC floor audit helpers for python-jit release pipelines.

Single source of truth imported by `package_standalone.py`, `build_manylinux_wheel.py`,
and `stage_r2.py`. Every inspection failure (missing `readelf`/`ldd`, unreadable file,
timeout, non-zero exit status, malformed/truncated ELF, or GLIBC ceiling violation)
raises `ElfAuditError` instead of silently treating unreadable files as compliant.

Stdlib only.
"""

from __future__ import annotations

import re
import shutil
import subprocess
import tarfile
import tempfile
import zipfile
from dataclasses import dataclass
from pathlib import Path

_GLIBC_VER_RE = re.compile(r"GLIBC_(\d+)\.(\d+)(?:\.(\d+))?")
_ELF_MACHINE_RE = re.compile(r"^\s*Machine:\s*(.+?)\s*$", re.MULTILINE)
_ELF_TYPE_RE = re.compile(r"^\s*Type:\s*(.+?)\s*$", re.MULTILINE)
_LDD_LINE_RE = re.compile(r"^\s*(\S+)\s*=>\s*(.+?)\s*(?:\(0x[0-9a-fA-F]+\))?\s*$")
_LDD_DIRECT_RE = re.compile(r"^\s*(/\S+)\s*\(0x[0-9a-fA-F]+\)\s*$")

_LINKER_SCRIPT_PREFIXES = (
    b"/* GNU ld script",
    b"GROUP",
    b"INPUT",
    b"OUTPUT_FORMAT",
)


class ElfAuditError(RuntimeError):
    """Raised when an ELF inspection fails or violates the configured GLIBC ceiling."""


@dataclass(frozen=True)
class ElfAudit:
    path: str
    machine: str
    elf_type: str
    glibc_versions: tuple[str, ...]
    max_glibc: str | None

    @property
    def max_glibc_label(self) -> str:
        return f"GLIBC_{self.max_glibc}" if self.max_glibc else "none"


@dataclass(frozen=True)
class ContainerElfAudit:
    source: str
    elf_count: int
    max_glibc: str | None
    elfs: dict[str, ElfAudit]

    @property
    def max_glibc_label(self) -> str:
        return f"GLIBC_{self.max_glibc}" if self.max_glibc else "none"


def parse_glibc_version(ver: str) -> tuple[int, ...]:
    """Parse a GLIBC version string such as '2.34' or 'GLIBC_2.34' into an int tuple."""
    clean = ver.strip()
    if clean.upper().startswith("GLIBC_"):
        clean = clean[6:]
    if not clean:
        raise ValueError(f"Empty GLIBC version string: {ver!r}")
    try:
        parts = tuple(int(p) for p in clean.split("."))
    except ValueError as exc:
        raise ValueError(f"Invalid GLIBC version string: {ver!r}") from exc
    return parts


def _require_tool(name: str) -> str:
    tool = shutil.which(name)
    if not tool:
        raise ElfAuditError(f"Required binary `{name}` not found in PATH")
    return tool


def _is_so_filename(name: str) -> bool:
    return name.endswith(".so") or ".so." in name


def _is_gnu_ld_script(head: bytes) -> bool:
    stripped = head.lstrip()
    return any(stripped.startswith(prefix) for prefix in _LINKER_SCRIPT_PREFIXES)


def audit_elf_file(
    elf_path: Path,
    *,
    rel_path: str | None = None,
    max_glibc: str | None = None,
    timeout: int = 30,
) -> ElfAudit:
    """Fail-closed ELF header + symbol-version audit of a single file via `readelf -h -V`."""
    label = rel_path or str(elf_path)
    readelf = _require_tool("readelf")

    if not elf_path.is_file():
        raise ElfAuditError(f"ELF target does not exist or is not a regular file: {label}")

    try:
        with elf_path.open("rb") as f:
            magic = f.read(4)
    except OSError as exc:
        raise ElfAuditError(f"Unable to read ELF file {label}: {exc}") from exc

    if magic != b"\x7fELF":
        raise ElfAuditError(f"File {label} is not a valid ELF binary (magic={magic!r})")

    try:
        res = subprocess.run(
            [readelf, "-h", "-V", str(elf_path)],
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
    except subprocess.TimeoutExpired as exc:
        raise ElfAuditError(f"`readelf -h -V` timed out after {timeout}s on {label}") from exc
    except OSError as exc:
        raise ElfAuditError(f"Failed to execute `readelf` on {label}: {exc}") from exc

    if res.returncode != 0:
        err_detail = (res.stderr or res.stdout).strip().splitlines()[:3]
        raise ElfAuditError(
            f"`readelf -h -V` failed (rc={res.returncode}) on {label}: {' | '.join(err_detail)}"
        )

    if "readelf: Error:" in res.stderr:
        err_detail = res.stderr.strip().splitlines()[:3]
        raise ElfAuditError(
            f"`readelf -h -V` reported errors on {label}: {' | '.join(err_detail)}"
        )

    if "ELF Header:" not in res.stdout:
        raise ElfAuditError(f"`readelf -h -V` produced unparseable output (no ELF Header) for {label}")

    m_mach = _ELF_MACHINE_RE.search(res.stdout)
    m_type = _ELF_TYPE_RE.search(res.stdout)
    if not m_mach or not m_type:
        raise ElfAuditError(f"Could not parse ELF Machine/Type header fields for {label}")

    versions = sorted(
        {
            f"{m.group(1)}.{m.group(2)}" + (f".{m.group(3)}" if m.group(3) else "")
            for m in _GLIBC_VER_RE.finditer(res.stdout)
        },
        key=parse_glibc_version,
    )
    highest = versions[-1] if versions else None

    if max_glibc is not None and highest is not None:
        if parse_glibc_version(highest) > parse_glibc_version(max_glibc):
            raise ElfAuditError(
                f"GLIBC ceiling violation in {label}: requires GLIBC_{highest} > GLIBC_{max_glibc}"
            )

    return ElfAudit(
        path=label,
        machine=m_mach.group(1),
        elf_type=m_type.group(1),
        glibc_versions=tuple(versions),
        max_glibc=highest,
    )


def audit_directory(
    root: Path,
    *,
    source_label: str | None = None,
    max_glibc: str | None = None,
    timeout: int = 30,
) -> ContainerElfAudit:
    """Fail-closed audit of every ELF binary under `root`."""
    if not root.is_dir():
        raise ElfAuditError(f"Audit directory does not exist: {root}")

    limit = parse_glibc_version(max_glibc) if max_glibc is not None else None
    elfs: dict[str, ElfAudit] = {}
    violations: list[tuple[str, str]] = []
    max_seen: str | None = None

    for path in sorted(root.rglob("*")):
        if path.is_symlink() or path.is_dir():
            continue
        rel = path.relative_to(root).as_posix()
        try:
            with path.open("rb") as f:
                head = f.read(64)
        except OSError as exc:
            raise ElfAuditError(f"Unable to read file during ELF audit ({rel}): {exc}") from exc

        if head.startswith(b"\x7fELF"):
            rec = audit_elf_file(path, rel_path=rel, max_glibc=None, timeout=timeout)
            elfs[rel] = rec
            if rec.max_glibc is not None:
                if max_seen is None or parse_glibc_version(rec.max_glibc) > parse_glibc_version(max_seen):
                    max_seen = rec.max_glibc
                if limit is not None and parse_glibc_version(rec.max_glibc) > limit:
                    violations.append((rel, rec.max_glibc))
        elif _is_so_filename(path.name) and not _is_gnu_ld_script(head):
            raise ElfAuditError(
                f"Shared-object file {rel} is not a valid ELF binary (magic={head[:4]!r})"
            )

    if violations:
        detail = ", ".join(f"{p}=GLIBC_{v}" for p, v in violations)
        raise ElfAuditError(
            f"GLIBC floor violation in {source_label or root} (limit GLIBC_{max_glibc}): {detail}"
        )

    return ContainerElfAudit(
        source=source_label or str(root),
        elf_count=len(elfs),
        max_glibc=max_seen,
        elfs=elfs,
    )


def audit_wheel(
    wheel_path: Path,
    *,
    max_glibc: str | None = None,
    timeout: int = 30,
) -> ContainerElfAudit:
    """Fail-closed ELF & GLIBC audit of every binary inside a wheel archive."""
    if not wheel_path.is_file():
        raise ElfAuditError(f"Wheel file not found: {wheel_path}")
    with tempfile.TemporaryDirectory(prefix="pyjit-elf-whl-") as tmp_str:
        tmp = Path(tmp_str)
        try:
            with zipfile.ZipFile(wheel_path, "r") as zf:
                zf.extractall(tmp)
        except (zipfile.BadZipFile, OSError) as exc:
            raise ElfAuditError(f"Failed to extract wheel {wheel_path.name}: {exc}") from exc
        return audit_directory(
            tmp,
            source_label=wheel_path.name,
            max_glibc=max_glibc,
            timeout=timeout,
        )


def audit_tarball(
    tarball_path: Path,
    *,
    max_glibc: str | None = None,
    timeout: int = 30,
    extract_timeout: int = 120,
) -> ContainerElfAudit:
    """Fail-closed ELF & GLIBC audit of every binary inside a `.tar.zst` or `.tar.gz` tarball."""
    if not tarball_path.is_file():
        raise ElfAuditError(f"Tarball file not found: {tarball_path}")
    with tempfile.TemporaryDirectory(prefix="pyjit-elf-tb-") as tmp_str:
        tmp = Path(tmp_str)
        if tarball_path.name.endswith(".tar.zst"):
            tar_bin = _require_tool("tar")
            _require_tool("zstd")
            try:
                res = subprocess.run(
                    [tar_bin, "-I", "zstd", "-xf", str(tarball_path), "-C", str(tmp)],
                    capture_output=True,
                    text=True,
                    timeout=extract_timeout,
                    check=False,
                )
            except subprocess.TimeoutExpired as exc:
                raise ElfAuditError(
                    f"Extracting {tarball_path.name} timed out after {extract_timeout}s"
                ) from exc
            if res.returncode != 0:
                raise ElfAuditError(
                    f"Failed to extract {tarball_path.name} (rc={res.returncode}): {res.stderr.strip()}"
                )
        elif tarball_path.name.endswith(".tar.gz") or tarball_path.name.endswith(".tgz"):
            try:
                with tarfile.open(tarball_path, "r:gz") as tf:
                    tf.extractall(tmp, filter="data")
            except (tarfile.TarError, OSError) as exc:
                raise ElfAuditError(f"Failed to extract {tarball_path.name}: {exc}") from exc
        else:
            raise ElfAuditError(f"Unsupported tarball format for ELF audit: {tarball_path.name}")

        return audit_directory(
            tmp,
            source_label=tarball_path.name,
            max_glibc=max_glibc,
            timeout=timeout,
        )


def inspect_ldd_deps(
    elf_path: Path,
    *,
    baseline_libs: frozenset[str],
    timeout: int = 30,
) -> tuple[set[str], dict[str, str], list[str]]:
    """Fail-closed `ldd` dependency inspection for a single ELF."""
    ldd_bin = _require_tool("ldd")
    try:
        res = subprocess.run(
            [ldd_bin, str(elf_path)],
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
    except subprocess.TimeoutExpired as exc:
        raise ElfAuditError(f"`ldd` timed out after {timeout}s on {elf_path}") from exc
    except OSError as exc:
        raise ElfAuditError(f"Failed to execute `ldd` on {elf_path}: {exc}") from exc

    if res.returncode != 0:
        combined = (res.stderr or res.stdout).strip()
        if "not a dynamic executable" in combined or "statically linked" in combined:
            return set(), {}, []
        raise ElfAuditError(f"`ldd` failed (rc={res.returncode}) on {elf_path}: {combined}")

    glibc_libs: set[str] = set()
    external_libs: dict[str, str] = {}
    missing: list[str] = []
    for line in res.stdout.splitlines():
        m = _LDD_LINE_RE.match(line)
        if m:
            soname, rhs = m.group(1), m.group(2).strip()
            if rhs == "not found":
                missing.append(soname)
            elif soname in baseline_libs:
                glibc_libs.add(soname)
            else:
                external_libs.setdefault(soname, rhs)
            continue
        dm = _LDD_DIRECT_RE.match(line)
        if dm:
            lib_name = Path(dm.group(1)).name
            if lib_name in baseline_libs:
                glibc_libs.add(lib_name)
    return glibc_libs, external_libs, missing
