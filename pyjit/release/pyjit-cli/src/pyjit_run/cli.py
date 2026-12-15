"""CLI entrypoint for `pyjit-run` (`uvx pyjit-run ...`)."""

from __future__ import annotations

import hashlib
import json
import os
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

from . import __version__

DEFAULT_VERSION = "3.16.0a1-linux-x86_64"
DEFAULT_INDEX_URL = "https://pypi.pyjit.dev/simple/"
DEFAULT_RELEASE_URL = (
    "https://releases.pyjit.dev/"
    "pyjit-3.16.0a1-x86_64-unknown-linux-gnu-install_only_stripped.tar.zst"
)


def get_cache_root() -> Path:
    env_cache = os.environ.get("PYJIT_CACHE_DIR")
    if env_cache:
        return Path(env_cache).expanduser()
    xdg = os.environ.get("XDG_CACHE_HOME")
    base = Path(xdg).expanduser() if xdg else Path.home() / ".cache"
    return base / "pyjit"


def find_python_binary(root: Path) -> Path | None:
    candidates = [
        root / "python" / "bin" / "python3.16",
        root / "python" / "bin" / "python3",
        root / "bin" / "python3.16",
        root / "bin" / "python3",
    ]
    for cand in candidates:
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    return None


def _extract_archive(archive: Path, dest_dir: Path) -> None:
    name = archive.name.lower()
    if name.endswith(".tar.zst") or name.endswith(".tzst"):
        tar_bin = shutil.which("tar")
        zstd_bin = shutil.which("zstd")
        if tar_bin and zstd_bin:
            subprocess.run(
                [tar_bin, "--use-compress-program=zstd", "-xf", str(archive), "-C", str(dest_dir)],
                check=True,
            )
            return
        raise RuntimeError("Extracting .tar.zst requires `tar` and `zstd` in PATH.")
    if name.endswith(".tar.gz") or name.endswith(".tgz") or name.endswith(".tar"):
        mode = "r:gz" if (name.endswith(".tar.gz") or name.endswith(".tgz")) else "r:"
        with tarfile.open(archive, mode) as tf:
            if sys.version_info >= (3, 12):
                tf.extractall(dest_dir, filter="data")
            else:
                tf.extractall(dest_dir)
        return
    raise RuntimeError(f"Unsupported runtime archive format: {archive.name}")


def _download_and_verify(url: str, expected_sha256: str | None, dest: Path) -> str:
    req = urllib.request.Request(url, headers={"User-Agent": f"pyjit-run/{__version__}"})
    h = hashlib.sha256()
    with urllib.request.urlopen(req, timeout=120) as resp, dest.open("wb") as out:
        while chunk := resp.read(1024 * 1024):
            h.update(chunk)
            out.write(chunk)
    actual = h.hexdigest()
    if expected_sha256 and actual.lower() != expected_sha256.strip().lower():
        dest.unlink(missing_ok=True)
        raise RuntimeError(
            f"SHA-256 mismatch for {url}: expected {expected_sha256}, got {actual}"
        )
    return actual


def ensure_pyjit_python(
    *,
    explicit_python: str | None = None,
    allow_download: bool = True,
) -> tuple[Path | None, str]:
    """Locate PyJIT executable via PYJIT_PYTHON, local cache, or release download."""
    override = explicit_python or os.environ.get("PYJIT_PYTHON")
    if override:
        p = Path(override).expanduser()
        if not p.is_file():
            raise FileNotFoundError(f"PYJIT_PYTHON does not exist: {p}")
        return p, "PYJIT_PYTHON"

    version = os.environ.get("PYJIT_VERSION", DEFAULT_VERSION)
    runtime_dir = get_cache_root() / "runtimes" / version
    cached = find_python_binary(runtime_dir)
    if cached is not None:
        return cached, f"cache ({runtime_dir})"

    if not allow_download:
        return None, f"not cached ({runtime_dir})"

    release_url = os.environ.get("PYJIT_RELEASE_URL", DEFAULT_RELEASE_URL)
    expected_sha = os.environ.get("PYJIT_RELEASE_SHA256")
    cache_tmp = get_cache_root() / "tmp"
    cache_tmp.mkdir(parents=True, exist_ok=True)
    runtime_dir.parent.mkdir(parents=True, exist_ok=True)

    filename = Path(urllib.parse.urlparse(release_url).path).name or "pyjit-runtime.tar.zst"
    print(f"[pyjit-run] Downloading PyJIT runtime from {release_url} ...", file=sys.stderr)
    with tempfile.TemporaryDirectory(dir=cache_tmp, prefix="dl-") as tmp_str:
        tmp_path = Path(tmp_str)
        archive_path = tmp_path / filename
        digest = _download_and_verify(release_url, expected_sha, archive_path)
        stage_dir = tmp_path / "extract"
        stage_dir.mkdir()
        _extract_archive(archive_path, stage_dir)
        if runtime_dir.exists():
            shutil.rmtree(runtime_dir)
        shutil.move(str(stage_dir), str(runtime_dir))
        print(f"[pyjit-run] Cached runtime ({digest[:12]}...) at {runtime_dir}", file=sys.stderr)

    found = find_python_binary(runtime_dir)
    if found is None:
        raise RuntimeError(f"Extracted {release_url}, but could not find bin/python3[.16] under {runtime_dir}")
    return found, f"downloaded ({runtime_dir})"


def _build_env(*, enable_jit: bool = True, for_uv: bool = False) -> dict[str, str]:
    env = os.environ.copy()
    if enable_jit:
        env.setdefault("PYTHON_JIT", "on")
    if for_uv:
        env.setdefault("UV_COMPILE_BYTECODE", "1")
    return env


def _require_uv() -> str:
    uv_bin = shutil.which("uv")
    if not uv_bin:
        raise RuntimeError("`uv` was not found in PATH. Install uv from https://docs.astral.sh/uv/")
    return uv_bin


def _exec_or_dry_run(cmd: list[str], env: dict[str, str], dry_run: bool) -> int:
    if dry_run:
        interesting = {
            k: env[k]
            for k in ("PYTHON_JIT", "PYTHON_TRACE", "UV_COMPILE_BYTECODE")
            if k in env
        }
        print(f"[dry-run] env: {json.dumps(interesting)}")
        print(f"[dry-run] cmd: {' '.join(shlex.quote(c) for c in cmd)}")
        return 0
    return subprocess.call(cmd, env=env)


def _strip_leading_dry_run(args: list[str]) -> tuple[bool, list[str]]:
    if args and args[0] == "--dry-run":
        return True, args[1:]
    return False, args


def cmd_run(
    args: list[str],
    *,
    python_bin: Path,
    index_url: str,
    enable_jit: bool,
    dry_run: bool,
) -> int:
    sub_dry, rest = _strip_leading_dry_run(args)
    dry = dry_run or sub_dry
    uv_bin = shutil.which("uv") or "uv" if dry else _require_uv()
    cmd = [
        uv_bin,
        "run",
        "--python",
        str(python_bin),
        "--default-index",
        index_url,
        "--only-binary",
        ":all:",
        *rest,
    ]
    return _exec_or_dry_run(cmd, _build_env(enable_jit=enable_jit, for_uv=True), dry)


def cmd_python(
    args: list[str],
    *,
    python_bin: Path,
    index_url: str,
    enable_jit: bool,
    dry_run: bool,
) -> int:
    sub_dry, rest = _strip_leading_dry_run(args)
    dry = dry_run or sub_dry
    if "--with" in rest:
        uv_bin = shutil.which("uv") or "uv" if dry else _require_uv()
        with_args: list[str] = []
        py_args: list[str] = []
        i = 0
        while i < len(rest):
            if rest[i] == "--with" and i + 1 < len(rest):
                with_args.extend(["--with", rest[i + 1]])
                i += 2
            elif rest[i].startswith("--with="):
                with_args.append(rest[i])
                i += 1
            else:
                py_args.extend(rest[i:])
                break
        cmd = [
            uv_bin,
            "run",
            "--no-project",
            "--python",
            str(python_bin),
            "--default-index",
            index_url,
            "--only-binary",
            ":all:",
            *with_args,
            "python",
            *py_args,
        ]
        return _exec_or_dry_run(cmd, _build_env(enable_jit=enable_jit, for_uv=True), dry)

    cmd = [str(python_bin), *rest]
    return _exec_or_dry_run(cmd, _build_env(enable_jit=enable_jit, for_uv=False), dry)


def cmd_shell(
    args: list[str],
    *,
    python_bin: Path,
    index_url: str,
    enable_jit: bool,
    dry_run: bool,
) -> int:
    return cmd_python(
        args,
        python_bin=python_bin,
        index_url=index_url,
        enable_jit=enable_jit,
        dry_run=dry_run,
    )


def cmd_venv(args: list[str], *, python_bin: Path, dry_run: bool) -> int:
    sub_dry, rest = _strip_leading_dry_run(args)
    dry = dry_run or sub_dry
    uv_bin = shutil.which("uv") or "uv" if dry else _require_uv()
    cmd = [uv_bin, "venv", "--python", str(python_bin), *rest]
    return _exec_or_dry_run(cmd, os.environ.copy(), dry)


def cmd_pip(
    args: list[str],
    *,
    python_bin: Path,
    index_url: str,
    dry_run: bool,
) -> int:
    sub_dry, rest = _strip_leading_dry_run(args)
    dry = dry_run or sub_dry
    uv_bin = shutil.which("uv") or "uv" if dry else _require_uv()
    if not rest:
        cmd = [uv_bin, "pip", "--help"]
        return _exec_or_dry_run(cmd, os.environ.copy(), dry)

    subcmd, tail = rest[0], rest[1:]
    extra = (
        ["--default-index", index_url, "--only-binary", ":all:"]
        if subcmd in {"install", "sync", "compile"}
        else []
    )
    cmd = [uv_bin, "pip", subcmd, "--python", str(python_bin), *extra, *tail]
    return _exec_or_dry_run(cmd, _build_env(enable_jit=False, for_uv=True), dry)


def _probe_python(python_bin: Path, env_overrides: dict[str, str] | None = None) -> dict[str, object]:
    probe_code = (
        "import json, sys, sysconfig; "
        "jit = getattr(sys, '_jit', None); "
        "print(json.dumps({"
        "'version': sys.version, "
        "'_git': list(getattr(sys, '_git', ())), "
        "'soabi': sysconfig.get_config_var('SOABI'), "
        "'ext_suffix': sysconfig.get_config_var('EXT_SUFFIX'), "
        "'implementation': sys.implementation.name, "
        "'jit_available': jit.is_available() if jit else False, "
        "'jit_enabled': jit.is_enabled() if jit else False, "
        "'jit_active': jit.is_active() if jit else False, "
        "'has_trace_hook': hasattr(sys, '_settraceallthreads')"
        "}))"
    )
    env = os.environ.copy()
    if env_overrides:
        env.update(env_overrides)
    out = subprocess.check_output([str(python_bin), "-c", probe_code], env=env, text=True)
    return json.loads(out.strip())


def _probe_mirror(index_url: str) -> str:
    req = urllib.request.Request(
        index_url,
        method="HEAD",
        headers={"User-Agent": f"pyjit-run/{__version__}"},
    )
    t0 = time.monotonic()
    try:
        with urllib.request.urlopen(req, timeout=3) as resp:
            ms = int((time.monotonic() - t0) * 1000)
            return f"reachable (HTTP {resp.status}, {ms} ms)"
    except urllib.error.HTTPError as exc:
        ms = int((time.monotonic() - t0) * 1000)
        return f"HTTP {exc.code} ({ms} ms)"
    except Exception as exc:
        return f"unreachable ({exc})"


def cmd_doctor(*, explicit_python: str | None, index_url: str) -> int:
    release_url = os.environ.get("PYJIT_RELEASE_URL", DEFAULT_RELEASE_URL)
    uv_bin = shutil.which("uv")
    uv_ver = "not found"
    if uv_bin:
        try:
            uv_ver = subprocess.check_output([uv_bin, "--version"], text=True).strip()
        except Exception as exc:
            uv_ver = f"error ({exc})"

    print(f"pyjit-run        : {__version__}")
    print(f"uv               : {uv_ver}")
    print(f"index_url        : {index_url}")
    print(f"mirror_status    : {_probe_mirror(index_url)}")
    print(f"release_url      : {release_url}")

    try:
        py_bin, source = ensure_pyjit_python(explicit_python=explicit_python, allow_download=False)
    except FileNotFoundError as exc:
        print(f"python           : ERROR ({exc})")
        return 1

    if py_bin is None:
        print(f"python           : {source} (run any command to download)")
        return 0

    print(f"python           : {py_bin} [{source}]")
    base_info = _probe_python(py_bin)
    jit_info = _probe_python(py_bin, {"PYTHON_JIT": "on", "PYTHON_TRACE": "on"})
    print(f"sys.version      : {base_info['version']}")
    print(f"sys._git         : {tuple(base_info['_git'])}")
    print(f"SOABI            : {base_info['soabi']}")
    print(f"EXT_SUFFIX       : {base_info['ext_suffix']}")
    print(
        f"JIT (default)    : available={base_info['jit_available']} "
        f"enabled={base_info['jit_enabled']} active={base_info['jit_active']}"
    )
    print(
        f"JIT (ON + TRACE) : available={jit_info['jit_available']} "
        f"enabled={jit_info['jit_enabled']} trace_api={jit_info['has_trace_hook']}"
    )
    return 0


def print_help() -> None:
    print(
        f"""usage: pyjit-run [--dry-run] [--python PATH] [--index-url URL] [--no-jit] <command> [args...]

Run Python scripts and uv environments with PyJIT.

commands:
  run [uv run args...]       Run a script/command via `uv run` against the PyJIT mirror
  shell [--with pkg ...]     Launch an interactive PyJIT Python REPL
  python [args...]           Run PyJIT Python directly (or via `uv run` if --with is passed)
  venv [uv venv args...]     Create a virtualenv backed by PyJIT
  pip <subcmd> [args...]     Run `uv pip` targeting PyJIT and the filtered mirror
  doctor                     Print PyJIT runtime, ABI, JIT/Trace, and mirror diagnostics

options:
  -h, --help                 Show this help message and exit
  --version                  Show pyjit-run version
  --dry-run                  Print delegated command without executing
  --python PATH              Explicit PyJIT python binary (overrides PYJIT_PYTHON)
  --index-url URL            Filtered PyJIT Simple index URL (default: {DEFAULT_INDEX_URL})
  --no-jit                   Do not set PYTHON_JIT=on by default"""
    )


def parse_top_level(argv: list[str]) -> tuple[dict[str, object], str | None, list[str]]:
    """Consume only leading pyjit-run flags so subcommand flags like -c/--with pass through intact."""
    opts: dict[str, object] = {
        "dry_run": False,
        "explicit_python": None,
        "index_url": os.environ.get("PYJIT_INDEX_URL", DEFAULT_INDEX_URL),
        "no_jit": False,
    }
    i = 0
    while i < len(argv):
        arg = argv[i]
        if arg in ("-h", "--help"):
            print_help()
            raise SystemExit(0)
        if arg == "--version":
            print(f"pyjit-run {__version__}")
            raise SystemExit(0)
        if arg == "--dry-run":
            opts["dry_run"] = True
            i += 1
        elif arg == "--no-jit":
            opts["no_jit"] = True
            i += 1
        elif arg == "--python":
            if i + 1 >= len(argv):
                raise SystemExit("pyjit-run: --python requires a path argument")
            opts["explicit_python"] = argv[i + 1]
            i += 2
        elif arg.startswith("--python="):
            opts["explicit_python"] = arg.split("=", 1)[1]
            i += 1
        elif arg == "--index-url":
            if i + 1 >= len(argv):
                raise SystemExit("pyjit-run: --index-url requires a URL argument")
            opts["index_url"] = argv[i + 1]
            i += 2
        elif arg.startswith("--index-url="):
            opts["index_url"] = arg.split("=", 1)[1]
            i += 1
        else:
            return opts, arg, argv[i + 1 :]
    return opts, None, []


def main(argv: list[str] | None = None) -> int:
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    opts, command, rest = parse_top_level(raw_argv)
    if not command:
        print_help()
        return 0

    explicit_python = opts["explicit_python"]  # type: ignore[assignment]
    index_url = str(opts["index_url"])
    dry_run = bool(opts["dry_run"])
    enable_jit = not bool(opts["no_jit"])

    if command == "doctor":
        return cmd_doctor(explicit_python=explicit_python, index_url=index_url)

    python_bin, _ = ensure_pyjit_python(explicit_python=explicit_python, allow_download=True)
    assert python_bin is not None

    if command == "run":
        return cmd_run(
            rest,
            python_bin=python_bin,
            index_url=index_url,
            enable_jit=enable_jit,
            dry_run=dry_run,
        )
    if command == "shell":
        return cmd_shell(
            rest,
            python_bin=python_bin,
            index_url=index_url,
            enable_jit=enable_jit,
            dry_run=dry_run,
        )
    if command == "python":
        return cmd_python(
            rest,
            python_bin=python_bin,
            index_url=index_url,
            enable_jit=enable_jit,
            dry_run=dry_run,
        )
    if command == "venv":
        return cmd_venv(rest, python_bin=python_bin, dry_run=dry_run)
    if command == "pip":
        return cmd_pip(
            rest,
            python_bin=python_bin,
            index_url=index_url,
            dry_run=dry_run,
        )

    # Convenience fallback: `pyjit-run -c "..."` or `pyjit-run script.py ...`
    return cmd_python(
        [command, *rest],
        python_bin=python_bin,
        index_url=index_url,
        enable_jit=enable_jit,
        dry_run=dry_run,
    )


if __name__ == "__main__":
    raise SystemExit(main())
