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
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import tomllib
import urllib.request
from pathlib import Path

PORTS_DIR = Path(__file__).resolve().parent
RECIPES_DIR = PORTS_DIR / "recipes"
PATCHES_DIR = PORTS_DIR / "patches"

DEFAULT_BASE = Path("/home/power/code/cpython/.worktrees/python-boil-the-ocean/build")
DEFAULT_PYTHON = DEFAULT_BASE / "tj95-ports-prefix" / "bin" / "python3"
DEFAULT_BUILDTOOLS = DEFAULT_BASE / "ports-buildtools"
DEFAULT_WORK = DEFAULT_BASE / "ports-work"
DEFAULT_WHEELHOUSE = DEFAULT_BASE / "ports-wheelhouse"
DEFAULT_LOGS = DEFAULT_BASE / "ports-logs"

sys.path.insert(0, str(PORTS_DIR))
import wheel_retag  # noqa: E402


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
    return h.hexdigest()


def ensure_tj95_build_venv(
    python_exe: Path,
    work_dir: Path,
    buildtools_dir: Path,
) -> Path:
    """Create/reuse a clean PyJIT build venv matching python_exe with pure-Python PEP 517 backends."""
    prefix_tag = python_exe.resolve().parent.parent.name
    venv_dir = work_dir / f"build-venv-{prefix_tag}"
    venv_py = venv_dir / "bin" / "python"
    marker = venv_dir / ".ready-v9"
    expected_marker = f"{python_exe.resolve()}\n"
    if venv_py.is_file() and marker.is_file() and marker.read_text(encoding="utf-8") == expected_marker:
        return venv_py

    if venv_dir.exists():
        shutil.rmtree(venv_dir)
    subprocess.run(["uv", "venv", "--python", str(python_exe), str(venv_dir)], check=True)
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
    version = recipe["port"]["version"]
    src_cache = work_dir / "src"
    src_cache.mkdir(parents=True, exist_ok=True)

    if src_type == "pypi-sdist":
        url = src_cfg.get("url")
        sha256 = src_cfg.get("sha256")
        if not url:
            meta_url = f"https://pypi.org/pypi/{name}/{version}/json"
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
) -> None:
    with tempfile.TemporaryDirectory(prefix="pyjit-smoke-") as tmpdir:
        venv_dir = Path(tmpdir) / "venv"
        subprocess.run(
            ["uv", "venv", "--python", str(python_exe), str(venv_dir)],
            check=True,
            stdout=log_fp,
            stderr=log_fp,
        )
        venv_py = venv_dir / "bin" / "python"
        wheels_to_install = [str(wheel_path)]
        for dep in depends:
            norm = dep.replace("-", "_").lower()
            for whl in sorted(wheelhouse.glob("*.whl")):
                if whl.name.split("-")[0].lower() == norm:
                    wheels_to_install.append(str(whl))
                    break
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
                    "--only-binary",
                    ":all:",
                    *smoke_pypi_deps,
                ],
                check=True,
                stdout=log_fp,
                stderr=log_fp,
            )
        env = os.environ.copy()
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

        env = os.environ.copy()
        env["PATH"] = f"{buildtools_dir / 'bin'}:{python_exe.parent}:{env.get('PATH', '')}"
        env.setdefault("SETUPTOOLS_SCM_PRETEND_VERSION", version)
        for k, v in build_cfg.get("env", {}).items():
            env[str(k)] = str(v)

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
            if "PYTHONPATH" not in env:
                bt_site = subprocess.check_output(
                    [
                        str(buildtools_dir / "bin" / "python"),
                        "-c",
                        "import Cython, pathlib; print(pathlib.Path(Cython.__file__).resolve().parent.parent)",
                    ],
                    text=True,
                ).strip()
                env["PYTHONPATH"] = bt_site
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
            build_py = ensure_tj95_build_venv(python_exe, work_dir, buildtools_dir)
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
            dep_wheels = []
            for dep in build_cfg.get("depends", []):
                norm = dep.replace("-", "_").lower()
                for whl in sorted(wheelhouse.glob("*.whl")):
                    if whl.name.split("-")[0].lower() == norm:
                        dep_wheels.append(str(whl))
                        break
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
                    check=True,
                    stdout=log_fp,
                    stderr=log_fp,
                )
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
                built_whl, python_exe=python_exe, expect_native=expect_native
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
            )
            log_fp.write("=== Smoke test PASSED ===\n")
            log_fp.flush()

        # Publish verified wheel (removing older wheels for same dist name)
        norm_dist = wheel_retag.re.sub(r"[-_.]+", "_", name).lower()
        for old in wheelhouse.glob("*.whl"):
            if old.name.split("-")[0].lower() == norm_dist:
                old.unlink()
        final_whl = wheelhouse / built_whl.name
        shutil.copy2(built_whl, final_whl)
        stamp_file.write_text(
            json.dumps({"name": name, "version": version, "wheel": final_whl.name, "hash": stamp_val}, indent=2),
            encoding="utf-8",
        )
        print(f"[ok] {name}=={version} -> {final_whl.name}")
        return final_whl


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ports", nargs="*", help="Specific port names to build")
    parser.add_argument("--phase", help="Build all ports matching this phase (e.g. 1a)")
    parser.add_argument("--all", action="store_true", help="Build all recipes")
    parser.add_argument("--list", action="store_true", help="List available recipes")
    parser.add_argument("--force", action="store_true", help="Rebuild ignoring cached stamps")
    parser.add_argument("--no-smoke", action="store_true", help="Skip isolated import smoke test")
    parser.add_argument("--python", type=Path, default=DEFAULT_PYTHON)
    parser.add_argument("--buildtools", type=Path, default=DEFAULT_BUILDTOOLS)
    parser.add_argument("--work-dir", type=Path, default=DEFAULT_WORK)
    parser.add_argument("--wheelhouse", type=Path, default=DEFAULT_WHEELHOUSE)
    parser.add_argument("--logs-dir", type=Path, default=DEFAULT_LOGS)
    args = parser.parse_args()

    recipes = load_recipes()
    if args.list:
        for name, (_, data) in sorted(recipes.items()):
            p = data["port"]
            deps = data.get("build", {}).get("depends", [])
            print(f"{name:22s} {p['version']:10s} phase={p.get('phase','-'):4s} kind={p['kind']:12s} deps={deps}")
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
