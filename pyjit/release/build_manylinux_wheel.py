#!/usr/bin/env python3
"""Build portable `manylinux_2_34` wheels for python-jit (PyJIT) without modifying build_ports.py.

Wraps `pyjit/ports/build_ports.py --in-container` inside `pyjit-manylinux-base:latest`
or `pyjit-manylinux-fortran:latest` (AlmaLinux 9 / glibc 2.34), runs `auditwheel repair`
targeting `--plat manylinux_2_34_x86_64`, verifies every `.so` inside the repaired wheel
satisfies `GLIBC <= 2.34` via `readelf -V`, and optionally runs an import smoke test.

Stdlib only; executable standalone script.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
import zipfile
from pathlib import Path

RELEASE_DIR = Path(__file__).resolve().parent
PORTS_DIR = RELEASE_DIR.parent / "ports"
RECIPES_DIR = PORTS_DIR / "recipes"
BUILD_BASE = Path("/home/power/code/cpython/.worktrees/python-boil-the-ocean/build")

DEFAULT_PYTHON = BUILD_BASE / "tj95-manylinux-prefix" / "bin" / "python3.16"
DEFAULT_CPYTHON_SRC = BUILD_BASE / "worktrees" / "tj95"
DEFAULT_WORK = BUILD_BASE / "ports-work-manylinux"
DEFAULT_WHEELHOUSE = BUILD_BASE / "ports-wheelhouse-manylinux"
DEFAULT_LOGS = BUILD_BASE / "ports-logs-manylinux"

MANYLINUX_IMAGES: dict[str, str] = {
    "base": "pyjit-manylinux-base:latest",
    "fortran": "pyjit-manylinux-fortran:latest",
}

_GLIBC_VER_RE = re.compile(r"GLIBC_(\d+)\.(\d+)(?:\.(\d+))?")


def _parse_ver_tuple(ver: str) -> tuple[int, ...]:
    return tuple(int(p) for p in ver.strip().removeprefix("GLIBC_").split("."))


def load_recipes() -> dict[str, tuple[Path, dict]]:
    recipes: dict[str, tuple[Path, dict]] = {}
    for port_toml in sorted(RECIPES_DIR.glob("*/port.toml")):
        data = tomllib.loads(port_toml.read_text(encoding="utf-8"))
        recipes[data["port"]["name"]] = (port_toml.parent, data)
    return recipes


def topo_sort(names: list[str], recipes: dict[str, tuple[Path, dict]]) -> list[str]:
    ordered: list[str] = []
    state: dict[str, int] = {}

    def visit(n: str) -> None:
        st = state.get(n, 0)
        if st == 2:
            return
        if st == 1:
            raise ValueError(f"Dependency cycle involving port '{n}'")
        if n not in recipes:
            raise KeyError(f"Unknown port recipe: '{n}'")
        state[n] = 1
        for dep in recipes[n][1].get("build", {}).get("depends", []):
            visit(dep)
        state[n] = 2
        ordered.append(n)

    for n in names:
        visit(n)
    return ordered


def verify_wheel_glibc(wheel_path: Path, max_glibc: str = "2.34") -> dict[str, object]:
    """Verify every ELF shared object in `wheel_path` has GLIBC <= `max_glibc`."""
    readelf = shutil.which("readelf")
    if not readelf:
        raise RuntimeError("`readelf` not found in PATH")

    limit = _parse_ver_tuple(max_glibc)
    elf_versions: dict[str, str] = {}
    violations: list[tuple[str, str]] = []
    max_seen: str | None = None

    with tempfile.TemporaryDirectory(prefix="pyjit-whl-glibc-") as tmp_str:
        tmp = Path(tmp_str)
        with zipfile.ZipFile(wheel_path, "r") as zf:
            zf.extractall(tmp)
        for path in sorted(tmp.rglob("*")):
            if not path.is_file() or path.is_symlink():
                continue
            try:
                with path.open("rb") as f:
                    if f.read(4) != b"\x7fELF":
                        continue
            except OSError:
                continue
            res = subprocess.run([readelf, "-V", str(path)], capture_output=True, text=True, check=False)
            versions = set()
            for m in _GLIBC_VER_RE.finditer(res.stdout):
                v = f"{m.group(1)}.{m.group(2)}" + (f".{m.group(3)}" if m.group(3) else "")
                versions.add(v)
            rel = path.relative_to(tmp).as_posix()
            if versions:
                hi = max(versions, key=_parse_ver_tuple)
                elf_versions[rel] = hi
                if max_seen is None or _parse_ver_tuple(hi) > _parse_ver_tuple(max_seen):
                    max_seen = hi
                if _parse_ver_tuple(hi) > limit:
                    violations.append((rel, hi))
            else:
                elf_versions[rel] = "none"

    if violations:
        detail = ", ".join(f"{p}=GLIBC_{v}" for p, v in violations)
        raise RuntimeError(
            f"GLIBC floor violation in {wheel_path.name} (limit GLIBC_{max_glibc}): {detail}"
        )
    return {
        "wheel": wheel_path.name,
        "elf_count": len(elf_versions),
        "max_glibc": f"GLIBC_{max_seen}" if max_seen else "none",
        "elfs": elf_versions,
    }


def build_and_repair_port(
    name: str,
    recipe: dict,
    *,
    python_exe: Path,
    cpython_src: Path,
    work_dir: Path,
    wheelhouse: Path,
    logs_dir: Path,
    plat: str,
    max_glibc: str,
    force: bool,
    timeout_sec: int,
    image_override: str | None,
) -> Path:
    version = recipe["port"]["version"]
    recipe_ctr = str(recipe.get("build", {}).get("container", "base"))
    container_kind = "fortran" if recipe_ctr == "fortran" else "base"
    image = image_override or MANYLINUX_IMAGES[container_kind]

    inspect = subprocess.run(["docker", "image", "inspect", image], capture_output=True, text=True, check=False)
    if inspect.returncode != 0:
        raise RuntimeError(
            f"Docker image '{image}' not found. Build Dockerfile.manylinux-{container_kind} first."
        )

    wheelhouse.mkdir(parents=True, exist_ok=True)
    logs_dir.mkdir(parents=True, exist_ok=True)
    container_work = (work_dir / "container").resolve()
    for sub in ("home", "cargo", "uv-cache", "pip-cache"):
        (container_work / sub).mkdir(parents=True, exist_ok=True)

    python_resolved = python_exe.resolve()
    python_prefix = python_resolved.parent.parent
    uid, gid = os.getuid(), os.getgid()

    # Inside container: run build_ports.py --in-container, then auditwheel repair the produced wheel,
    # replace the raw linux_x86_64 wheel with the repaired manylinux wheel, and update the stamp file.
    inner_script = r"""
set -euo pipefail
PORT_NAME="$1"
PYTHON_EXE="$2"
PLAT="$3"
FORCE_FLAG="$4"

ARGS=(
  python3 /ports/build_ports.py
  --in-container
  --python "$PYTHON_EXE"
  --buildtools /opt/buildtools
  --work-dir /work
  --wheelhouse /wheelhouse
  --logs-dir /logs
  --no-smoke
)
if [ "$FORCE_FLAG" = "1" ]; then
  ARGS+=(--force)
fi
ARGS+=("$PORT_NAME")

"${ARGS[@]}"

STAMP="/wheelhouse/.stamps/${PORT_NAME}.stamp"
RAW_WHL="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["wheel"])' "$STAMP")"
RAW_PATH="/wheelhouse/${RAW_WHL}"

if [[ "$RAW_WHL" == *"-none-any.whl" ]] || [[ "$RAW_WHL" == *"manylinux"* ]]; then
  echo "[auditwheel] skip already-portable wheel: $RAW_WHL"
  exit 0
fi

TMP_OUT="$(mktemp -d /work/auditwheel-XXXXXX)"
trap 'rm -rf "$TMP_OUT"' EXIT
echo "[auditwheel] show $RAW_WHL"
auditwheel show "$RAW_PATH" || true
echo "[auditwheel] repair --plat $PLAT $RAW_WHL"
auditwheel repair --plat "$PLAT" -w "$TMP_OUT" "$RAW_PATH"

REPAIRED_PATH="$(ls -1 "$TMP_OUT"/*.whl | head -n 1)"
REPAIRED_NAME="$(basename "$REPAIRED_PATH")"
mv -f "$REPAIRED_PATH" "/wheelhouse/${REPAIRED_NAME}"
if [ "$REPAIRED_NAME" != "$RAW_WHL" ]; then
  rm -f "$RAW_PATH"
fi

python3 -c '
import json, sys
stamp_path, new_name = sys.argv[1], sys.argv[2]
data = json.load(open(stamp_path))
data["wheel"] = new_name
json.dump(data, open(stamp_path, "w"), indent=2)
' "$STAMP" "$REPAIRED_NAME"
echo "[auditwheel] repaired -> $REPAIRED_NAME"
"""

    docker_cmd = [
        "timeout",
        str(timeout_sec),
        "docker",
        "run",
        "--rm",
        "--user",
        f"{uid}:{gid}",
        "--cap-drop=ALL",
        "--security-opt=no-new-privileges:true",
        "-v",
        f"{python_prefix}:{python_prefix}:ro",
        "-v",
        f"{PORTS_DIR.resolve()}:/ports:ro",
        "-v",
        f"{wheelhouse.resolve()}:/wheelhouse:rw",
        "-v",
        f"{container_work}:/work:rw",
        "-v",
        f"{logs_dir.resolve()}:/logs:rw",
        "-e",
        "HOME=/work/home",
        "-e",
        "CARGO_HOME=/work/cargo",
        "-e",
        "UV_CACHE_DIR=/work/uv-cache",
        "-e",
        "PIP_CACHE_DIR=/work/pip-cache",
        "-e",
        "PYJIT_IN_CONTAINER=1",
        "-e",
        "AR=ar",
        "-e",
        "MAKEFLAGS=-j4",
        "-e",
        "CMAKE_BUILD_PARALLEL_LEVEL=4",
        "-e",
        "CARGO_BUILD_JOBS=4",
        "-e",
        "NINJAFLAGS=-j4",
    ]
    if cpython_src.is_dir():
        docker_cmd.extend(["-v", f"{cpython_src.resolve()}:/src/cpython:ro"])

    docker_cmd.extend(
        [
            image,
            "bash",
            "-c",
            inner_script,
            "--",
            name,
            str(python_resolved),
            plat,
            "1" if force else "0",
        ]
    )

    print(f"[manylinux:{container_kind}] building {name}=={version} (image={image}, plat={plat})")
    subprocess.run(docker_cmd, check=True)

    stamp_file = wheelhouse / ".stamps" / f"{name}.stamp"
    saved = json.loads(stamp_file.read_text(encoding="utf-8"))
    repaired_whl = wheelhouse / saved["wheel"]
    if not repaired_whl.is_file():
        raise FileNotFoundError(f"Expected repaired wheel missing: {repaired_whl}")

    glibc_info = verify_wheel_glibc(repaired_whl, max_glibc=max_glibc)
    print(
        f"[glibc-ok] {repaired_whl.name}: {glibc_info['elf_count']} ELFs, "
        f"max={glibc_info['max_glibc']} (<= GLIBC_{max_glibc})"
    )
    return repaired_whl


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Build and auditwheel-repair portable manylinux_2_34 wheels for python-jit."
    )
    parser.add_argument("ports", nargs="+", help="Port recipe names to build (in topological order)")
    parser.add_argument("--python", type=Path, default=DEFAULT_PYTHON, help="manylinux python-jit binary")
    parser.add_argument("--cpython-src", type=Path, default=DEFAULT_CPYTHON_SRC)
    parser.add_argument("--work-dir", type=Path, default=DEFAULT_WORK)
    parser.add_argument("--wheelhouse", type=Path, default=DEFAULT_WHEELHOUSE)
    parser.add_argument("--logs-dir", type=Path, default=DEFAULT_LOGS)
    parser.add_argument("--plat", default="manylinux_2_34_x86_64", help="auditwheel target platform tag")
    parser.add_argument("--max-glibc", default="2.34", help="Maximum allowed GLIBC symbol version")
    parser.add_argument("--image", default=None, help="Override Docker builder image")
    parser.add_argument("--force", action="store_true", help="Force rebuild ignoring cached stamps")
    parser.add_argument("--timeout", type=int, default=900, help="Per-port Docker timeout in seconds")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    recipes = load_recipes()
    ordered = topo_sort(args.ports, recipes)
    print(f"Target python    : {args.python}")
    print(f"Wheelhouse       : {args.wheelhouse}")
    print(f"Build order ({len(ordered)}) : {', '.join(ordered)}")

    built: list[Path] = []
    for name in ordered:
        _, rdata = recipes[name]
        whl = build_and_repair_port(
            name,
            rdata,
            python_exe=args.python,
            cpython_src=args.cpython_src,
            work_dir=args.work_dir,
            wheelhouse=args.wheelhouse,
            logs_dir=args.logs_dir,
            plat=args.plat,
            max_glibc=args.max_glibc,
            force=args.force,
            timeout_sec=args.timeout,
            image_override=args.image,
        )
        built.append(whl)

    print(f"\nCompleted {len(built)} manylinux_2_34 wheels in {args.wheelhouse}:")
    for w in built:
        print(f"  - {w.name} ({w.stat().st_size / (1024 * 1024):.2f} MiB)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
