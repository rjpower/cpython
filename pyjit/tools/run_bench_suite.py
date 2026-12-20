#!/usr/bin/env python3
"""Unified local-`main` benchmark orchestrator & version-keyed result cache.

Ensures every PyJIT benchmark suite (``pyperformance``, ``apps16``, ``real8``,
and ``showcase``) compares against our **local CPython `main`** checkout built
with the same Clang 21 + Full-LTO + PGO + BOLT 21 recipe, and caches both
upstream and PyJIT runs keyed deterministically by:

    (suite, role, git_sha, build_fingerprint, suite_script_sha256, cpu_pin, suite_params)

Cache layout:
    <cache_dir>/<suite>/<role>-<short_sha>-<key12>/
        results.json      Raw suite timing JSON
        provenance.json   Git SHA, sys._git, compiler/BOLT flags, host info, SHA-256 digests
        capture/          Optional v4 ASM + JIT telemetry (capture_bench_profiles.py)

On cache HIT (matching SHA, build fingerprint, suite scripts, and CPU pin):
    Reuses the verified cached JSON and skips rebuilding/rerunning.
On cache MISS (new PyJIT SHA, updated local `main` SHA, or recipe/script change):
    Triggers the matching build step (when ``--auto-build`` is active), runs the
    benchmark suite inside ``pyjit/tools/run_scoped.sh`` pinned to ``--cpu``,
    optionally captures v4 diagnostics via ``capture_bench_profiles.py``,
    verifies output SHA-256 digests, and atomically commits the cache entry.

Examples:
    # 1. Seed existing frozen local-main baselines (pyperformance + apps16):
    python3 pyjit/tools/run_bench_suite.py --seed-existing --dry-run
    python3 pyjit/tools/run_bench_suite.py --seed-existing

    # 2. Preview full 4-suite cache hit/miss & rebuild plan:
    python3 pyjit/tools/run_bench_suite.py --suites all --dry-run

    # 3. Build & cache local-main baselines for Real-8 & Showcase:
    python3 pyjit/tools/run_bench_suite.py --suites real8,showcase --roles upstream --cpu 15

    # 4. Run full 4-suite comparison + v4 ASM diagnostics + site export:
    python3 pyjit/tools/run_bench_suite.py --suites all --cpu 15 --capture-asm --export-site --iter iter45
"""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import math
import os
import platform
import re
import shlex
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import time
import uuid
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "pyjit" / "tools"
BENCH_PORTS_DIR = REPO_ROOT / "pyjit" / "ports" / "benchmarks"
DOCKER_DIR = REPO_ROOT / "pyjit" / "ports" / "docker"
RUN_SCOPED_SH = TOOLS_DIR / "run_scoped.sh"
CAPTURE_SCRIPT = TOOLS_DIR / "capture_bench_profiles.py"
EXPORT_SCRIPT = TOOLS_DIR / "export_site_data.py"

DEFAULT_UPSTREAM_REPO = Path("/home/power/code/cpython")
DEFAULT_TARGET_REPO = REPO_ROOT
DEFAULT_BUILD_ROOT = Path("/home/power/code/cpython/.worktrees/python-boil-the-ocean/build")
DEFAULT_UPSTREAM_BIN = DEFAULT_BUILD_ROOT / "main-bolt" / "python"
DEFAULT_TARGET_BIN = DEFAULT_BUILD_ROOT / "tj95-bolt" / "python"
DEFAULT_TARGET_PREFIX = DEFAULT_BUILD_ROOT / "tj95-pgo-prefix"
DEFAULT_WHEELHOUSE = DEFAULT_BUILD_ROOT / "ports-wheelhouse"
DEFAULT_ARROW_CPP_PREFIX = (
    DEFAULT_BUILD_ROOT
    / "ports-work-pyarrow2"
    / "container"
    / "arrow-cpp-23.0.1-s3-substrait-prefix"
)
DEFAULT_HO_DIR = DEFAULT_BUILD_ROOT / "pyjit-link-wave1" / "register-semantics59" / "tj95" / "ho"
DEFAULT_CACHE_DIR = DEFAULT_BUILD_ROOT / "bench-cache"
DEFAULT_SEED_DIR = Path(
    "/home/power/.gemini/antigravity-cli/brain/0b599bcd-6246-4b18-bd5d-33b22b1985ad/scratch"
)

ALL_SUITES: tuple[str, ...] = ("pyperformance", "apps16", "real8", "showcase")
ALL_ROLES: tuple[str, ...] = ("upstream", "pyjit")
REAL8_BENCHMARKS: tuple[str, ...] = (
    "api_json_validation",
    "orm_sqlite_analytics",
    "template_doc_render",
    "etl_parquet_pipeline",
    "ml_tabular_workflow",
    "nlp_text_protobuf",
    "graph_config_policy",
    "async_greenlet_broker",
)
SHOWCASE_KERNELS: tuple[str, ...] = (
    "numpy_seam_carving",
    "fixed_key_dict_marshal",
    "raytrace_spheres_vec3",
    "astar_grid_pathfinding",
    "bytecode_vm_and_expr_eval",
)
APPS16_BENCHMARKS: tuple[str, ...] = (
    "django_template",
    "mako",
    "chameleon",
    "sympy_expand",
    "sqlalchemy_declarative",
    "docutils",
    "html5lib",
    "tomli_loads",
    "sqlglot_optimize",
    "hexiom",
    "pyflate",
    "pprint_pformat",
    "argparse_many_optionals",
    "bpe_tokeniser",
    "networkx_k_core",
    "dulwich_log",
)

CACHE_SCHEMA_VERSION = 1
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")

SEED_CANDIDATES: dict[str, str] = {
    "pyperformance": "iter30_pyperformance_main_bolt.json",
    "apps16": "iter20_16_main_bolt.json",
}

HOST_SUITE_TIMEOUT_S = {
    "pyperformance": 7200,
    "apps16": 900,
    "real8": 3600,
    "showcase": 1800,
}

# ---- Hashing, git, and host inspection helpers ----


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_json(obj: Any) -> str:
    encoded = json.dumps(obj, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return sha256_bytes(encoded)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def hash_file_list(paths: list[Path], base: Path | None = None) -> tuple[str, list[dict[str, str]]]:
    """Hash a deterministic sorted list of files (relative path + content digest)."""
    records: list[dict[str, str]] = []
    h = hashlib.sha256()
    for p in sorted({path.resolve() for path in paths}):
        label = p.relative_to(base.resolve()).as_posix() if base and p.is_relative_to(base.resolve()) else p.name
        if p.is_file():
            digest = sha256_file(p)
        else:
            digest = "MISSING"
        records.append({"path": label, "sha256": digest})
        h.update(label.encode("utf-8"))
        h.update(b"\0")
        h.update(digest.encode("ascii"))
        h.update(b"\n")
    return h.hexdigest(), records


def git_info(repo: Path) -> dict[str, Any]:
    if not repo.exists():
        raise FileNotFoundError(f"Git repository not found: {repo}")
    full_sha = subprocess.check_output(
        ["git", "-C", str(repo), "rev-parse", "HEAD"],
        text=True,
        timeout=15,
    ).strip()
    short_sha = full_sha[:11]
    branch = subprocess.check_output(
        ["git", "-C", str(repo), "rev-parse", "--abbrev-ref", "HEAD"],
        text=True,
        timeout=15,
    ).strip()
    dirty_out = subprocess.check_output(
        ["git", "-C", str(repo), "status", "--porcelain", "--untracked-files=no"],
        text=True,
        timeout=15,
    ).strip()
    return {
        "repo": str(repo.resolve()),
        "git_sha": full_sha,
        "short_sha": short_sha,
        "branch": branch,
        "dirty": bool(dirty_out),
    }


def read_loadavg() -> tuple[float, float, float]:
    try:
        one, five, fifteen = os.getloadavg()
        return (round(one, 3), round(five, 3), round(fifteen, 3))
    except OSError:
        return (0.0, 0.0, 0.0)


def read_cpu_model() -> str:
    cpuinfo = Path("/proc/cpuinfo")
    if cpuinfo.is_file():
        for line in cpuinfo.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.lower().startswith("model name"):
                _, _, val = line.partition(":")
                return val.strip()
    return platform.processor() or platform.machine()


def host_metadata(cpu_pin: str) -> dict[str, Any]:
    return {
        "hostname": socket.gethostname(),
        "kernel": platform.release(),
        "machine": platform.machine(),
        "cpu_model": read_cpu_model(),
        "cpu_count": os.cpu_count(),
        "cpu_pin": str(cpu_pin),
    }


def docker_image_exists(image_ref: str) -> bool:
    try:
        res = subprocess.run(
            ["docker", "image", "inspect", image_ref],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=15,
        )
        return res.returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


def probe_python_binary(python_bin: Path) -> dict[str, Any]:
    """Inspect a Python binary's sys._git, version, and build flags."""
    if not python_bin.is_file():
        return {"exists": False, "path": str(python_bin)}
    code = (
        "import json, sys, sysconfig; "
        "print(json.dumps({"
        "'sys_version': sys.version, "
        "'sys_git': list(getattr(sys, '_git', ())), "
        "'prefix': sys.prefix, "
        "'config_args': sysconfig.get_config_var('CONFIG_ARGS') or '', "
        "'cc': sysconfig.get_config_var('CC') or '', "
        "'cflags': sysconfig.get_config_var('PY_CFLAGS') or '', "
        "'soabi': sysconfig.get_config_var('SOABI') or '', "
        "'ext_suffix': sysconfig.get_config_var('EXT_SUFFIX') or ''"
        "}))"
    )
    try:
        out = subprocess.check_output(
            [str(python_bin), "-S", "-c", code],
            text=True,
            stderr=subprocess.DEVNULL,
            timeout=15,
        ).strip()
        info = json.loads(out)
    except (OSError, subprocess.SubprocessError, json.JSONDecodeError) as exc:
        return {"exists": True, "path": str(python_bin), "probe_error": str(exc)}

    sys_git = info.get("sys_git") or []
    binary_sha = str(sys_git[2]) if len(sys_git) >= 3 else ""
    info.update(
        {
            "exists": True,
            "path": str(python_bin.resolve()),
            "binary_sha": binary_sha,
            "binary_sha256": sha256_file(python_bin),
        }
    )
    return info


def canonicalize_config_args(config_args: str, role: str) -> dict[str, Any]:
    """Normalize configure flags so ephemeral prefix/devlibs paths don't bust cache keys."""
    tokens = shlex.split(config_args) if config_args else []
    cc = ""
    cxx = ""
    ldflags = ""
    bolt_apply = ""
    features: list[str] = []
    for tok in tokens:
        if tok.startswith("CC="):
            cc = tok.split("=", 1)[1]
        elif tok.startswith("CXX="):
            cxx = tok.split("=", 1)[1]
        elif tok.startswith("LDFLAGS="):
            ldflags = tok.split("=", 1)[1]
        elif tok.startswith("BOLT_APPLY_FLAGS="):
            bolt_apply = tok.split("=", 1)[1]
        elif tok.startswith("--enable-") or tok.startswith("--with-") or tok.startswith("--disable-"):
            if tok.startswith("--prefix="):
                continue
            features.append(tok)
    return {
        "role": role,
        "cc": cc or "clang-21",
        "cxx": cxx or "clang++-21",
        "ldflags": ldflags or "-fuse-ld=lld-21",
        "features": sorted(set(features)),
        "bolt_hugify": "-hugify" in bolt_apply,
        "bolt_apply_sha256": sha256_bytes(bolt_apply.encode("utf-8")) if bolt_apply else "",
    }


def default_recipe_build_config(role: str) -> dict[str, Any]:
    """Canonical Clang 21 + Full-LTO + PGO + BOLT 21 recipe used for auto-builds."""
    base_features = [
        "--enable-bolt",
        "--enable-optimizations",
        "--with-lto=full",
        "--with-mimalloc",
    ]
    if role == "upstream":
        base_features.append("--with-tail-call-interp")
    else:
        base_features.append("--with-shapes")
    return {
        "role": role,
        "cc": "clang-21",
        "cxx": "clang++-21",
        "ldflags": "-fuse-ld=lld-21",
        "features": sorted(base_features),
        "bolt_hugify": True,
        "bolt_apply_sha256": "canonical-bolt-21-hugify",
    }


def sha_matches(repo_full_sha: str, binary_sha: str) -> bool:
    if not binary_sha or not repo_full_sha:
        return False
    b = binary_sha.strip().lower()
    r = repo_full_sha.strip().lower()
    return len(b) >= 7 and r.startswith(b)


# ---- Suite script & build fingerprinting ----


def suite_script_files(suite: str, *, ho_dir: Path, bench_ports_dir: Path = BENCH_PORTS_DIR) -> list[Path]:
    if suite == "apps16":
        return [ho_dir / "run.py"]
    if suite == "real8":
        files = [
            bench_ports_dir / "run_benchmarks.py",
            bench_ports_dir / "Dockerfile.upstream-main",
            bench_ports_dir / "Dockerfile.bench-base-main",
            bench_ports_dir / "Dockerfile.bench-fortran-main",
        ]
        for b in REAL8_BENCHMARKS:
            files.append(bench_ports_dir / b / "bench.py")
            files.append(bench_ports_dir / b / "Dockerfile")
        return files
    if suite == "showcase":
        return [
            bench_ports_dir / "jit_showcase" / "run_showcase.py",
            bench_ports_dir / "jit_showcase" / "bench_showcase.py",
            bench_ports_dir / "ml_tabular_workflow" / "Dockerfile",
            bench_ports_dir / "Dockerfile.upstream-main",
            bench_ports_dir / "Dockerfile.bench-base-main",
            bench_ports_dir / "Dockerfile.bench-fortran-main",
        ]
    # pyperformance uses the embedded batched runner + canonical suite version tag
    return []


def compute_suite_script_fingerprint(
    suite: str,
    *,
    ho_dir: Path,
    bench_ports_dir: Path = BENCH_PORTS_DIR,
) -> tuple[str, list[dict[str, str]]]:
    if suite == "pyperformance":
        # Stable across minor refactors of run_bench_suite.py; bump tag if runner semantics change.
        spec = {
            "suite": "pyperformance",
            "pyperformance_version": "1.14.0",
            "pyperf_version": "2.10.0",
            "hashseed": "0",
            "runner_protocol": "batched-append-v1",
        }
        return sha256_json(spec), [{"path": "pyperformance-1.14.0-spec", "sha256": sha256_json(spec)}]
    if suite == "apps16":
        ho_run = ho_dir / "run.py"
        if ho_run.is_file():
            digest, recs = hash_file_list([ho_run], base=ho_dir)
            combined = sha256_json({"files": recs, "benchmarks": list(APPS16_BENCHMARKS)})
            return combined, recs
        fallback = sha256_json({"ho_run": "missing", "benchmarks": list(APPS16_BENCHMARKS)})
        return fallback, [{"path": "ho/run.py", "sha256": "MISSING"}]
    files = suite_script_files(suite, ho_dir=ho_dir, bench_ports_dir=bench_ports_dir)
    return hash_file_list(files, base=bench_ports_dir)


def compute_wheelhouse_fingerprint(wheelhouse: Path) -> str:
    if not wheelhouse.is_dir():
        return "MISSING"
    entries = sorted(
        (p.name, p.stat().st_size)
        for p in wheelhouse.glob("*.whl")
        if p.is_file()
    )
    return sha256_json(entries)


def compute_build_fingerprint(
    *,
    suite: str,
    role: str,
    repo_full_sha: str,
    binary_probe: dict[str, Any],
    wheelhouse: Path,
    bench_ports_dir: Path = BENCH_PORTS_DIR,
    docker_dir: Path = DOCKER_DIR,
) -> tuple[str, dict[str, Any]]:
    """Compute a deterministic build fingerprint for (suite, role)."""
    if suite in ("real8", "showcase"):
        if role == "upstream":
            recipe_files = [
                docker_dir / "Dockerfile.cpython-bolt",
                bench_ports_dir / "Dockerfile.upstream-main",
                bench_ports_dir / "Dockerfile.bench-base-main",
                bench_ports_dir / "Dockerfile.bench-fortran-main",
            ]
            recipe_sha, recipe_recs = hash_file_list(recipe_files, base=bench_ports_dir.parent)
            details = {
                "kind": "docker-upstream-main",
                "recipe": default_recipe_build_config("upstream"),
                "recipe_sha256": recipe_sha,
                "recipe_files": recipe_recs,
            }
            return sha256_json(details), details

        # PyJIT in containers mounts target_prefix + wheelhouse
        if binary_probe.get("exists") and sha_matches(repo_full_sha, binary_probe.get("binary_sha", "")):
            cfg = canonicalize_config_args(binary_probe.get("config_args", ""), role)
        else:
            cfg = default_recipe_build_config(role)
        details = {
            "kind": "docker-pyjit",
            "config": cfg,
            "wheelhouse_manifest_sha256": compute_wheelhouse_fingerprint(wheelhouse),
        }
        return sha256_json(details), details

    # Host binary suites: pyperformance & apps16
    if binary_probe.get("exists") and sha_matches(repo_full_sha, binary_probe.get("binary_sha", "")):
        cfg = canonicalize_config_args(binary_probe.get("config_args", ""), role)
        source_kind = "live-binary"
    else:
        cfg = default_recipe_build_config(role)
        source_kind = "canonical-recipe"
    details = {"kind": f"host-{source_kind}", "config": cfg}
    return sha256_json(details), details


def suite_params_for(suite: str, *, repeats: int, apps16_rounds: int) -> dict[str, Any]:
    if suite == "pyperformance":
        return {"hashseed": "0", "suite_mode": "default"}
    if suite == "apps16":
        return {"hashseed": "0", "rounds": int(apps16_rounds), "count": len(APPS16_BENCHMARKS)}
    if suite == "real8":
        return {"hashseed": "0", "repeats": int(repeats), "warmup": 2, "iters": 3, "upstream_mode": "main"}
    if suite == "showcase":
        return {"hashseed": "0", "repeats": int(repeats), "warmup": 2, "iters": 3, "upstream_mode": "main"}
    raise ValueError(f"Unknown suite: {suite}")


def compute_cache_key(
    *,
    suite: str,
    role: str,
    git_sha: str,
    build_fingerprint: str,
    suite_script_sha256: str,
    cpu_pin: str,
    suite_params: dict[str, Any],
) -> tuple[str, str]:
    material = {
        "schema_version": CACHE_SCHEMA_VERSION,
        "suite": suite,
        "role": role,
        "git_sha": git_sha,
        "build_fingerprint": build_fingerprint,
        "suite_script_sha256": suite_script_sha256,
        "cpu_pin": str(cpu_pin),
        "suite_params": suite_params,
    }
    full = sha256_json(material)
    return full, full[:12]


def cache_entry_dir(cache_dir: Path, suite: str, role: str, short_sha: str, key12: str) -> Path:
    return cache_dir / suite / f"{role}-{short_sha}-{key12}"


# ---- Result validation, digest extraction, and atomic cache I/O ----


def validate_suite_results(suite: str, payload: Any) -> dict[str, str]:
    """Validate basic JSON structure and extract per-benchmark SHA-256 digests (if any)."""
    if not isinstance(payload, dict):
        raise ValueError(f"{suite}: results.json root must be a JSON object")

    digests: dict[str, str] = {}
    if suite == "pyperformance":
        bms = payload.get("benchmarks")
        if not isinstance(bms, list) or not bms:
            raise ValueError("pyperformance: results.json missing non-empty 'benchmarks' list")
        return digests

    if suite == "apps16":
        results = payload.get("results")
        if not isinstance(results, dict) or not results:
            raise ValueError("apps16: results.json missing non-empty 'results' dict")
        return digests

    if suite in ("real8", "showcase"):
        summary = payload.get("summary")
        if not isinstance(summary, list) or not summary:
            raise ValueError(f"{suite}: results.json missing non-empty 'summary' list")
        for row in summary:
            bname = row.get("benchmark")
            d = row.get("digest")
            if not isinstance(bname, str) or not isinstance(d, str) or not SHA256_RE.match(d):
                raise ValueError(f"{suite}: invalid or missing SHA-256 digest for benchmark {bname!r}: {d!r}")
            digests[bname] = d
        return digests

    raise ValueError(f"Unknown suite: {suite}")


def lookup_cache_entry(entry_dir: Path, expected_cache_key: str) -> tuple[bool, dict[str, Any] | None, str]:
    """Return (is_hit, provenance, reason)."""
    results_path = entry_dir / "results.json"
    prov_path = entry_dir / "provenance.json"
    if not entry_dir.is_dir():
        return False, None, "entry_missing"
    if not results_path.is_file() or not prov_path.is_file():
        return False, None, "incomplete_entry"
    try:
        prov = json.loads(prov_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return False, None, "corrupt_provenance"
    if prov.get("schema_version") != CACHE_SCHEMA_VERSION:
        return False, None, "schema_version_mismatch"
    if prov.get("cache_key") != expected_cache_key:
        return False, None, "cache_key_mismatch"
    actual_sha = sha256_file(results_path)
    if prov.get("results_sha256") != actual_sha:
        return False, None, "results_sha256_mismatch"
    return True, prov, "ok"


def atomic_commit_cache_entry(
    *,
    entry_dir: Path,
    results_src: Path,
    provenance: dict[str, Any],
    suite: str,
    capture_src: Path | None = None,
    log_src: Path | None = None,
) -> dict[str, Any]:
    """Validate results + provenance and publish <entry_dir> atomically."""
    payload = json.loads(results_src.read_text(encoding="utf-8"))
    digests = validate_suite_results(suite, payload)
    results_digest = sha256_file(results_src)

    final_prov = dict(provenance)
    final_prov["schema_version"] = CACHE_SCHEMA_VERSION
    final_prov["results_sha256"] = results_digest
    final_prov["output_digests"] = digests
    final_prov["committed_at_utc"] = dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    entry_dir.parent.mkdir(parents=True, exist_ok=True)
    nonce = f"{os.getpid()}-{uuid.uuid4().hex[:8]}"
    tmp_dir = entry_dir.parent / f".tmp-{entry_dir.name}-{nonce}"
    old_dir = entry_dir.parent / f".old-{entry_dir.name}-{nonce}"

    try:
        tmp_dir.mkdir(parents=True, exist_ok=False)
        shutil.copy2(results_src, tmp_dir / "results.json")
        if log_src and log_src.is_file():
            shutil.copy2(log_src, tmp_dir / "run.log")
        if capture_src and capture_src.is_dir():
            shutil.copytree(capture_src, tmp_dir / "capture")
            final_prov["capture_status"] = "captured"
        elif (entry_dir / "capture").is_dir() and final_prov.get("preserve_existing_capture"):
            shutil.copytree(entry_dir / "capture", tmp_dir / "capture")
            final_prov["capture_status"] = "reused"
        final_prov.pop("preserve_existing_capture", None)

        (tmp_dir / "provenance.json").write_text(
            json.dumps(final_prov, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )

        # Verify staging copy before atomic publish
        if sha256_file(tmp_dir / "results.json") != results_digest:
            raise RuntimeError(f"Staging SHA-256 verification failed for {tmp_dir / 'results.json'}")

        if entry_dir.exists():
            os.replace(entry_dir, old_dir)
            try:
                os.replace(tmp_dir, entry_dir)
            except BaseException:
                os.replace(old_dir, entry_dir)
                raise
            shutil.rmtree(old_dir, ignore_errors=True)
        else:
            os.replace(tmp_dir, entry_dir)
    finally:
        if tmp_dir.exists():
            shutil.rmtree(tmp_dir, ignore_errors=True)

    return final_prov


# ---- Scoped subprocess execution & auto-build plumbing ----


def wrap_scoped(cmd: list[str], timeout_s: int) -> list[str]:
    if RUN_SCOPED_SH.is_file():
        return [str(RUN_SCOPED_SH), str(timeout_s), *cmd]
    return ["timeout", "-k", "5", str(timeout_s), *cmd]


def run_scoped_cmd(
    cmd: list[str],
    *,
    timeout_s: int,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    log_path: Path | None = None,
) -> subprocess.CompletedProcess:
    wrapped = wrap_scoped(cmd, timeout_s)
    if log_path is not None:
        log_path.parent.mkdir(parents=True, exist_ok=True)
        with log_path.open("a", encoding="utf-8") as logf:
            return subprocess.run(
                wrapped,
                cwd=str(cwd) if cwd else None,
                env=env,
                stdin=subprocess.DEVNULL,
                stdout=logf,
                stderr=subprocess.STDOUT,
                check=False,
            )
    return subprocess.run(
        wrapped,
        cwd=str(cwd) if cwd else None,
        env=env,
        stdin=subprocess.DEVNULL,
        check=True,
    )


def auto_build_host_bolt_binary(
    *,
    role: str,
    repo: Path,
    git_meta: dict[str, Any],
    cache_dir: Path,
    compile_jobs: int,
) -> tuple[Path, Path]:
    """Build a Clang 21 + Full-LTO + PGO + BOLT 21 binary inside pyjit-cpython-bolt:latest.

    Installs into `<cache_dir>/_builds/<role>-<short_sha>/prefix` without touching
    the source checkout or any frozen host builds.
    """
    short_sha = git_meta["short_sha"]
    full_sha = git_meta["git_sha"]
    build_root = cache_dir / "_builds" / f"{role}-{short_sha}"
    prefix_dir = build_root / "prefix"
    python_bin = prefix_dir / "bin" / "python3.16"
    if python_bin.is_file():
        probe = probe_python_binary(python_bin)
        if sha_matches(full_sha, probe.get("binary_sha", "")):
            print(f"[build] Reusing cached auto-built {role}@{short_sha} at {python_bin}", flush=True)
            return python_bin, prefix_dir

    build_root.mkdir(parents=True, exist_ok=True)
    extra_flag = "--with-tail-call-interp" if role == "upstream" else "--with-shapes"
    branch_label = "heads/main" if role == "upstream" else f"heads/{git_meta['branch']}"

    with tempfile.TemporaryDirectory(prefix=f"pyjit-autobuild-{role}-{short_sha}-") as tmpdir:
        tarball = Path(tmpdir) / "src.tar.gz"
        subprocess.run(
            ["git", "-C", str(repo), "archive", "--format=tar.gz", "--prefix=src/", full_sha, "-o", str(tarball)],
            check=True,
            stdin=subprocess.DEVNULL,
            timeout=120,
        )
        script = f"""set -eux
mkdir -p /work/src /work/build {shlex.quote(str(prefix_dir))}
tar -xzf /tarball/src.tar.gz -C /work/src --strip-components=1
BOLT_SKIP="_PyEval_EvalFrameDefault,sre_ucs1_match/1,sre_ucs2_match/1,sre_ucs4_match/1,sre_ucs1_match.lto_priv.0/1,sre_ucs2_match.lto_priv.0/1,sre_ucs4_match.lto_priv.0/1"
BOLT_INST="-update-debug-sections -skip-funcs=$BOLT_SKIP"
BOLT_APPLY="-update-debug-sections -skip-funcs=$BOLT_SKIP -reorder-blocks=ext-tsp -reorder-functions=cdsort -split-functions -icf=none -inline-all -split-eh -reorder-functions-use-hot-size -peepholes=none -jump-tables=aggressive -inline-ap -indirect-call-promotion=all -dyno-stats -use-gnu-stack"
if [ -f /usr/lib/llvm-21/lib/libbolt_rt_hugify.a ]; then
  BOLT_APPLY="$BOLT_APPLY -hugify -runtime-hugify-lib=/usr/lib/llvm-21/lib/libbolt_rt_hugify.a"
fi
cd /work/build
/work/src/configure \\
  --prefix={shlex.quote(str(prefix_dir))} \\
  CC=clang-21 CXX=clang++-21 LDFLAGS="-fuse-ld=lld-21" \\
  --enable-optimizations --with-lto=full --enable-bolt --with-mimalloc {extra_flag} \\
  "BOLT_INSTRUMENT_FLAGS=$BOLT_INST" \\
  "BOLT_APPLY_FLAGS=$BOLT_APPLY" \\
  "PROFILE_TASK=-m test --pgo -j {compile_jobs}"
make -j{compile_jobs} GITVERSION="echo {short_sha}" GITTAG="echo " GITBRANCH="echo {branch_label}"
make install GITVERSION="echo {short_sha}" GITTAG="echo " GITBRANCH="echo {branch_label}"
"""
        cmd = [
            "docker", "run", "--rm",
            "--user", f"{os.getuid()}:{os.getgid()}",
            "-v", f"{tmpdir}:/tarball:ro",
            "-v", f"{prefix_dir}:{prefix_dir}",
            "pyjit-cpython-bolt:latest",
            "bash", "-c", script,
        ]
        print(f"[build] Auto-building {role}@{short_sha} (Clang 21 + Full-LTO + PGO + BOLT) -> {prefix_dir}", flush=True)
        run_scoped_cmd(cmd, timeout_s=3600)

    if not python_bin.is_file():
        raise RuntimeError(f"Auto-build completed but binary missing: {python_bin}")
    return python_bin, prefix_dir


# ---- Suite runners ----


def sanitize_abi_tag(soabi: str) -> str:
    """Return a filesystem-safe ABI directory component derived from sysconfig SOABI."""
    cleaned = re.sub(r"[^A-Za-z0-9._-]+", "_", (soabi or "").strip()).strip("_")
    return cleaned or "unknown"


def build_pyperformance_env(
    *,
    role: str,
    soabi: str,
    cache_dir: Path,
    wheelhouse: Path,
    base_env: dict[str, str] | None = None,
) -> tuple[dict[str, str], list[str]]:
    """Build ABI-isolated environment & --inherit-environ list for pyperformance.

    pyperformance/venv.py strips all environment variables except HOME, PATH, and
    those explicitly passed in --inherit-environ. Including PIP_CACHE_DIR,
    PIP_NO_CACHE_DIR, PIP_FIND_LINKS, and COVERAGE_TEST_TRACER in inherit_vars
    guarantees pip never silently pulls a stock CPython wheel from ~/.cache/pip
    into a PyJIT venv and fails closed if bm_coverage cannot load CTracer.
    """
    src_env = os.environ if base_env is None else base_env
    env = {k: v for k, v in src_env.items() if not k.startswith("PYTHON")}
    env["PYTHONHASHSEED"] = "0"
    pip_cache_dir = cache_dir / "pip-cache" / sanitize_abi_tag(soabi)
    env["PIP_CACHE_DIR"] = str(pip_cache_dir)
    env["PIP_NO_CACHE_DIR"] = "1"
    env["COVERAGE_TEST_TRACER"] = "c"
    inherit_vars = [
        "PYTHONHASHSEED",
        "PIP_CACHE_DIR",
        "PIP_NO_CACHE_DIR",
        "COVERAGE_TEST_TRACER",
    ]
    if role == "pyjit":
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "on"
        inherit_vars.extend(["PYTHON_JIT", "PYTHON_TRACE"])
        if wheelhouse.is_dir():
            env["PIP_FIND_LINKS"] = str(wheelhouse)
            inherit_vars.append("PIP_FIND_LINKS")
    return env, inherit_vars


def resolve_pyperformance_venv_python(
    python_bin: Path,
    *,
    venv_root: Path,
    env: dict[str, str],
) -> Path:
    """Ask pyperformance for the exact venv Python path it manages under venv_root."""
    proc = subprocess.run(
        [
            "uv", "run", "--no-project", "--with", "pyperformance",
            "pyperformance", "venv", "show", "-p", str(python_bin),
        ],
        cwd=str(venv_root),
        env=env,
        text=True,
        capture_output=True,
        stdin=subprocess.DEVNULL,
        timeout=60,
        check=True,
    )
    for line in proc.stdout.splitlines():
        if line.startswith("Virtual environment path:"):
            raw_path = line.split(":", 1)[1].strip()
            raw_path = re.sub(r"\s+\([^)]*\)\s*$", "", raw_path).strip()
            if raw_path:
                return Path(raw_path) / "bin" / "python"
    raise RuntimeError(f"Unable to parse pyperformance venv path from output:\n{proc.stdout}")


def verify_coverage_ctracer(
    venv_python: Path,
    *,
    expected_ext_suffix: str = "",
    env: dict[str, str] | None = None,
) -> dict[str, Any]:
    """Fail-closed check that coverage's native CTracer extension is active (never PyTracer)."""
    probe_code = (
        "import json, sysconfig; "
        "import coverage, coverage.collector as collector, coverage.tracer as tracer; "
        "ctracer = getattr(collector, 'CTracer', None); "
        "print(json.dumps({"
        "'version': getattr(coverage, '__version__', ''), "
        "'tracer_file': getattr(tracer, '__file__', '') or '', "
        "'ctracer': repr(ctracer) if ctracer is not None else None, "
        "'has_ctracer': bool(getattr(collector, 'HAS_CTRACER', False)), "
        "'ext_suffix': sysconfig.get_config_var('EXT_SUFFIX') or '', "
        "'soabi': sysconfig.get_config_var('SOABI') or ''"
        "}))"
    )
    probe_env = dict(os.environ if env is None else env)
    probe_env["COVERAGE_TEST_TRACER"] = "c"
    proc = subprocess.run(
        [str(venv_python), "-c", probe_code],
        env=probe_env,
        text=True,
        capture_output=True,
        stdin=subprocess.DEVNULL,
        timeout=30,
        check=False,
    )
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout or "").strip()
        raise RuntimeError(
            f"bm_coverage fail-closed CTracer check failed in {venv_python}: "
            f"native coverage.tracer could not be imported (PyTracer fallback is forbidden). "
            f"Ensure the matching coverage wheel is present in PIP_FIND_LINKS and pip cache is ABI-isolated.\n"
            f"Details: {detail}"
        )
    try:
        info = json.loads(proc.stdout.strip().splitlines()[-1])
    except (IndexError, json.JSONDecodeError) as exc:
        raise RuntimeError(
            f"bm_coverage fail-closed CTracer check returned malformed output from {venv_python}: {proc.stdout!r}"
        ) from exc

    if not info.get("has_ctracer") or not info.get("ctracer"):
        raise RuntimeError(
            f"bm_coverage fail-closed CTracer check failed in {venv_python}: "
            f"coverage.collector.CTracer is None (HAS_CTRACER={info.get('has_ctracer')}); "
            f"refusing to benchmark pure-Python PyTracer fallback."
        )
    tracer_file = str(info.get("tracer_file") or "")
    want_suffix = expected_ext_suffix or str(info.get("ext_suffix") or "")
    if not tracer_file or (want_suffix and not tracer_file.endswith(want_suffix)):
        raise RuntimeError(
            f"bm_coverage fail-closed CTracer ABI check failed in {venv_python}: "
            f"loaded tracer {tracer_file!r} does not match expected EXT_SUFFIX {want_suffix!r}."
        )
    return info


def ensure_pyperformance_coverage_ctracer(
    *,
    role: str,
    python_bin: Path,
    ext_suffix: str,
    venv_root: Path,
    env: dict[str, str],
    inherit_vars: list[str],
    log_path: Path,
) -> dict[str, Any]:
    """Ensure bm_coverage's venv is populated under ABI-isolated pip settings and verify CTracer."""
    venv_py = resolve_pyperformance_venv_python(python_bin, venv_root=venv_root, env=env)
    if not venv_py.is_file():
        create_cmd = [
            "uv", "run", "--no-project", "--with", "pyperformance",
            "pyperformance", "venv", "create",
            "-p", str(python_bin),
            "--inherit-environ", ",".join(inherit_vars),
            "-b", "coverage",
        ]
        proc = run_scoped_cmd(create_cmd, timeout_s=600, cwd=venv_root, env=env, log_path=log_path)
        if proc.returncode != 0:
            raise RuntimeError(
                f"Failed to create pyperformance venv for bm_coverage ({role}, rc={proc.returncode}); check {log_path}"
            )
    else:
        has_cov = subprocess.run(
            [str(venv_py), "-c", "import coverage"],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            stdin=subprocess.DEVNULL,
            timeout=30,
            check=False,
        )
        if has_cov.returncode != 0:
            install_cmd = [str(venv_py), "-m", "pip", "install", "--no-cache-dir", "coverage==7.3.2"]
            proc = run_scoped_cmd(install_cmd, timeout_s=300, cwd=venv_root, env=env, log_path=log_path)
            if proc.returncode != 0:
                raise RuntimeError(
                    f"Failed to install coverage==7.3.2 into {venv_py} ({role}, rc={proc.returncode}); check {log_path}"
                )

    info = verify_coverage_ctracer(venv_py, expected_ext_suffix=ext_suffix, env=env)
    print(
        f"  [pyperformance:{role}] verified native CTracer: "
        f"coverage=={info['version']} ({Path(info['tracer_file']).name})",
        flush=True,
    )
    return info


def run_pyperformance_suite(
    *,
    role: str,
    python_bin: Path,
    cpu: str,
    batch_size: int,
    per_bench_timeout: int,
    wheelhouse: Path,
    venv_root: Path,
    out_json: Path,
    log_path: Path,
    cache_dir: Path | None = None,
) -> None:
    """Run full default pyperformance suite in crash-safe --append batches."""
    list_proc = subprocess.run(
        ["uv", "run", "--no-project", "--with", "pyperformance", "pyperformance", "list"],
        check=True,
        text=True,
        capture_output=True,
        stdin=subprocess.DEVNULL,
        timeout=60,
    )
    bms = [ln.strip()[2:].strip() for ln in list_proc.stdout.splitlines() if ln.strip().startswith("- ")]
    if not bms:
        raise RuntimeError(f"Failed to parse pyperformance list:\n{list_proc.stdout}")

    venv_root.mkdir(parents=True, exist_ok=True)
    if out_json.exists():
        out_json.unlink()

    py_info = probe_python_binary(python_bin)
    soabi = str(py_info.get("soabi") or role)
    ext_suffix = str(py_info.get("ext_suffix") or "")
    effective_cache_dir = cache_dir if cache_dir is not None else venv_root.parent
    env, inherit_vars = build_pyperformance_env(
        role=role,
        soabi=soabi,
        cache_dir=effective_cache_dir,
        wheelhouse=wheelhouse,
    )
    Path(env["PIP_CACHE_DIR"]).mkdir(parents=True, exist_ok=True)

    if "coverage" in bms:
        ensure_pyperformance_coverage_ctracer(
            role=role,
            python_bin=python_bin,
            ext_suffix=ext_suffix,
            venv_root=venv_root,
            env=env,
            inherit_vars=inherit_vars,
            log_path=log_path,
        )

    total_batches = (len(bms) + batch_size - 1) // batch_size
    for idx in range(0, len(bms), batch_size):
        batch = bms[idx : idx + batch_size]
        bnum = idx // batch_size + 1
        bm_arg = ",".join(batch)
        print(
            f"  [pyperformance:{role}] batch {bnum}/{total_batches} ({len(batch)} targets): {bm_arg}",
            flush=True,
        )
        cmd = [
            "taskset", "-c", str(cpu),
            "uv", "run", "--no-project", "--with", "pyperformance",
            "pyperformance", "run",
            "-p", str(python_bin),
            "--affinity", str(cpu),
            "--timeout", str(per_bench_timeout),
            "--inherit-environ", ",".join(inherit_vars),
            "--append", str(out_json),
            "-b", bm_arg,
        ]
        batch_timeout = max(600, per_bench_timeout * len(batch) + 180)
        proc = run_scoped_cmd(cmd, timeout_s=batch_timeout, cwd=venv_root, env=env, log_path=log_path)
        if proc.returncode != 0:
            print(f"  [warn] pyperformance batch {bnum} exited rc={proc.returncode} (individual skips possible)", flush=True)

    if not out_json.is_file():
        raise RuntimeError(f"pyperformance produced no output JSON at {out_json}; check {log_path}")


def run_apps16_suite(
    *,
    role: str,
    python_bin: Path,
    ho_dir: Path,
    cpu: str,
    rounds: int,
    out_json: Path,
) -> None:
    ho_run = ho_dir / "run.py"
    if not ho_run.is_file():
        raise FileNotFoundError(f"apps16 runner not found at {ho_run}")
    mode = "on" if role == "pyjit" else "off"
    build_dir = python_bin.parent
    # If binary is inside <prefix>/bin/python3.16, ho/run.py expects a dir with `python` or explicit binary;
    # support both build/main-bolt/python and <prefix>/bin/python3.16 cleanly.
    if not (build_dir / "python").is_file() and (build_dir / "python3.16").is_file():
        link = build_dir / "python"
        if not link.exists():
            os.symlink("python3.16", link)
    cmd = [
        sys.executable,
        str(ho_run),
        "--build", str(build_dir),
        "--mode", mode,
        "--cpu", str(cpu),
        "--rounds", str(rounds),
        "--output", str(out_json),
    ]
    run_scoped_cmd(cmd, timeout_s=HOST_SUITE_TIMEOUT_S["apps16"])


def ensure_docker_bench_images(
    *,
    benchmarks: list[str],
    upstream_repo: Path,
    upstream_short_sha: str,
    target_prefix: Path,
    wheelhouse: Path,
    arrow_cpp_prefix: Path,
    compile_jobs: int,
    build_jobs: int,
    force: bool = False,
) -> list[str]:
    """Return missing image names; build them if needed."""
    image_tag = f"main-{upstream_short_sha}"
    missing = [b for b in benchmarks if force or not docker_image_exists(f"pyjit-bench-{b}:{image_tag}")]
    if not missing:
        return []
    cmd = [
        sys.executable,
        str(BENCH_PORTS_DIR / "run_benchmarks.py"),
        "--upstream-mode", "main",
        "--upstream-repo", str(upstream_repo),
        "--image-tag", image_tag,
        "--compile-jobs", str(compile_jobs),
        "--build-jobs", str(build_jobs),
        "--pyjit-prefix", str(target_prefix),
        "--wheelhouse", str(wheelhouse),
        "--arrow-cpp-prefix", str(arrow_cpp_prefix),
        "--build-only",
        "--only", *missing,
    ]
    if force:
        cmd.append("--force-rebuild-upstream")
    run_scoped_cmd(cmd, timeout_s=5400)
    return missing


def run_real8_suite(
    *,
    role: str,
    upstream_repo: Path,
    upstream_short_sha: str,
    target_prefix: Path,
    wheelhouse: Path,
    arrow_cpp_prefix: Path,
    cpu: str,
    repeats: int,
    out_json: Path,
) -> None:
    image_tag = f"main-{upstream_short_sha}"
    role_flag = "--upstream-only" if role == "upstream" else "--pyjit-only"
    cmd = [
        sys.executable,
        str(BENCH_PORTS_DIR / "run_benchmarks.py"),
        "--upstream-mode", "main",
        "--upstream-repo", str(upstream_repo),
        "--image-tag", image_tag,
        "--skip-build",
        role_flag,
        "--pyjit-prefix", str(target_prefix),
        "--wheelhouse", str(wheelhouse),
        "--arrow-cpp-prefix", str(arrow_cpp_prefix),
        "--cpu", str(cpu),
        "--repeats", str(repeats),
        "--output", str(out_json),
    ]
    run_scoped_cmd(cmd, timeout_s=HOST_SUITE_TIMEOUT_S["real8"])


def run_showcase_suite(
    *,
    role: str,
    upstream_repo: Path,
    upstream_short_sha: str,
    target_prefix: Path,
    cpu: str,
    repeats: int,
    out_json: Path,
) -> None:
    image = f"pyjit-bench-ml_tabular_workflow:main-{upstream_short_sha}"
    role_flag = "--upstream-only" if role == "upstream" else "--pyjit-only"
    cmd = [
        sys.executable,
        str(BENCH_PORTS_DIR / "jit_showcase" / "run_showcase.py"),
        "--upstream-mode", "main",
        "--upstream-repo", str(upstream_repo),
        "--image", image,
        role_flag,
        "--pyjit-prefix", str(target_prefix),
        "--cpu", str(cpu),
        "--repeats", str(repeats),
        "--output", str(out_json),
    ]
    run_scoped_cmd(cmd, timeout_s=HOST_SUITE_TIMEOUT_S["showcase"])


# ---- Diagnostics capture & cross-role comparison ----


def run_v4_capture(
    *,
    suite: str,
    iter_tag: str,
    pyjit_results_path: Path,
    target_bin: Path,
    target_prefix: Path,
    wheelhouse: Path,
    out_capture_dir: Path,
) -> None:
    """Invoke capture_bench_profiles.py (v4) for a freshly computed PyJIT suite."""
    with tempfile.TemporaryDirectory(prefix=f"pyjit-cap-stage-{suite}-") as stage_str:
        stage_dir = Path(stage_str)
        # Stage the expected filename for capture_bench_profiles.py inventory discovery
        stage_map = {
            "pyperformance": f"{iter_tag}_pyperformance_tj95_bolt_on.json",
            "apps16": f"{iter_tag}_16_tj95_bolt_on.json",
            "real8": f"{iter_tag}_fair_bolt_real8.json",
            "showcase": f"{iter_tag}_jit_showcase.json",
        }
        shutil.copy2(pyjit_results_path, stage_dir / stage_map[suite])
        cmd = [
            sys.executable,
            str(CAPTURE_SCRIPT),
            "--iter", iter_tag,
            "--data-dir", str(stage_dir),
            "--python", str(target_bin),
            "--pyjit-prefix", str(target_prefix),
            "--wheelhouse", str(wheelhouse),
            "--suites", suite,
            "--out-dir", str(out_capture_dir),
        ]
        run_scoped_cmd(cmd, timeout_s=1800)


def geomean(vals: list[float]) -> float:
    pos = [v for v in vals if v > 0]
    if not pos:
        return 1.0
    return math.exp(sum(math.log(v) for v in pos) / len(pos))


def merge_suite_comparison(
    suite: str,
    upstream_results: dict[str, Any],
    pyjit_results: dict[str, Any],
    upstream_prov: dict[str, Any],
    pyjit_prov: dict[str, Any],
) -> dict[str, Any]:
    """Merge cached/fresh upstream + PyJIT runs and verify cross-role SHA-256 digests."""
    meta = {
        "suite": suite,
        "upstream_git_sha": upstream_prov["git_sha"],
        "upstream_short_sha": upstream_prov["short_sha"],
        "upstream_cache_key": upstream_prov["cache_key"],
        "pyjit_git_sha": pyjit_prov["git_sha"],
        "pyjit_short_sha": pyjit_prov["short_sha"],
        "pyjit_cache_key": pyjit_prov["cache_key"],
        "baseline_label": f"local CPython 3.16 main-bolt ({upstream_prov['short_sha']})",
    }

    if suite in ("real8", "showcase"):
        up_map = {r["benchmark"]: r for r in upstream_results["summary"]}
        pj_map = {r["benchmark"]: r for r in pyjit_results["summary"]}
        common = [r["benchmark"] for r in upstream_results["summary"] if r["benchmark"] in pj_map]
        summary_rows: list[dict[str, Any]] = []
        sp_on: list[float] = []
        sp_off: list[float] = []
        merged_raw: dict[str, dict[str, Any]] = {}
        up_raw = upstream_results.get("raw_runs") or {}
        pj_raw = pyjit_results.get("raw_runs") or {}

        for b in common:
            u = up_map[b]
            p = pj_map[b]
            if u["digest"] != p["digest"]:
                raise RuntimeError(
                    f"CROSS-ROLE DIGEST MISMATCH on {suite}/{b}: "
                    f"upstream main@{upstream_prov['short_sha']}={u['digest']} != "
                    f"pyjit@{pyjit_prov['short_sha']}={p['digest']}"
                )
            u_med = float(u.get("baseline_median_s") or u.get("upstream_main_median_s") or u["cpython_315_median_s"])
            u_rss = float(u.get("baseline_rss_mb") or u.get("upstream_main_rss_mb") or u["cpython_315_rss_mb"])
            u_ops = float(u.get("baseline_ops_s") or u.get("upstream_main_ops_s") or u.get("cpython_315_ops_s", 0.0))
            p_on = float(p["pyjit_trace_on_median_s"])
            p_off = float(p["pyjit_trace_off_median_s"])
            s_on = u_med / p_on
            s_off = u_med / p_off
            sp_on.append(s_on)
            sp_off.append(s_off)

            row: dict[str, Any] = {
                "benchmark": b,
                "digest": u["digest"],
                "digest_match": True,
                "ops_unit": p.get("ops_unit") or u.get("ops_unit", ""),
                "baseline_median_s": round(u_med, 6),
                "upstream_main_median_s": round(u_med, 6),
                "pyjit_trace_on_median_s": round(p_on, 6),
                "pyjit_trace_off_median_s": round(p_off, 6),
                "speedup_trace_on": round(s_on, 4),
                "speedup_trace_off": round(s_off, 4),
                "baseline_ops_s": round(u_ops, 2),
                "upstream_main_ops_s": round(u_ops, 2),
                "pyjit_trace_on_ops_s": p.get("pyjit_trace_on_ops_s"),
                "baseline_rss_mb": round(u_rss, 2),
                "upstream_main_rss_mb": round(u_rss, 2),
                "pyjit_trace_on_rss_mb": p["pyjit_trace_on_rss_mb"],
                "pyjit_trace_off_rss_mb": p.get("pyjit_trace_off_rss_mb"),
            }
            if "category" in p:
                row["category"] = p["category"]
            if "stages" in u and "stages" in p:
                merged_stages: dict[str, Any] = {}
                for sk, u_st in u["stages"].items():
                    if sk in p["stages"]:
                        cs = float(u_st.get("baseline_s") or u_st.get("upstream_main_s"))
                        jon = float(p["stages"][sk]["pyjit_trace_on_s"])
                        joff = float(p["stages"][sk]["pyjit_trace_off_s"])
                        merged_stages[sk] = {
                            "baseline_s": round(cs, 6),
                            "upstream_main_s": round(cs, 6),
                            "pyjit_trace_on_s": round(jon, 6),
                            "pyjit_trace_off_s": round(joff, 6),
                            "speedup_trace_on": round(cs / jon, 3) if jon > 0 else 0.0,
                            "speedup_trace_off": round(cs / joff, 3) if joff > 0 else 0.0,
                        }
                row["stages"] = merged_stages
            summary_rows.append(row)
            merged_raw[b] = {**(up_raw.get(b) or {}), **(pj_raw.get(b) or {})}

        return {
            **meta,
            "digests_verified": f"{len(summary_rows)}/{len(summary_rows)}",
            "geomean_speedup_trace_on": round(geomean(sp_on), 4),
            "geomean_speedup_trace_off": round(geomean(sp_off), 4),
            "summary": summary_rows,
            "raw_runs": merged_raw,
        }

    if suite == "apps16":
        u_res = upstream_results["results"]
        p_res = pyjit_results["results"]
        rows = []
        speedups = []
        for name in sorted(set(u_res.keys()) & set(p_res.keys())):
            u_med = float(u_res[name]["median"])
            p_med = float(p_res[name]["median"])
            sp = u_med / p_med
            speedups.append(sp)
            rows.append({"name": name, "baseline_s": u_med, "pyjit_s": p_med, "speedup": round(sp, 4)})
        return {**meta, "count": len(rows), "geomean": round(geomean(speedups), 4), "rows": rows}

    # pyperformance
    def _mean(bench: dict[str, Any]) -> float | None:
        vals = [float(v) for r in bench.get("runs", []) for v in (r.get("values") or [])]
        return statistics.mean(vals) if vals else None

    u_map = {b["metadata"]["name"]: b for b in upstream_results.get("benchmarks", [])}
    p_map = {b["metadata"]["name"]: b for b in pyjit_results.get("benchmarks", [])}
    rows = []
    speedups = []
    for name in sorted(set(u_map.keys()) & set(p_map.keys())):
        um = _mean(u_map[name])
        pm = _mean(p_map[name])
        if um and pm and um > 0 and pm > 0:
            sp = um / pm
            speedups.append(sp)
            rows.append({"name": name, "baseline_s": um, "pyjit_s": pm, "speedup": round(sp, 4)})
    return {
        **meta,
        "completed": len(rows),
        "wins": sum(1 for s in speedups if s >= 1.0),
        "losses": sum(1 for s in speedups if s < 1.0),
        "geomean": round(geomean(speedups), 4),
        "rows": rows,
    }


# ---- Plan construction & execution ----


@dataclass
class TaskPlan:
    suite: str
    role: str
    git_sha: str
    short_sha: str
    repo_dirty: bool
    build_fingerprint: str
    suite_script_sha256: str
    cache_key: str
    key12: str
    entry_dir: str
    cache_status: str  # "HIT" | "MISS" | "FORCED_MISS"
    cache_reason: str
    needs_build: bool
    build_reason: str
    needs_capture: bool
    suite_params: dict[str, Any] = field(default_factory=dict)
    build_details: dict[str, Any] = field(default_factory=dict)
    suite_files: list[dict[str, str]] = field(default_factory=list)


def parse_suites(raw: str) -> list[str]:
    if raw.strip().lower() == "all":
        return list(ALL_SUITES)
    out: list[str] = []
    for part in raw.split(","):
        s = part.strip().lower()
        if not s:
            continue
        if s not in ALL_SUITES:
            raise ValueError(f"Unknown suite {s!r}; valid choices: {', '.join(ALL_SUITES)}, all")
        if s not in out:
            out.append(s)
    if not out:
        raise ValueError("No suites selected")
    return out


def parse_roles(raw: str) -> list[str]:
    r = raw.strip().lower()
    if r == "both":
        return list(ALL_ROLES)
    if r in ALL_ROLES:
        return [r]
    raise ValueError(f"Unknown roles {raw!r}; expected both, upstream, or pyjit")


def build_execution_plan(args: argparse.Namespace) -> tuple[list[TaskPlan], dict[str, Any]]:
    suites = parse_suites(args.suites)
    roles = parse_roles(args.roles)

    upstream_git = git_info(args.upstream_repo)
    target_git = git_info(args.target_repo)
    upstream_probe = probe_python_binary(args.upstream_bin)
    target_probe = probe_python_binary(args.target_bin)

    context = {
        "upstream_git": upstream_git,
        "target_git": target_git,
        "upstream_probe": upstream_probe,
        "target_probe": target_probe,
        "host": host_metadata(args.cpu),
        "loadavg": read_loadavg(),
    }

    plans: list[TaskPlan] = []
    for suite in suites:
        script_sha, script_files = compute_suite_script_fingerprint(
            suite, ho_dir=args.ho_dir, bench_ports_dir=args.bench_ports_dir
        )
        sparams = suite_params_for(suite, repeats=args.repeats, apps16_rounds=args.apps16_rounds)
        for role in roles:
            gmeta = upstream_git if role == "upstream" else target_git
            probe = upstream_probe if role == "upstream" else target_probe
            bfp, bdetails = compute_build_fingerprint(
                suite=suite,
                role=role,
                repo_full_sha=gmeta["git_sha"],
                binary_probe=probe,
                wheelhouse=args.wheelhouse,
                bench_ports_dir=args.bench_ports_dir,
                docker_dir=args.docker_dir,
            )
            full_key, key12 = compute_cache_key(
                suite=suite,
                role=role,
                git_sha=gmeta["git_sha"],
                build_fingerprint=bfp,
                suite_script_sha256=script_sha,
                cpu_pin=str(args.cpu),
                suite_params=sparams,
            )
            edir = cache_entry_dir(args.cache_dir, suite, role, gmeta["short_sha"], key12)
            is_hit, _prov, reason = lookup_cache_entry(edir, full_key)

            if args.force:
                status = "FORCED_MISS"
                reason = "forced_by_cli"
            else:
                status = "HIT" if is_hit else "MISS"

            needs_build = False
            build_reason = "not_needed"
            if status != "HIT":
                if suite in ("real8", "showcase"):
                    req_benches = list(REAL8_BENCHMARKS) if suite == "real8" else ["ml_tabular_workflow"]
                    tag = f"main-{upstream_git['short_sha']}"
                    missing_imgs = [b for b in req_benches if not docker_image_exists(f"pyjit-bench-{b}:{tag}")]
                    if missing_imgs:
                        needs_build = True
                        build_reason = f"missing_docker_images:{','.join(missing_imgs)}"
                else:
                    if not probe.get("exists"):
                        needs_build = True
                        build_reason = "binary_missing"
                    elif not sha_matches(gmeta["git_sha"], probe.get("binary_sha", "")):
                        needs_build = True
                        build_reason = f"binary_sha_mismatch({probe.get('binary_sha', 'none')}!={gmeta['short_sha']})"

            needs_capture = False
            if args.capture_asm and role == "pyjit":
                has_cap = (edir / "capture" / "asm_index.json").is_file()
                needs_capture = (status != "HIT") or (not has_cap)

            plans.append(
                TaskPlan(
                    suite=suite,
                    role=role,
                    git_sha=gmeta["git_sha"],
                    short_sha=gmeta["short_sha"],
                    repo_dirty=gmeta["dirty"],
                    build_fingerprint=bfp,
                    suite_script_sha256=script_sha,
                    cache_key=full_key,
                    key12=key12,
                    entry_dir=str(edir),
                    cache_status=status,
                    cache_reason=reason,
                    needs_build=needs_build,
                    build_reason=build_reason,
                    needs_capture=needs_capture,
                    suite_params=sparams,
                    build_details=bdetails,
                    suite_files=script_files,
                )
            )
    return plans, context


def seed_existing_baselines(args: argparse.Namespace) -> int:
    """Import already-frozen local main-bolt JSONs into the version-keyed cache."""
    upstream_git = git_info(args.upstream_repo)
    upstream_probe = probe_python_binary(args.upstream_bin)
    short_sha = upstream_git["short_sha"]
    full_sha = upstream_git["git_sha"]

    print(
        f"[seed] Target upstream local main: {short_sha} ({upstream_git['repo']})\n"
        f"[seed] Source directory: {args.seed_dir}\n"
        f"[seed] Cache directory:  {args.cache_dir}",
        flush=True,
    )
    print(
        "[seed] Note: real8 and showcase frozen JSONs used official CPython 3.15.1 (NOT local main) "
        "and are intentionally NOT seeded; build & run them against local main instead.",
        flush=True,
    )

    seeded = 0
    for suite, fname in SEED_CANDIDATES.items():
        src = args.seed_dir / fname
        if not src.is_file():
            print(f"  [SKIP] {suite:14s} seed file not found: {src}", flush=True)
            continue
        script_sha, script_files = compute_suite_script_fingerprint(
            suite, ho_dir=args.ho_dir, bench_ports_dir=args.bench_ports_dir
        )
        sparams = suite_params_for(suite, repeats=args.repeats, apps16_rounds=args.apps16_rounds)
        bfp, bdetails = compute_build_fingerprint(
            suite=suite,
            role="upstream",
            repo_full_sha=full_sha,
            binary_probe=upstream_probe,
            wheelhouse=args.wheelhouse,
            bench_ports_dir=args.bench_ports_dir,
            docker_dir=args.docker_dir,
        )
        full_key, key12 = compute_cache_key(
            suite=suite,
            role="upstream",
            git_sha=full_sha,
            build_fingerprint=bfp,
            suite_script_sha256=script_sha,
            cpu_pin=str(args.cpu),
            suite_params=sparams,
        )
        edir = cache_entry_dir(args.cache_dir, suite, "upstream", short_sha, key12)
        is_hit, _prov, _reason = lookup_cache_entry(edir, full_key)
        if is_hit and not args.force:
            print(f"  [CACHE HIT]  {suite:14s} upstream main@{short_sha} -> {edir}", flush=True)
            continue
        if args.dry_run:
            print(f"  [DRY-RUN]    would seed {suite:14s} from {src.name} -> {edir}", flush=True)
            continue

        prov = {
            "cache_key": full_key,
            "key12": key12,
            "suite": suite,
            "role": "upstream",
            "git_sha": full_sha,
            "short_sha": short_sha,
            "repo_dirty": False,
            "sys_git": upstream_probe.get("sys_git"),
            "sys_version": upstream_probe.get("sys_version"),
            "build_fingerprint": bfp,
            "build_details": bdetails,
            "suite_script_sha256": script_sha,
            "suite_files": script_files,
            "suite_params": sparams,
            "cpu_pin": str(args.cpu),
            "host": host_metadata(args.cpu),
            "seeded_from": str(src.resolve()),
            "capture_status": "not_applicable",
        }
        atomic_commit_cache_entry(
            entry_dir=edir,
            results_src=src,
            provenance=prov,
            suite=suite,
        )
        seeded += 1
        print(f"  [SEEDED]     {suite:14s} upstream main@{short_sha} <- {src.name} -> {edir}", flush=True)

    print(f"[seed] Complete ({seeded} newly seeded).", flush=True)
    return 0


def print_plan(plans: list[TaskPlan], context: dict[str, Any], dry_run: bool) -> None:
    up_g = context["upstream_git"]
    pj_g = context["target_git"]
    l1, l5, l15 = context["loadavg"]
    mode_banner = "DRY-RUN PLAN" if dry_run else "EXECUTION PLAN"
    print(f"\n=== PyJIT Unified Benchmark Cache ({mode_banner}) ===", flush=True)
    print(f"  Upstream main : {up_g['short_sha']} ({up_g['repo']}{' [DIRTY]' if up_g['dirty'] else ''})", flush=True)
    print(f"  Target PyJIT  : {pj_g['short_sha']} ({pj_g['repo']}{' [DIRTY]' if pj_g['dirty'] else ''})", flush=True)
    print(f"  Host / CPU    : {context['host']['hostname']} | CPU {context['host']['cpu_pin']} | loadavg=({l1}, {l5}, {l15})", flush=True)
    print("-" * 108, flush=True)
    print(
        f"  {'Suite':14s} | {'Role':8s} | {'SHA':11s} | {'Key':12s} | {'Cache':11s} | {'Build':24s} | {'ASM':7s}",
        flush=True,
    )
    print("-" * 108, flush=True)
    for p in plans:
        bld = f"BUILD ({p.build_reason[:16]})" if p.needs_build else "ready"
        asm = "CAPTURE" if p.needs_capture else "-"
        print(
            f"  {p.suite:14s} | {p.role:8s} | {p.short_sha:11s} | {p.key12:12s} | "
            f"{p.cache_status:11s} | {bld:24s} | {asm:7s}",
            flush=True,
        )
    print("-" * 108, flush=True)
    hits = sum(1 for p in plans if p.cache_status == "HIT")
    misses = len(plans) - hits
    builds = sum(1 for p in plans if p.needs_build)
    caps = sum(1 for p in plans if p.needs_capture)
    print(f"  Summary: {hits} HIT / {misses} MISS | {builds} build(s) needed | {caps} v4 ASM capture(s)", flush=True)


def execute_plan(args: argparse.Namespace, plans: list[TaskPlan], context: dict[str, Any]) -> int:
    if args.max_load is not None:
        l1 = read_loadavg()[0]
        if l1 > args.max_load:
            raise RuntimeError(
                f"Host loadavg {l1:.2f} exceeds --max-load {args.max_load:.2f}; aborting quiet benchmark run."
            )

    iter_tag = args.iter or f"git-{context['target_git']['short_sha']}"
    resolved_entries: dict[tuple[str, str], Path] = {}

    upstream_bin = args.upstream_bin
    target_bin = args.target_bin
    target_prefix = args.target_prefix

    for p in plans:
        edir = Path(p.entry_dir)
        if p.cache_status == "HIT":
            print(
                f"[CACHE HIT]  {p.suite:14s} {p.role:8s} @{p.short_sha} ({p.key12}) -> {edir}",
                flush=True,
            )
            if p.needs_capture:
                print(f"[CAPTURE]    Missing v4 ASM capture on cache hit; running capture_bench_profiles.py ...", flush=True)
                with tempfile.TemporaryDirectory(prefix=f"pyjit-cap-{p.suite}-") as cap_tmp:
                    cap_dir = Path(cap_tmp) / "capture"
                    run_v4_capture(
                        suite=p.suite,
                        iter_tag=iter_tag,
                        pyjit_results_path=edir / "results.json",
                        target_bin=target_bin,
                        target_prefix=target_prefix,
                        wheelhouse=args.wheelhouse,
                        out_capture_dir=cap_dir,
                    )
                    prov = json.loads((edir / "provenance.json").read_text(encoding="utf-8"))
                    atomic_commit_cache_entry(
                        entry_dir=edir,
                        results_src=edir / "results.json",
                        provenance=prov,
                        suite=p.suite,
                        capture_src=cap_dir,
                    )
            resolved_entries[(p.suite, p.role)] = edir
            continue

        print(
            f"[CACHE MISS] {p.suite:14s} {p.role:8s} @{p.short_sha} ({p.key12}, reason={p.cache_reason})",
            flush=True,
        )

        # Auto-build step on cache miss
        if p.needs_build:
            if not args.auto_build:
                raise RuntimeError(
                    f"Build required for {p.suite}/{p.role} ({p.build_reason}) but --no-auto-build was passed."
                )
            if p.suite in ("real8", "showcase"):
                req_benches = list(REAL8_BENCHMARKS) if p.suite == "real8" else ["ml_tabular_workflow"]
                ensure_docker_bench_images(
                    benchmarks=req_benches,
                    upstream_repo=args.upstream_repo,
                    upstream_short_sha=context["upstream_git"]["short_sha"],
                    target_prefix=target_prefix,
                    wheelhouse=args.wheelhouse,
                    arrow_cpp_prefix=args.arrow_cpp_prefix,
                    compile_jobs=args.compile_jobs,
                    build_jobs=args.docker_build_jobs,
                    force=args.force,
                )
            elif p.role == "upstream":
                upstream_bin, _ = auto_build_host_bolt_binary(
                    role="upstream",
                    repo=args.upstream_repo,
                    git_meta=context["upstream_git"],
                    cache_dir=args.cache_dir,
                    compile_jobs=args.compile_jobs,
                )
            else:
                target_bin, target_prefix = auto_build_host_bolt_binary(
                    role="pyjit",
                    repo=args.target_repo,
                    git_meta=context["target_git"],
                    cache_dir=args.cache_dir,
                    compile_jobs=args.compile_jobs,
                )

        load_before = read_loadavg()
        t0 = time.monotonic()
        with tempfile.TemporaryDirectory(prefix=f"pyjit-run-{p.suite}-{p.role}-") as run_tmp_str:
            run_tmp = Path(run_tmp_str)
            out_json = run_tmp / "results.json"
            log_path = run_tmp / "run.log"

            if p.suite == "pyperformance":
                py_bin = upstream_bin if p.role == "upstream" else target_bin
                run_pyperformance_suite(
                    role=p.role,
                    python_bin=py_bin,
                    cpu=str(args.cpu),
                    batch_size=args.pyperf_batch_size,
                    per_bench_timeout=args.pyperf_timeout,
                    wheelhouse=args.wheelhouse,
                    venv_root=args.cache_dir / "_pyperf_venvs" / f"{p.role}-{p.short_sha}",
                    out_json=out_json,
                    log_path=log_path,
                    cache_dir=args.cache_dir,
                )
            elif p.suite == "apps16":
                py_bin = upstream_bin if p.role == "upstream" else target_bin
                run_apps16_suite(
                    role=p.role,
                    python_bin=py_bin,
                    ho_dir=args.ho_dir,
                    cpu=str(args.cpu),
                    rounds=args.apps16_rounds,
                    out_json=out_json,
                )
            elif p.suite == "real8":
                run_real8_suite(
                    role=p.role,
                    upstream_repo=args.upstream_repo,
                    upstream_short_sha=context["upstream_git"]["short_sha"],
                    target_prefix=target_prefix,
                    wheelhouse=args.wheelhouse,
                    arrow_cpp_prefix=args.arrow_cpp_prefix,
                    cpu=str(args.cpu),
                    repeats=args.repeats,
                    out_json=out_json,
                )
            elif p.suite == "showcase":
                run_showcase_suite(
                    role=p.role,
                    upstream_repo=args.upstream_repo,
                    upstream_short_sha=context["upstream_git"]["short_sha"],
                    target_prefix=target_prefix,
                    cpu=str(args.cpu),
                    repeats=args.repeats,
                    out_json=out_json,
                )

            cap_dir: Path | None = None
            if p.needs_capture:
                cap_dir = run_tmp / "capture"
                run_v4_capture(
                    suite=p.suite,
                    iter_tag=iter_tag,
                    pyjit_results_path=out_json,
                    target_bin=target_bin,
                    target_prefix=target_prefix,
                    wheelhouse=args.wheelhouse,
                    out_capture_dir=cap_dir,
                )

            duration_s = round(time.monotonic() - t0, 3)
            load_after = read_loadavg()
            probe = probe_python_binary(upstream_bin if p.role == "upstream" else target_bin)
            prov = {
                "cache_key": p.cache_key,
                "key12": p.key12,
                "suite": p.suite,
                "role": p.role,
                "git_sha": p.git_sha,
                "short_sha": p.short_sha,
                "repo_dirty": p.repo_dirty,
                "sys_git": probe.get("sys_git"),
                "sys_version": probe.get("sys_version"),
                "build_fingerprint": p.build_fingerprint,
                "build_details": p.build_details,
                "suite_script_sha256": p.suite_script_sha256,
                "suite_files": p.suite_files,
                "suite_params": p.suite_params,
                "cpu_pin": str(args.cpu),
                "host": {
                    **host_metadata(args.cpu),
                    "loadavg_before": list(load_before),
                    "loadavg_after": list(load_after),
                },
                "duration_s": duration_s,
                "capture_status": "captured" if cap_dir else "not_requested",
            }
            atomic_commit_cache_entry(
                entry_dir=edir,
                results_src=out_json,
                provenance=prov,
                suite=p.suite,
                capture_src=cap_dir,
                log_src=log_path if log_path.is_file() else None,
            )
            print(f"[COMMITTED]  {p.suite:14s} {p.role:8s} @{p.short_sha} in {duration_s:.1f}s -> {edir}", flush=True)
            resolved_entries[(p.suite, p.role)] = edir

    # Cross-role comparisons & digest verification
    suites_done = parse_suites(args.suites)
    comparisons: dict[str, Any] = {}
    for suite in suites_done:
        if (suite, "upstream") in resolved_entries and (suite, "pyjit") in resolved_entries:
            u_dir = resolved_entries[(suite, "upstream")]
            p_dir = resolved_entries[(suite, "pyjit")]
            u_res = json.loads((u_dir / "results.json").read_text(encoding="utf-8"))
            p_res = json.loads((p_dir / "results.json").read_text(encoding="utf-8"))
            u_prov = json.loads((u_dir / "provenance.json").read_text(encoding="utf-8"))
            p_prov = json.loads((p_dir / "provenance.json").read_text(encoding="utf-8"))
            comp = merge_suite_comparison(suite, u_res, p_res, u_prov, p_prov)
            comparisons[suite] = comp
            if args.output_dir:
                args.output_dir.mkdir(parents=True, exist_ok=True)
                out_cmp = args.output_dir / f"comparison_{suite}.json"
                out_cmp.write_text(json.dumps(comp, indent=2) + "\n", encoding="utf-8")
                print(f"[MERGED]     {suite:14s} comparison written to {out_cmp}", flush=True)

    if args.export_site:
        if not EXPORT_SCRIPT.is_file():
            raise FileNotFoundError(f"Site exporter not found: {EXPORT_SCRIPT}")
        stage_dir = args.output_dir / "site-inputs" if args.output_dir else args.cache_dir / "_site_staging" / iter_tag
        stage_dir.mkdir(parents=True, exist_ok=True)
        for suite, comp in comparisons.items():
            if suite == "real8":
                (stage_dir / f"{iter_tag}_fair_bolt_real8.json").write_text(json.dumps(comp, indent=2) + "\n", encoding="utf-8")
            elif suite == "showcase":
                (stage_dir / f"{iter_tag}_jit_showcase.json").write_text(json.dumps(comp, indent=2) + "\n", encoding="utf-8")
        if ("pyperformance", "upstream") in resolved_entries:
            shutil.copy2(resolved_entries[("pyperformance", "upstream")] / "results.json", stage_dir / f"{iter_tag}_pyperformance_main_bolt.json")
        if ("pyperformance", "pyjit") in resolved_entries:
            shutil.copy2(resolved_entries[("pyperformance", "pyjit")] / "results.json", stage_dir / f"{iter_tag}_pyperformance_tj95_bolt_on.json")
        if ("apps16", "upstream") in resolved_entries:
            shutil.copy2(resolved_entries[("apps16", "upstream")] / "results.json", stage_dir / "iter20_16_main_bolt.json")
        if ("apps16", "pyjit") in resolved_entries:
            shutil.copy2(resolved_entries[("apps16", "pyjit")] / "results.json", stage_dir / f"{iter_tag}_16_tj95_bolt_on.json")
        cmd = [
            sys.executable,
            str(EXPORT_SCRIPT),
            "--iter", iter_tag,
            "--data-dir", str(stage_dir),
            "--python", str(target_bin),
        ]
        print(f"[EXPORT]     Running {EXPORT_SCRIPT.name} --iter {iter_tag} ...", flush=True)
        run_scoped_cmd(cmd, timeout_s=600)

    return 0


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Unified local-main benchmark runner & version-keyed cache orchestrator",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--suites",
        default="all",
        help="Comma-separated suites (pyperformance,apps16,real8,showcase) or 'all' (default: all)",
    )
    parser.add_argument(
        "--roles",
        choices=("both", "upstream", "pyjit"),
        default="both",
        help="Which roles to evaluate/cache (default: both)",
    )
    parser.add_argument("--target-repo", type=Path, default=DEFAULT_TARGET_REPO)
    parser.add_argument("--target-bin", type=Path, default=DEFAULT_TARGET_BIN)
    parser.add_argument("--target-prefix", type=Path, default=DEFAULT_TARGET_PREFIX)
    parser.add_argument("--upstream-repo", type=Path, default=DEFAULT_UPSTREAM_REPO)
    parser.add_argument("--upstream-bin", type=Path, default=DEFAULT_UPSTREAM_BIN)
    parser.add_argument("--wheelhouse", type=Path, default=DEFAULT_WHEELHOUSE)
    parser.add_argument("--arrow-cpp-prefix", type=Path, default=DEFAULT_ARROW_CPP_PREFIX)
    parser.add_argument("--ho-dir", type=Path, default=DEFAULT_HO_DIR)
    parser.add_argument("--bench-ports-dir", type=Path, default=BENCH_PORTS_DIR)
    parser.add_argument("--docker-dir", type=Path, default=DOCKER_DIR)
    parser.add_argument("--cache-dir", type=Path, default=DEFAULT_CACHE_DIR)
    parser.add_argument("--cpu", default="15", help="Pinned quiet CPU core (default: 15)")
    parser.add_argument("--repeats", type=int, default=3, help="Repeats for real8/showcase (default: 3)")
    parser.add_argument("--apps16-rounds", type=int, default=2, help="Rounds for apps16 (default: 2)")
    parser.add_argument("--pyperf-batch-size", type=int, default=10)
    parser.add_argument("--pyperf-timeout", type=int, default=300)
    parser.add_argument("--compile-jobs", type=int, default=8)
    parser.add_argument("--docker-build-jobs", type=int, default=4)
    parser.add_argument("--max-load", type=float, default=None, help="Optional 1-min loadavg gate for quiet runs")
    parser.add_argument("--capture-asm", action="store_true", help="Capture v4 ASM + JIT telemetry on fresh/missing PyJIT runs")
    parser.add_argument("--export-site", action="store_true", help="Invoke export_site_data.py after completion")
    parser.add_argument("--iter", default=None, help="Iteration tag for site export / capture (default: git-<sha>)")
    parser.add_argument("--output-dir", type=Path, default=None, help="Write merged comparison JSONs here")
    parser.add_argument(
        "--auto-build",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="Automatically build missing/stale binaries and Docker images on cache miss (default: enabled)",
    )
    parser.add_argument(
        "--seed-existing",
        action="store_true",
        help="Import frozen local main-bolt JSONs (pyperformance, apps16) into the version-keyed cache",
    )
    parser.add_argument("--seed-dir", type=Path, default=DEFAULT_SEED_DIR)
    parser.add_argument("--force", action="store_true", help="Bypass cache hits and force rebuild/rerun")
    parser.add_argument("--dry-run", action="store_true", help="Compute cache keys & print execution plan without mutating")
    parser.add_argument("--plan-json", type=Path, default=None, help="Write structured plan JSON to this path")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if args.seed_existing:
        return seed_existing_baselines(args)

    plans, context = build_execution_plan(args)
    print_plan(plans, context, dry_run=args.dry_run)

    if args.plan_json:
        args.plan_json.parent.mkdir(parents=True, exist_ok=True)
        args.plan_json.write_text(
            json.dumps(
                {
                    "dry_run": args.dry_run,
                    "context": context,
                    "tasks": [asdict(p) for p in plans],
                },
                indent=2,
            ) + "\n",
            encoding="utf-8",
        )
        print(f"[plan] Written to {args.plan_json}", flush=True)

    if args.dry_run:
        return 0

    return execute_plan(args, plans, context)


if __name__ == "__main__":
    raise SystemExit(main())
