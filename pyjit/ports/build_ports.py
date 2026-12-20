#!/usr/bin/env python3
"""Declarative PyJIT Ports Tree builder & verifier.

Reads `pyjit/ports/recipes/<name>/port.toml`, resolves topological build order,
downloads/extracts sdists into out-of-tree `ports-work/`, applies patches, builds
wheels against `tj95-ports-prefix`, validates `.boilvalrc3-316-x86_64-linux-gnu.so`
ABI & zero missing Py* symbols, runs an isolated smoke test under `PYTHON_JIT=on`,
and publishes verified wheels into `ports-wheelhouse/`.
"""

from __future__ import annotations

import argparse
import base64
import csv
import hashlib
import io
import json
import os
import posixpath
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
RECIPES_DIR = PORTS_DIR / "recipes"
PATCHES_DIR = PORTS_DIR / "patches"
COMPAT_DIR = PORTS_DIR / "compat"
DOCKER_DIR = PORTS_DIR / "docker"

DEFAULT_BASE = Path("/home/power/code/cpython/.worktrees/python-boil-the-ocean/build")
DEFAULT_PYTHON = DEFAULT_BASE / "tj95-ports-prefix" / "bin" / "python3"
DEFAULT_CPYTHON_SRC = DEFAULT_BASE / "worktrees" / "tj95"
DEFAULT_BUILDTOOLS = DEFAULT_BASE / "ports-buildtools"
DEFAULT_WORK = DEFAULT_BASE / "ports-work"
DEFAULT_WHEELHOUSE = DEFAULT_BASE / "ports-wheelhouse"
DEFAULT_LOGS = DEFAULT_BASE / "ports-logs"

CONTAINER_IMAGES: dict[str, str] = {
    "base": "pyjit-ports-base:latest",
    "fortran": "pyjit-ports-fortran:latest",
    "bazel": "pyjit-ports-bazel:latest",
}

sys.path.insert(0, str(PORTS_DIR))
import wheel_retag  # noqa: E402


def normalize_dist_name(name: str) -> str:
    return re.sub(r"[-_.]+", "_", name).lower()


def recipe_dist_name(recipe: dict) -> str:
    port = recipe["port"]
    return normalize_dist_name(str(port.get("package") or port["name"]))


def sanitize_abi_tag(soabi: str) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9._-]+", "_", (soabi or "").strip()).strip("_")
    return cleaned or "unknown"


def abi_isolated_cache_env(
    base_env: dict[str, str],
    *,
    work_dir: Path,
    soabi: str,
) -> dict[str, str]:
    """Return an env copy with PIP_CACHE_DIR and UV_CACHE_DIR isolated per target SOABI."""
    safe_abi = sanitize_abi_tag(soabi)
    pip_cache = (work_dir / "pip-cache" / safe_abi).resolve()
    uv_cache = (work_dir / "uv-cache" / safe_abi).resolve()
    pip_cache.mkdir(parents=True, exist_ok=True)
    uv_cache.mkdir(parents=True, exist_ok=True)
    env = dict(base_env)
    env["PIP_CACHE_DIR"] = str(pip_cache)
    env["UV_CACHE_DIR"] = str(uv_cache)
    return env


def _find_dep_wheel(dep: str, wheelhouse: Path) -> Path | None:
    stamp_file = wheelhouse / ".stamps" / f"{dep}.stamp"
    if stamp_file.is_file():
        try:
            saved = json.loads(stamp_file.read_text(encoding="utf-8"))
            cand = wheelhouse / str(saved.get("wheel") or "")
            if cand.is_file():
                return cand
        except (OSError, json.JSONDecodeError):
            pass
    norm = normalize_dist_name(dep)
    for whl in sorted(wheelhouse.glob("*.whl")):
        if whl.name.split("-")[0].lower() == norm:
            return whl
    return None


def load_recipes() -> dict[str, tuple[Path, dict]]:
    recipes: dict[str, tuple[Path, dict]] = {}
    if not RECIPES_DIR.is_dir():
        return recipes
    for port_toml in sorted(RECIPES_DIR.glob("*/port.toml")):
        data = tomllib.loads(port_toml.read_text(encoding="utf-8"))
        name = data["port"]["name"]
        recipes[name] = (port_toml.parent, data)
    return recipes


def topo_sort(names: list[str], recipes: dict[str, tuple[Path, dict]]) -> list[str]:
    ordered: list[str] = []
    state: dict[str, int] = {}  # 0=unvisited, 1=visiting, 2=done

    def visit(n: str) -> None:
        st = state.get(n, 0)
        if st == 2:
            return
        if st == 1:
            raise ValueError(f"Dependency cycle involving port '{n}'")
        if n not in recipes:
            raise KeyError(f"Unknown port recipe: '{n}'")
        state[n] = 1
        deps = recipes[n][1].get("build", {}).get("depends", [])
        for dep in deps:
            visit(dep)
        state[n] = 2
        ordered.append(n)

    for n in names:
        visit(n)
    return ordered


def compute_stamp(recipe_dir: Path, recipe: dict, soabi: str) -> str:
    h = hashlib.sha256()
    h.update(soabi.encode("utf-8"))
    h.update((recipe_dir / "port.toml").read_bytes())
    for rel in recipe.get("build", {}).get("patches", []):
        h.update((recipe_dir / rel).read_bytes())
    if recipe.get("build", {}).get("cython_patch"):
        p = PATCHES_DIR / "cython" / "0001-cython-pyjit-compat.patch"
        if p.is_file():
            h.update(p.read_bytes())
    if recipe.get("build", {}).get("pyo3_patch"):
        p = PATCHES_DIR / "pyo3" / "prepare_pyo3_patch.py"
        if p.is_file():
            h.update(p.read_bytes())
    if recipe.get("build", {}).get("nanobind_patch"):
        p = PATCHES_DIR / "nanobind" / "apply_nanobind_patch.py"
        if p.is_file():
            h.update(p.read_bytes())
    if recipe.get("build", {}).get("pybind11_patch"):
        p = PATCHES_DIR / "pybind11" / "apply_pybind11_patch.py"
        if p.is_file():
            h.update(p.read_bytes())
    if recipe.get("build", {}).get("compat_header"):
        p = COMPAT_DIR / "pyjit_port_compat.h"
        if p.is_file():
            h.update(p.read_bytes())
    build_cfg = recipe.get("build", {})
    if (
        build_cfg.get("compat_header")
        or "CFLAGS" in build_cfg.get("env", {})
        or "CXXFLAGS" in build_cfg.get("env", {})
    ):
        h.update(b"release-opt-flags-v1")
    script_rel = build_cfg.get("script")
    if script_rel:
        p = recipe_dir / script_rel
        if p.is_file():
            h.update(p.read_bytes())
    return h.hexdigest()


_OPT_FLAG_RE = re.compile(r"(?:^|\s)-O(?:[0-3sgz]|fast)?(?=\s|$)")


def ensure_release_opt_flags(flags: str) -> str:
    """Preserve -O3 -DNDEBUG and frame pointers when CFLAGS/CXXFLAGS is set in env.

    Modern setuptools/distutils replaces sysconfig's CFLAGS (dropping -O3 -DNDEBUG)
    whenever CFLAGS/CXXFLAGS is defined in the environment. When no explicit -O*
    flag is present, prepend release optimization flags matching tj95-pgo sysconfig.
    Safe for setuptools, meson, and cmake recipes alike.
    """
    flags = flags.strip()
    if not flags:
        return flags
    if _OPT_FLAG_RE.search(flags):
        return flags
    tokens = set(flags.split())
    prefix = ["-O3"]
    if "-DNDEBUG" not in tokens and "-UNDEBUG" not in tokens:
        prefix.append("-DNDEBUG")
    if "-fno-omit-frame-pointer" not in tokens and "-fomit-frame-pointer" not in tokens:
        prefix.append("-fno-omit-frame-pointer")
    if "-mno-omit-leaf-frame-pointer" not in tokens and "-momit-leaf-frame-pointer" not in tokens:
        prefix.append("-mno-omit-leaf-frame-pointer")
    return " ".join(prefix) + " " + flags


def _expand_env_value(val: str, ctx: dict[str, str]) -> str:
    for k, v in ctx.items():
        token = "{" + k + "}"
        if token in val:
            val = val.replace(token, v)
    return val


def bundle_wheel_libs(
    wheel_path: Path,
    lib_prefixes: list[str],
    out_dir: Path,
    log_fp,
) -> Path:
    """Bundle container-only shared libraries matching `lib_prefixes` into `<pkg>.libs/` and fix RPATHs."""
    if not lib_prefixes:
        return wheel_path
    out_dir.mkdir(parents=True, exist_ok=True)
    norm_dist = wheel_path.name.split("-")[0].lower()
    libs_subdir = f"{norm_dist}.libs"

    with tempfile.TemporaryDirectory(prefix="pyjit-bundle-") as tmpdir:
        tmp = Path(tmpdir)
        with zipfile.ZipFile(wheel_path, "r") as zf:
            zf.extractall(tmp)

        so_files = [
            p for p in tmp.rglob("*")
            if p.is_file() and (p.name.endswith(".so") or ".so." in p.name)
        ]
        libs_to_copy: dict[str, Path] = {}
        so_needing_rpath: set[Path] = set()

        def scan_elf(elf: Path) -> None:
            ldd_res = subprocess.run(["ldd", str(elf)], capture_output=True, text=True, check=False)
            if ldd_res.returncode != 0:
                return
            for line in ldd_res.stdout.splitlines():
                if "=>" not in line:
                    continue
                left, right = line.split("=>", 1)
                soname = left.strip()
                resolved_str = right.strip().split(" ", 1)[0]
                if not resolved_str.startswith("/"):
                    continue
                if any(soname.startswith(pref) for pref in lib_prefixes):
                    so_needing_rpath.add(elf)
                    if soname not in libs_to_copy:
                        libs_to_copy[soname] = Path(resolved_str).resolve()

        for elf in so_files:
            scan_elf(elf)

        if not libs_to_copy:
            log_fp.write(f"=== bundle_libs: no libs matching {lib_prefixes} found ===\n")
            return wheel_path

        libs_dir = tmp / libs_subdir
        libs_dir.mkdir(parents=True, exist_ok=True)
        for soname, real_src in sorted(libs_to_copy.items()):
            dst = libs_dir / soname
            shutil.copy2(real_src, dst)
            dst.chmod(0o755)
            subprocess.run(["patchelf", "--set-rpath", "$ORIGIN", str(dst)], check=True, stdout=log_fp, stderr=log_fp)
            log_fp.write(f"=== Bundled {soname} <- {real_src} ===\n")

        for elf in sorted(so_needing_rpath):
            rel_dir = elf.parent.relative_to(tmp)
            rel_to_libs = posixpath.relpath(libs_subdir, str(rel_dir) if str(rel_dir) != "." else ".")
            new_entry = "$ORIGIN" if rel_to_libs == "." else f"$ORIGIN/{rel_to_libs}"
            cur = subprocess.run(
                ["patchelf", "--print-rpath", str(elf)], capture_output=True, text=True, check=False
            ).stdout.strip()
            parts = [p for p in cur.split(":") if p]
            if new_entry not in parts:
                parts.append(new_entry)
            subprocess.run(
                ["patchelf", "--set-rpath", ":".join(parts), str(elf)],
                check=True,
                stdout=log_fp,
                stderr=log_fp,
            )

        # Regenerate RECORD
        dist_infos = list(tmp.glob("*.dist-info"))
        if len(dist_infos) != 1:
            raise RuntimeError(f"Expected 1 .dist-info in {wheel_path.name}, found {dist_infos}")
        record_path = dist_infos[0] / "RECORD"
        rows: list[tuple[str, str, str]] = []
        for p in sorted(tmp.rglob("*")):
            if not p.is_file():
                continue
            rel = p.relative_to(tmp).as_posix()
            if p == record_path:
                rows.append((rel, "", ""))
            else:
                data = p.read_bytes()
                digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode("ascii")
                rows.append((rel, f"sha256={digest}", str(len(data))))
        buf = io.StringIO()
        writer = csv.writer(buf, lineterminator="\n")
        writer.writerows(rows)
        record_path.write_text(buf.getvalue(), encoding="utf-8")

        out_whl = out_dir / wheel_path.name
        with zipfile.ZipFile(out_whl, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            for p in sorted(tmp.rglob("*")):
                if p.is_file():
                    zf.write(p, p.relative_to(tmp).as_posix())
        return out_whl


def ensure_tj95_build_venv(
    python_exe: Path,
    work_dir: Path,
    buildtools_dir: Path,
    *,
    soabi: str | None = None,
) -> Path:
    """Create/reuse a clean PyJIT build venv matching python_exe with pure-Python PEP 517 backends."""
    prefix_tag = python_exe.resolve().parent.parent.name
    venv_dir = work_dir / f"build-venv-{prefix_tag}"
    venv_py = venv_dir / "bin" / "python"
    marker = venv_dir / ".ready-v9"
    expected_marker = f"{python_exe.resolve()}\n"
    if venv_py.is_file() and marker.is_file() and marker.read_text(encoding="utf-8") == expected_marker:
        return venv_py

    if soabi is None:
        soabi = wheel_retag.get_python_info(python_exe)["soabi"]
    cache_env = abi_isolated_cache_env(os.environ, work_dir=work_dir, soabi=soabi)

    if venv_dir.exists():
        shutil.rmtree(venv_dir)
    subprocess.run(["uv", "venv", "--python", str(python_exe), str(venv_dir)], env=cache_env, check=True)
    # Install pure-Python build backends (strictly --only-binary :all: from PyPI;
    # all of these are *-none-any.whl pure-Python packages!)
    pure_backends = [
        "setuptools",
        "setuptools-scm",
        "setuptools-rust",
        "wheel",
        "build",
        "packaging",
        "pkgconfig",
        "pycparser",
        "pybind11",
        "cppy",
        "nanobind",
        "versioneer",
        "flit-core",
        "hatchling",
        "meson-python",
        "scikit-build-core",
    ]
    subprocess.run(
        [
            "uv",
            "pip",
            "install",
            "--python",
            str(venv_py),
            "--only-binary",
            ":all:",
            *pure_backends,
        ],
        env=cache_env,
        check=True,
    )
    # Precompile site-packages bytecode so repeated PEP 517 builds start fast on PyJIT.
    subprocess.run(
        [str(venv_py), "-m", "compileall", "-q", str(venv_dir / "lib")],
        check=False,
    )
    marker.write_text(expected_marker, encoding="utf-8")
    return venv_py


def fetch_source(recipe: dict, work_dir: Path) -> Path:
    src_cfg = recipe["source"]
    src_type = src_cfg["type"]
    name = recipe["port"]["name"]
    pkg_name = str(recipe["port"].get("package") or name)
    version = recipe["port"]["version"]
    src_cache = work_dir / "src"
    src_cache.mkdir(parents=True, exist_ok=True)

    if src_type == "pypi-sdist":
        url = src_cfg.get("url")
        sha256 = src_cfg.get("sha256")
        if not url:
            meta_url = f"https://pypi.org/pypi/{pkg_name}/{version}/json"
            req = urllib.request.Request(meta_url, headers={"User-Agent": "pyjit-ports/1.0"})
            with urllib.request.urlopen(req, timeout=60) as resp:
                meta = json.loads(resp.read().decode("utf-8"))
            for item in meta.get("urls", []):
                if item.get("packagetype") == "sdist":
                    url = item["url"]
                    sha256 = sha256 or item.get("digests", {}).get("sha256")
                    break
            if not url:
                raise RuntimeError(f"No sdist found on PyPI for {name}=={version}")
        fname = url.rsplit("/", 1)[-1]
        dst = src_cache / fname
        if dst.is_file():
            if not sha256 or hashlib.sha256(dst.read_bytes()).hexdigest() == sha256:
                return dst
        req = urllib.request.Request(url, headers={"User-Agent": "pyjit-ports/1.0"})
        with urllib.request.urlopen(req, timeout=180) as resp:
            data = resp.read()
        if sha256:
            actual = hashlib.sha256(data).hexdigest()
            if actual != sha256:
                raise RuntimeError(f"SHA256 mismatch for {fname}: expected {sha256}, got {actual}")
        dst.write_bytes(data)
        return dst

    if src_type == "git":
        repo = src_cfg["repo"]
        rev = src_cfg["rev"]
        checkout = src_cache / f"{name}-{version}-git"
        if not checkout.is_dir():
            subprocess.run(
                ["git", "clone", "--depth", "1", "--branch", rev, repo, str(checkout)],
                check=True,
            )
        return checkout

    if src_type == "local":
        return Path(src_cfg["path"]).resolve()

    raise ValueError(f"Unsupported source type: {src_type}")


def prepare_build_tree(src_artifact: Path, recipe: dict, recipe_dir: Path, work_dir: Path, log_fp) -> Path:
    name = recipe["port"]["name"]
    version = recipe["port"]["version"]
    build_dir = work_dir / "build" / f"{name}-{version}"
    if build_dir.exists():
        shutil.rmtree(build_dir)
    build_dir.mkdir(parents=True)

    src_type = recipe["source"]["type"]
    if src_type == "pypi-sdist":
        subprocess.run(
            ["tar", "-xf", str(src_artifact), "-C", str(build_dir)],
            check=True,
            stdout=log_fp,
            stderr=log_fp,
        )
        subdirs = [p for p in build_dir.iterdir() if p.is_dir()]
        if len(subdirs) != 1:
            raise RuntimeError(f"Expected 1 extracted dir in {build_dir}, found {subdirs}")
        src_tree = subdirs[0]
    else:
        src_tree = build_dir / "src"
        shutil.copytree(
            src_artifact,
            src_tree,
            ignore=shutil.ignore_patterns(".git", "target", "build", "dist", "__pycache__"),
        )

    for rel_patch in recipe.get("build", {}).get("patches", []):
        patch_file = recipe_dir / rel_patch
        log_fp.write(f"=== Applying patch {patch_file} ===\n")
        log_fp.flush()
        subprocess.run(
            ["patch", "-p1", "-d", str(src_tree), "-i", str(patch_file)],
            check=True,
            stdout=log_fp,
            stderr=log_fp,
        )

    return src_tree


def run_smoke_test(
    wheel_path: Path,
    import_test: str,
    python_exe: Path,
    wheelhouse: Path,
    depends: list[str],
    log_fp,
    smoke_pypi_deps: list[str] | None = None,
    *,
    work_dir: Path | None = None,
    soabi: str | None = None,
) -> None:
    if soabi is None:
        soabi = wheel_retag.get_python_info(python_exe)["soabi"]
    with tempfile.TemporaryDirectory(prefix="pyjit-smoke-") as tmpdir:
        venv_dir = Path(tmpdir) / "venv"
        cache_base = work_dir if work_dir is not None else Path(tmpdir)
        cache_env = abi_isolated_cache_env(os.environ, work_dir=cache_base, soabi=soabi)
        subprocess.run(
            ["uv", "venv", "--python", str(python_exe), str(venv_dir)],
            env=cache_env,
            check=True,
            stdout=log_fp,
            stderr=log_fp,
        )
        venv_py = venv_dir / "bin" / "python"
        wheels_to_install = [str(wheel_path)]
        for dep in depends:
            dep_whl = _find_dep_wheel(dep, wheelhouse)
            if dep_whl is not None:
                wheels_to_install.append(str(dep_whl))
        subprocess.run(
            [
                "uv",
                "pip",
                "install",
                "--python",
                str(venv_py),
                "--no-deps",
                *wheels_to_install,
            ],
            env=cache_env,
            check=True,
            stdout=log_fp,
            stderr=log_fp,
        )
        if smoke_pypi_deps:
            subprocess.run(
                [
                    "uv",
                    "pip",
                    "install",
                    "--python",
                    str(venv_py),
                    "--find-links",
                    str(wheelhouse),
                    "--only-binary",
                    ":all:",
                    *smoke_pypi_deps,
                ],
                env=cache_env,
                check=True,
                stdout=log_fp,
                stderr=log_fp,
            )
        env = dict(cache_env)
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "on"
        log_fp.write(f"=== Smoke test (PYTHON_JIT=on PYTHON_TRACE=on) ===\n{import_test}\n")
        log_fp.flush()
        subprocess.run(
            [str(venv_py), "-c", import_test],
            env=env,
            check=True,
            stdout=log_fp,
            stderr=log_fp,
        )


def build_port(
    name: str,
    recipe_dir: Path,
    recipe: dict,
    *,
    python_exe: Path,
    buildtools_dir: Path,
    work_dir: Path,
    wheelhouse: Path,
    logs_dir: Path,
    force: bool = False,
    run_smoke: bool = True,
) -> Path:
    version = recipe["port"]["version"]
    kind = recipe["port"]["kind"]
    build_cfg = recipe.get("build", {})
    verify_cfg = recipe.get("verify", {})
    info = wheel_retag.get_python_info(python_exe)
    soabi = info["soabi"]

    wheelhouse.mkdir(parents=True, exist_ok=True)
    logs_dir.mkdir(parents=True, exist_ok=True)
    stamps_dir = wheelhouse / ".stamps"
    stamps_dir.mkdir(parents=True, exist_ok=True)
    stamp_file = stamps_dir / f"{name}.stamp"
    stamp_val = compute_stamp(recipe_dir, recipe, soabi)

    if not force and stamp_file.is_file():
        saved = json.loads(stamp_file.read_text(encoding="utf-8"))
        cached_whl = wheelhouse / saved.get("wheel", "")
        if saved.get("hash") == stamp_val and cached_whl.is_file():
            print(f"[skip] {name}=={version} (up-to-date: {cached_whl.name})")
            return cached_whl

    log_path = logs_dir / f"{name}-{version}.log"
    print(f"[build] {name}=={version} (kind={kind}) -> log: {log_path}")

    with log_path.open("w", encoding="utf-8") as log_fp:
        src_artifact = fetch_source(recipe, work_dir)
        src_tree = prepare_build_tree(src_artifact, recipe, recipe_dir, work_dir, log_fp)

        dist_dir = work_dir / "dist" / f"{name}-{version}"
        if dist_dir.exists():
            shutil.rmtree(dist_dir)
        dist_dir.mkdir(parents=True)

        env = abi_isolated_cache_env(os.environ, work_dir=work_dir, soabi=soabi)
        env["PATH"] = f"{buildtools_dir / 'bin'}:{python_exe.parent}:{env.get('PATH', '')}"
        env.setdefault("SETUPTOOLS_SCM_PRETEND_VERSION", version)
        env_ctx = {
            "PORTS_DIR": str(PORTS_DIR),
            "COMPAT_DIR": str(COMPAT_DIR),
            "WHEELHOUSE": str(wheelhouse),
            "WORK_DIR": str(work_dir),
            "BUILDTOOLS": str(buildtools_dir),
            "PYTHON": str(python_exe),
        }
        for k, v in build_cfg.get("env", {}).items():
            env[str(k)] = _expand_env_value(str(v), env_ctx)

        if build_cfg.get("compat_header"):
            compat_inc = f"-include {COMPAT_DIR / 'pyjit_port_compat.h'}"
            for flag_var in ("CFLAGS", "CXXFLAGS"):
                cur_flags = env.get(flag_var, "")
                if compat_inc not in cur_flags:
                    env[flag_var] = f"{cur_flags} {compat_inc}".strip()

        for flag_var in ("CFLAGS", "CXXFLAGS"):
            if env.get(flag_var, "").strip():
                env[flag_var] = ensure_release_opt_flags(env[flag_var])
                log_fp.write(f"=== Effective {flag_var}={env[flag_var]} ===\n")

        if build_cfg.get("cython_patch"):
            subprocess.run(
                [
                    sys.executable,
                    str(PATCHES_DIR / "cython" / "apply_cython_patch.py"),
                    "--python",
                    str(buildtools_dir / "bin" / "python"),
                ],
                check=True,
                stdout=log_fp,
                stderr=log_fp,
            )
            bt_site = subprocess.check_output(
                [
                    str(buildtools_dir / "bin" / "python"),
                    "-c",
                    "import Cython, pathlib; print(pathlib.Path(Cython.__file__).resolve().parent.parent)",
                ],
                text=True,
            ).strip()
            cur_pp = env.get("PYTHONPATH", "")
            if bt_site and bt_site not in cur_pp.split(":"):
                env["PYTHONPATH"] = f"{bt_site}:{cur_pp}" if cur_pp else bt_site
            for item in build_cfg.get("cythonize_files", []):
                if isinstance(item, dict):
                    pyx_path = src_tree / item["src"]
                    cy_cmd = [str(buildtools_dir / "bin" / "cython"), "-3"]
                    if "out" in item:
                        cy_cmd.extend(["-o", str(src_tree / item["out"])])
                    cy_cmd.extend([str(a) for a in item.get("args", [])])
                    cy_cmd.append(str(pyx_path))
                else:
                    pyx_path = src_tree / item
                    cy_cmd = [str(buildtools_dir / "bin" / "cython"), "-3", str(pyx_path)]
                log_fp.write(f"=== Cythonizing {pyx_path} ===\n")
                log_fp.flush()
                subprocess.run(
                    cy_cmd,
                    cwd=src_tree,
                    env=env,
                    check=True,
                    stdout=log_fp,
                    stderr=log_fp,
                )

        if kind in ("setuptools", "meson", "cmake-cython"):
            build_py = ensure_tj95_build_venv(python_exe, work_dir, buildtools_dir, soabi=soabi)
            env["PATH"] = f"{build_py.parent}:{buildtools_dir / 'bin'}:{python_exe.parent}:{os.environ.get('PATH', '')}"
            if build_cfg.get("nanobind_patch"):
                subprocess.run(
                    [
                        sys.executable,
                        str(PATCHES_DIR / "nanobind" / "apply_nanobind_patch.py"),
                        "--python",
                        str(build_py),
                    ],
                    check=True,
                    stdout=log_fp,
                    stderr=log_fp,
                )
            if build_cfg.get("pybind11_patch"):
                subprocess.run(
                    [
                        sys.executable,
                        str(PATCHES_DIR / "pybind11" / "apply_pybind11_patch.py"),
                        "--python",
                        str(build_py),
                    ],
                    check=True,
                    stdout=log_fp,
                    stderr=log_fp,
                )
            dep_wheels = []
            for dep in build_cfg.get("depends", []):
                dep_whl = _find_dep_wheel(dep, wheelhouse)
                if dep_whl is not None:
                    dep_wheels.append(str(dep_whl))
            if dep_wheels:
                subprocess.run(
                    [
                        "uv",
                        "pip",
                        "install",
                        "--python",
                        str(build_py),
                        "--no-deps",
                        *dep_wheels,
                    ],
                    env=env,
                    check=True,
                    stdout=log_fp,
                    stderr=log_fp,
                )
            extra_build_deps = [str(d) for d in build_cfg.get("extra_build_deps", [])]
            if extra_build_deps:
                subprocess.run(
                    [
                        "uv",
                        "pip",
                        "install",
                        "--python",
                        str(build_py),
                        "--find-links",
                        str(wheelhouse),
                        "--only-binary",
                        ":all:",
                        *extra_build_deps,
                    ],
                    env=env,
                    check=True,
                    stdout=log_fp,
                    stderr=log_fp,
                )
            if dep_wheels:
                if build_cfg.get("cython_patch"):
                    # Expose depends' .pxd files (e.g. numpy) to buildtools' cython CLI
                    bv_site = subprocess.check_output(
                        [
                            str(build_py),
                            "-c",
                            "import sysconfig; print(sysconfig.get_path('purelib'))",
                        ],
                        text=True,
                    ).strip()
                    if bv_site and bv_site not in env.get("PYTHONPATH", "").split(":"):
                        env["PYTHONPATH"] = f"{env['PYTHONPATH']}:{bv_site}" if env.get("PYTHONPATH") else bv_site
            subdir = build_cfg.get("subdir")
            target_dir = src_tree / subdir if subdir else src_tree
            if build_cfg.get("pyo3_patch"):
                env["PYO3_PYTHON"] = str(python_exe)
                env["PYO3_USE_ABI3_FORWARD_COMPATIBILITY"] = "1"
                env["PYO3_USE_STABLE_ABI_FORWARD_COMPATIBILITY"] = "1"
                cargo_manifest = build_cfg.get("cargo_manifest")
                fetch_cmd = ["cargo", "fetch"]
                if cargo_manifest:
                    manifest_path = target_dir / cargo_manifest
                    fetch_cmd.extend(["--manifest-path", str(manifest_path)])
                    cargo_lock = manifest_path.parent / "Cargo.lock"
                else:
                    cargo_lock = target_dir / "Cargo.lock"
                subprocess.run(
                    fetch_cmd, cwd=target_dir, env=env, check=True, stdout=log_fp, stderr=log_fp
                )
                if not cargo_lock.is_file():
                    cargo_lock = target_dir / "Cargo.lock"
                if not cargo_lock.is_file():
                    cargo_lock = src_tree / "Cargo.lock"
                patch_info = json.loads(
                    subprocess.check_output(
                        [
                            sys.executable,
                            str(PATCHES_DIR / "pyo3" / "prepare_pyo3_patch.py"),
                            "--cargo-lock",
                            str(cargo_lock),
                            "--work-dir",
                            str(work_dir),
                            "--json",
                        ],
                        env=env,
                        text=True,
                    )
                )
                cargo_cfg_dir = target_dir / ".cargo"
                cargo_cfg_dir.mkdir(parents=True, exist_ok=True)
                cargo_cfg_file = cargo_cfg_dir / "config.toml"
                existing = cargo_cfg_file.read_text(encoding="utf-8") if cargo_cfg_file.is_file() else ""
                patch_toml = (
                    '\n[patch.crates-io]\n'
                    f'pyo3 = {{ path = "{patch_info["pyo3"]}" }}\n'
                    f'pyo3-ffi = {{ path = "{patch_info["pyo3-ffi"]}" }}\n'
                )
                cargo_cfg_file.write_text(existing + patch_toml, encoding="utf-8")
            cmd = [
                str(build_py),
                "-m",
                "build",
                "--wheel",
                "--no-isolation",
                "--skip-dependency-check",
                "--outdir",
                str(dist_dir),
                str(target_dir),
            ]
            for opt in build_cfg.get("config_settings", []):
                cmd.extend(["-C", str(opt)])
            log_fp.write(f"=== Running: {' '.join(cmd)} ===\n")
            log_fp.flush()
            subprocess.run(cmd, env=env, check=True, stdout=log_fp, stderr=log_fp)

        elif kind == "maturin":
            subdir = build_cfg.get("subdir")
            target_dir = src_tree / subdir if subdir else src_tree
            env["PYO3_PYTHON"] = str(python_exe)
            env["PYO3_USE_ABI3_FORWARD_COMPATIBILITY"] = "1"
            env["PYO3_USE_STABLE_ABI_FORWARD_COMPATIBILITY"] = "1"
            cargo_profile = build_cfg.get("cargo_profile")
            profile_args = ["--profile", str(cargo_profile)] if cargo_profile else ["--release"]
            cmd = [
                str(buildtools_dir / "bin" / "maturin"),
                "build",
                *profile_args,
                "-i",
                str(python_exe),
                "-o",
                str(dist_dir),
                *[str(a) for a in build_cfg.get("maturin_args", [])],
            ]
            if build_cfg.get("pyo3_patch"):
                cargo_manifest = build_cfg.get("cargo_manifest")
                fetch_cmd = ["cargo", "fetch"]
                if cargo_manifest:
                    manifest_path = target_dir / cargo_manifest
                    fetch_cmd.extend(["--manifest-path", str(manifest_path)])
                    cargo_lock = manifest_path.parent / "Cargo.lock"
                else:
                    cargo_lock = target_dir / "Cargo.lock"
                subprocess.run(
                    fetch_cmd, cwd=target_dir, env=env, check=True, stdout=log_fp, stderr=log_fp
                )
                if not cargo_lock.is_file():
                    cargo_lock = target_dir / "Cargo.lock"
                if not cargo_lock.is_file():
                    cargo_lock = src_tree / "Cargo.lock"
                patch_info = json.loads(
                    subprocess.check_output(
                        [
                            sys.executable,
                            str(PATCHES_DIR / "pyo3" / "prepare_pyo3_patch.py"),
                            "--cargo-lock",
                            str(cargo_lock),
                            "--work-dir",
                            str(work_dir),
                            "--json",
                        ],
                        env=env,
                        text=True,
                    )
                )
                cmd.extend(
                    [
                        "--config",
                        f'patch.crates-io.pyo3.path="{patch_info["pyo3"]}"',
                        "--config",
                        f'patch.crates-io.pyo3-ffi.path="{patch_info["pyo3-ffi"]}"',
                    ]
                )
            log_fp.write(f"=== Running: {' '.join(cmd)} ===\n")
            log_fp.flush()
            subprocess.run(cmd, cwd=target_dir, env=env, check=True, stdout=log_fp, stderr=log_fp)

        elif kind == "script":
            script_rel = build_cfg.get("script")
            if not script_rel:
                raise ValueError(f"Port '{name}' has kind='script' but no build.script")
            script_path = (recipe_dir / script_rel).resolve()
            build_py = ensure_tj95_build_venv(python_exe, work_dir, buildtools_dir, soabi=soabi)
            if build_cfg.get("nanobind_patch"):
                subprocess.run(
                    [
                        sys.executable,
                        str(PATCHES_DIR / "nanobind" / "apply_nanobind_patch.py"),
                        "--python",
                        str(build_py),
                    ],
                    check=True,
                    stdout=log_fp,
                    stderr=log_fp,
                )
            if build_cfg.get("pybind11_patch"):
                subprocess.run(
                    [
                        sys.executable,
                        str(PATCHES_DIR / "pybind11" / "apply_pybind11_patch.py"),
                        "--python",
                        str(build_py),
                    ],
                    check=True,
                    stdout=log_fp,
                    stderr=log_fp,
                )
            extra_build_deps = [str(d) for d in build_cfg.get("extra_build_deps", [])]
            if extra_build_deps:
                subprocess.run(
                    [
                        "uv",
                        "pip",
                        "install",
                        "--python",
                        str(build_py),
                        "--find-links",
                        str(wheelhouse),
                        "--only-binary",
                        ":all:",
                        *extra_build_deps,
                    ],
                    env=env,
                    check=True,
                    stdout=log_fp,
                    stderr=log_fp,
                )
            dep_wheels = []
            for dep in build_cfg.get("depends", []):
                dep_whl = _find_dep_wheel(dep, wheelhouse)
                if dep_whl is not None:
                    dep_wheels.append(str(dep_whl))
            if dep_wheels:
                subprocess.run(
                    [
                        "uv",
                        "pip",
                        "install",
                        "--python",
                        str(build_py),
                        "--no-deps",
                        *dep_wheels,
                    ],
                    env=env,
                    check=True,
                    stdout=log_fp,
                    stderr=log_fp,
                )
            env["SRC_TREE"] = str(src_tree)
            env["DIST_DIR"] = str(dist_dir)
            env["PYTHON_EXE"] = str(python_exe)
            env["BUILD_PY"] = str(build_py)
            env["BUILDTOOLS_DIR"] = str(buildtools_dir)
            env["WHEELHOUSE"] = str(wheelhouse)
            env["WORK_DIR"] = str(work_dir)
            env["PORTS_DIR"] = str(PORTS_DIR)
            env["COMPAT_DIR"] = str(COMPAT_DIR)
            env["RECIPE_DIR"] = str(recipe_dir)
            env["PORT_NAME"] = name
            env["PORT_VERSION"] = version
            cmd = ["bash", str(script_path)]
            log_fp.write(f"=== Running script: {' '.join(cmd)} ===\n")
            log_fp.flush()
            subprocess.run(cmd, cwd=src_tree, env=env, check=True, stdout=log_fp, stderr=log_fp)

        else:
            raise ValueError(f"Unsupported port kind: {kind}")

        wheels = list(dist_dir.glob("*.whl"))
        if len(wheels) != 1:
            raise RuntimeError(f"Expected 1 built wheel in {dist_dir}, found {wheels}")
        built_whl = wheels[0]

        built_ver = built_whl.name.split("-")[1]
        if built_ver != version:
            raise RuntimeError(
                f"Built wheel version mismatch for {name}: expected {version}, got {built_ver} ({built_whl.name})"
            )

        bundle_prefixes = build_cfg.get("bundle_libs", [])
        if bundle_prefixes:
            built_whl = bundle_wheel_libs(built_whl, [str(p) for p in bundle_prefixes], dist_dir / "bundled", log_fp)

        if build_cfg.get("retag_abi3_to_pyjit"):
            built_whl = wheel_retag.retag_wheel(
                built_whl, dist_dir / "retagged", python_exe=python_exe, retag_abi3=True
            )
        elif not built_whl.name.endswith("-none-any.whl"):
            # Normalize setuptools/meson SOABI wheel tag (e.g. boilvalrc3_316_...) to cp316-cp316-linux_x86_64
            # so uv accepts the wheel while keeping *.boilvalrc3-316-x86_64-linux-gnu.so inside.
            built_whl = wheel_retag.retag_wheel(
                built_whl, dist_dir / "retagged", python_exe=python_exe, normalize_pyjit_tag=True
            )

        if verify_cfg.get("check_soabi", True):
            expect_native = verify_cfg.get("expect_native", True)
            ver_res = wheel_retag.verify_wheel(
                built_whl,
                python_exe=python_exe,
                expect_native=expect_native,
                fail_on_o0=not verify_cfg.get("allow_o0", False),
            )
            log_fp.write(f"=== ABI verify PASSED ===\n{json.dumps(ver_res, indent=2)}\n")
            log_fp.flush()

        import_test = verify_cfg.get("import_test")
        if run_smoke and import_test:
            smoke_deps = list(build_cfg.get("depends", [])) + list(verify_cfg.get("smoke_depends", []))
            run_smoke_test(
                built_whl,
                import_test,
                python_exe,
                wheelhouse,
                smoke_deps,
                log_fp,
                smoke_pypi_deps=verify_cfg.get("smoke_pypi_deps"),
                work_dir=work_dir,
                soabi=soabi,
            )
            log_fp.write("=== Smoke test PASSED ===\n")
            log_fp.flush()

        # Publish verified wheel while preserving sibling versioned recipes for the same dist
        # (e.g. coverage==7.18.0 and coverage-7.3.2==7.3.2 coexisting in the same wheelhouse).
        norm_dist = normalize_dist_name(built_whl.name.split("-")[0])
        sibling_versions = {
            str(rdata["port"]["version"])
            for rname, (_, rdata) in load_recipes().items()
            if rname != name and recipe_dist_name(rdata) == norm_dist
        }
        for old in wheelhouse.glob("*.whl"):
            old_parts = old.name.split("-")
            if normalize_dist_name(old_parts[0]) != norm_dist:
                continue
            old_ver = old_parts[1] if len(old_parts) >= 2 else ""
            if old_ver in sibling_versions:
                continue
            old.unlink()
        final_whl = wheelhouse / built_whl.name
        shutil.copy2(built_whl, final_whl)
        stamp_file.write_text(
            json.dumps({"name": name, "version": version, "wheel": final_whl.name, "hash": stamp_val}, indent=2),
            encoding="utf-8",
        )
        print(f"[ok] {name}=={version} -> {final_whl.name}")
        return final_whl


def run_port_in_container(
    name: str,
    recipe_dir: Path,
    recipe: dict,
    container_kind: str,
    *,
    python_exe: Path,
    cpython_src: Path | None,
    work_dir: Path,
    wheelhouse: Path,
    logs_dir: Path,
    force: bool = False,
    run_smoke: bool = True,
) -> Path:
    """Build a port inside a minimal-privilege Docker container, then verify & smoke-test on host."""
    if container_kind not in CONTAINER_IMAGES:
        raise ValueError(f"Unknown container image kind '{container_kind}'; expected one of {sorted(CONTAINER_IMAGES)}")
    image = CONTAINER_IMAGES[container_kind]
    version = recipe["port"]["version"]
    build_cfg = recipe.get("build", {})
    verify_cfg = recipe.get("verify", {})

    info = wheel_retag.get_python_info(python_exe)
    soabi = info["soabi"]
    wheelhouse.mkdir(parents=True, exist_ok=True)
    logs_dir.mkdir(parents=True, exist_ok=True)
    stamps_dir = wheelhouse / ".stamps"
    stamps_dir.mkdir(parents=True, exist_ok=True)
    stamp_file = stamps_dir / f"{name}.stamp"
    stamp_val = compute_stamp(recipe_dir, recipe, soabi)

    if not force and stamp_file.is_file():
        saved = json.loads(stamp_file.read_text(encoding="utf-8"))
        cached_whl = wheelhouse / saved.get("wheel", "")
        if saved.get("hash") == stamp_val and cached_whl.is_file():
            print(f"[skip] {name}=={version} (up-to-date: {cached_whl.name})")
            return cached_whl

    # Ensure Docker image exists
    inspect = subprocess.run(["docker", "image", "inspect", image], capture_output=True, text=True, check=False)
    if inspect.returncode != 0:
        raise RuntimeError(
            f"Docker image '{image}' not found. Build it first:\n"
            f"  docker build -t {image} -f {DOCKER_DIR}/Dockerfile.{container_kind} {DOCKER_DIR}"
        )

    container_work = (work_dir / "container").resolve()
    safe_abi = sanitize_abi_tag(soabi)
    for sub in ("home", "cargo", f"uv-cache/{safe_abi}", f"pip-cache/{safe_abi}", "bazel"):
        (container_work / sub).mkdir(parents=True, exist_ok=True)

    python_resolved = python_exe.resolve()
    python_prefix = python_resolved.parent.parent
    uid, gid = os.getuid(), os.getgid()

    docker_cmd = [
        "docker", "run", "--rm",
        "--user", f"{uid}:{gid}",
        "--cap-drop=ALL",
        "--security-opt=no-new-privileges:true",
        "-v", f"{python_prefix}:{python_prefix}:ro",
        "-v", f"{PORTS_DIR.resolve()}:/ports:ro",
        "-v", f"{wheelhouse.resolve()}:/wheelhouse:rw",
        "-v", f"{container_work}:/work:rw",
        "-v", f"{logs_dir.resolve()}:/logs:rw",
        "-e", "HOME=/work/home",
        "-e", "CARGO_HOME=/work/cargo",
        "-e", f"UV_CACHE_DIR=/work/uv-cache/{safe_abi}",
        "-e", f"PIP_CACHE_DIR=/work/pip-cache/{safe_abi}",
        "-e", "BAZEL_OUTPUT_USER_ROOT=/work/bazel",
        "-e", "TEST_TMPDIR=/work/bazel",
        "-e", "PYJIT_IN_CONTAINER=1",
        "-e", "AR=ar",
        "-e", "MAKEFLAGS=-j4",
        "-e", "CMAKE_BUILD_PARALLEL_LEVEL=4",
        "-e", "CARGO_BUILD_JOBS=4",
    ]
    if cpython_src and cpython_src.is_dir():
        docker_cmd.extend(["-v", f"{cpython_src.resolve()}:/src/cpython:ro"])
    if recipe.get("source", {}).get("type") == "local":
        local_src = Path(recipe["source"]["path"]).resolve()
        docker_cmd.extend(["-v", f"{local_src}:{local_src}:ro"])

    docker_cmd.extend([
        image,
        "python3", "/ports/build_ports.py",
        "--in-container",
        "--python", str(python_resolved),
        "--buildtools", "/opt/buildtools",
        "--work-dir", "/work",
        "--wheelhouse", "/wheelhouse",
        "--logs-dir", "/logs",
        "--no-smoke",
    ])
    if force:
        docker_cmd.append("--force")
    docker_cmd.append(name)

    print(f"[container:{container_kind}] {name}=={version} (image={image})")
    subprocess.run(docker_cmd, check=True)

    # Locate the wheel published by the container build and run host-side verification + smoke test.
    saved = json.loads(stamp_file.read_text(encoding="utf-8"))
    final_whl = wheelhouse / saved["wheel"]
    log_path = logs_dir / f"{name}-{version}.log"
    try:
        with log_path.open("a", encoding="utf-8") as log_fp:
            if verify_cfg.get("check_soabi", True):
                expect_native = verify_cfg.get("expect_native", True)
                ver_res = wheel_retag.verify_wheel(
                    final_whl,
                    python_exe=python_exe,
                    expect_native=expect_native,
                    fail_on_o0=not verify_cfg.get("allow_o0", False),
                )
                log_fp.write(f"=== Host ABI verify PASSED ===\n{json.dumps(ver_res, indent=2)}\n")
                log_fp.flush()

            import_test = verify_cfg.get("import_test")
            if run_smoke and import_test:
                smoke_deps = list(build_cfg.get("depends", [])) + list(verify_cfg.get("smoke_depends", []))
                run_smoke_test(
                    final_whl,
                    import_test,
                    python_exe,
                    wheelhouse,
                    smoke_deps,
                    log_fp,
                    smoke_pypi_deps=verify_cfg.get("smoke_pypi_deps"),
                    work_dir=work_dir,
                    soabi=soabi,
                )
                log_fp.write("=== Host smoke test PASSED ===\n")
                log_fp.flush()
    except Exception:
        # Remove stamp so broken container wheels are never treated as cached-good.
        if stamp_file.is_file():
            stamp_file.unlink()
        raise

    print(f"[host-ok] {name}=={version} -> {final_whl.name}")
    return final_whl


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ports", nargs="*", help="Specific port names to build")
    parser.add_argument("--phase", help="Build all ports matching this phase (e.g. 1a)")
    parser.add_argument("--all", action="store_true", help="Build all recipes")
    parser.add_argument("--list", action="store_true", help="List available recipes")
    parser.add_argument(
        "--list-o0",
        action="store_true",
        help="Scan wheelhouse for -O0 compiled wheels and _PyBorrow_* users",
    )
    parser.add_argument("--force", action="store_true", help="Rebuild ignoring cached stamps")
    parser.add_argument("--no-smoke", action="store_true", help="Skip isolated import smoke test")
    parser.add_argument(
        "--container",
        choices=["auto", "none", *sorted(CONTAINER_IMAGES)],
        default="auto",
        help="Container execution mode: 'auto' uses recipe build.container, 'none' forces host, or force an image",
    )
    parser.add_argument("--in-container", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--python", type=Path, default=DEFAULT_PYTHON)
    parser.add_argument("--cpython-src", type=Path, default=DEFAULT_CPYTHON_SRC)
    parser.add_argument("--buildtools", type=Path, default=DEFAULT_BUILDTOOLS)
    parser.add_argument("--work-dir", type=Path, default=DEFAULT_WORK)
    parser.add_argument("--wheelhouse", type=Path, default=DEFAULT_WHEELHOUSE)
    parser.add_argument("--logs-dir", type=Path, default=DEFAULT_LOGS)
    args = parser.parse_args()

    recipes = load_recipes()
    if args.list:
        for name, (_, data) in sorted(recipes.items()):
            p = data["port"]
            b = data.get("build", {})
            deps = b.get("depends", [])
            ctr = b.get("container", "-")
            print(f"{name:22s} {p['version']:10s} phase={p.get('phase','-'):4s} kind={p['kind']:12s} ctr={ctr:7s} deps={deps}")
        return 0

    if args.list_o0:
        dist_ver_to_recipe: dict[tuple[str, str], str] = {}
        dist_to_recipe: dict[str, str] = {}
        for rname, (_, rdata) in recipes.items():
            norm = recipe_dist_name(rdata)
            ver = str(rdata["port"]["version"])
            dist_ver_to_recipe[(norm, ver)] = rname
            dist_to_recipe.setdefault(norm, rname)
        o0_recipes: list[str] = []
        borrow_recipes: list[str] = []
        o0_unmapped: list[str] = []
        for whl in sorted(args.wheelhouse.glob("*.whl")):
            if whl.name.endswith("-none-any.whl"):
                continue
            scan = wheel_retag.inspect_wheel_o0_and_borrow(whl)
            if scan["ext_count"] == 0:
                continue
            wparts = whl.name.split("-")
            dist_norm = normalize_dist_name(wparts[0])
            wver = wparts[1] if len(wparts) >= 2 else ""
            rname = dist_ver_to_recipe.get((dist_norm, wver)) or dist_to_recipe.get(dist_norm)
            is_o0 = bool(scan["likely_o0"])
            borrows = list(scan["borrow_symbols"])
            if is_o0:
                if rname:
                    o0_recipes.append(rname)
                else:
                    o0_unmapped.append(whl.name)
            if borrows and rname:
                borrow_recipes.append(rname)
            if is_o0 or borrows:
                tag = ("O0 " if is_o0 else "   ") + ("BORROW" if borrows else "      ")
                o0_desc = ", ".join(
                    f"{Path(e['ext']).name}({e['o0_funcs']}/{e['total_funcs']}={float(e['ratio']):.0%})"
                    for e in scan["o0_extensions"][:2]
                )
                print(
                    f"{tag} | {(rname or dist_norm):24s} | {whl.name:56s} | "
                    f"o0=[{o0_desc}] borrow={borrows}"
                )
        o0_recipes = sorted(set(o0_recipes))
        borrow_recipes = sorted(set(borrow_recipes))
        union = topo_sort(sorted(set(o0_recipes) | set(borrow_recipes)), recipes)
        print(f"\n-O0 recipes ({len(o0_recipes)}): {' '.join(o0_recipes)}")
        if o0_unmapped:
            print(f"-O0 unmapped wheels ({len(o0_unmapped)}): {' '.join(o0_unmapped)}")
        print(f"_PyBorrow_* recipes ({len(borrow_recipes)}): {' '.join(borrow_recipes)}")
        print(f"Union in topo order ({len(union)}): {' '.join(union)}")
        return 0

    if args.all:
        targets = sorted(recipes.keys())
    elif args.phase:
        targets = [
            n for n, (_, d) in sorted(recipes.items()) if str(d["port"].get("phase", "")) == args.phase
        ]
    elif args.ports:
        targets = args.ports
    else:
        parser.error("Specify port names, --phase <phase>, --all, or --list")

    # Sanity-check prefix before building
    info = wheel_retag.get_python_info(args.python)
    inc = Path(info["include"])
    if not (inc / "Python.h").is_file():
        raise RuntimeError(f"Python.h not found under {inc}; rebuild tj95-ports-prefix first!")

    ordered = topo_sort(targets, recipes)
    print(f"PyJIT target: {args.python} (SOABI={info['soabi']})")
    print(f"Build plan ({len(ordered)}): {', '.join(ordered)}")

    for name in ordered:
        rdir, rdata = recipes[name]
        recipe_ctr = rdata.get("build", {}).get("container")
        effective_ctr: str | None = None
        if not args.in_container:
            if args.container in CONTAINER_IMAGES:
                effective_ctr = args.container
            elif args.container == "auto" and recipe_ctr:
                effective_ctr = str(recipe_ctr)

        if effective_ctr:
            run_port_in_container(
                name,
                rdir,
                rdata,
                effective_ctr,
                python_exe=args.python,
                cpython_src=args.cpython_src,
                work_dir=args.work_dir,
                wheelhouse=args.wheelhouse,
                logs_dir=args.logs_dir,
                force=args.force,
                run_smoke=not args.no_smoke,
            )
        else:
            build_port(
                name,
                rdir,
                rdata,
                python_exe=args.python,
                buildtools_dir=args.buildtools,
                work_dir=args.work_dir,
                wheelhouse=args.wheelhouse,
                logs_dir=args.logs_dir,
                force=args.force,
                run_smoke=not args.no_smoke,
            )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
