# `python-jit` Public Release & Cloudflare R2 + Workers Pipeline

Self-contained distribution pipeline for building an optimized portable `manylinux_2_34` (AlmaLinux 9, `GLIBC <= 2.34`, OpenSSL 3) `python-jit` standalone interpreter, repairing portable `manylinux_2_34_x86_64` wheels with `auditwheel`, hosting **both wheels and runtime tarballs from a single Cloudflare R2 bucket fronted by a Cloudflare Worker** (zero egress, native PEP 691 JSON + PEP 503 HTML + filtered pure-Python PyPI fallback), and running scripts via `uvx python-jit`.

> **Optional GitHub Releases mode**: `--github-release owner/repo@tag` remains supported in `package_standalone.py` and `gen_static_index.py` as an optional fallback.

## Architecture (Single-Origin Cloudflare R2 + Workers)

Default origin: **`https://pypi.python-jit.dev`** (configurable custom domain or `*.workers.dev`).

| Route | Bucket Key | Behavior |
|---|---|---|
| `/simple/` & `/simple/<pkg>/` | `simple/.../index.{json,html}` | Serves PEP 691 JSON (`Accept: application/vnd.pypi.simple.v1+json`) or PEP 503 HTML from R2 first; falls back to upstream PyPI strictly filtered to `*-none-any.whl` + `tier0.toml` for non-hosted packages (strips `cp3*`, `abi3`, sdists) |
| `/packages/<wheel>.whl` | `packages/<wheel>.whl` | Direct R2 binary streaming with `Range`, `HEAD`, `ETag`, `Cache-Control: public, max-age=31536000, immutable` |
| `/releases/<tarball>` | `releases/<tarball>` | Direct R2 binary streaming for `python-jit-3.16-x86_64-manylinux_2_34.tar.zst` (`Range`, `HEAD`, `ETag`, immutable caching) |
| `/python-downloads.json` | `python-downloads.json` | `uv python install --python-downloads-json-url` manifest |
| `/manifest.json` | `manifest.json` | Wheelhouse inventory, release hashes, and `tier0.toml` allowlist |

## Layout

- `pyjit-cli/` — Pure-Python zero-dependency **`python-jit`** CLI launcher (`uvx python-jit run --with numpy --with scipy --with torch script.py`, `uvx python-jit doctor`), defaulting to `https://pypi.python-jit.dev/simple/` and `https://pypi.python-jit.dev/releases/python-jit-3.16-x86_64-manylinux_2_34.tar.zst` (overridable via `PYTHON_JIT_INDEX_URL`, `PYTHON_JIT_RELEASE_URL`, `PYTHON_JIT_PYTHON`).
- `worker/` — Cloudflare Worker (`worker.js` + `wrangler.toml`) bound to R2 (`PYJIT_BUCKET` -> `python-jit-pypi`) serving the full index, wheels, standalone tarballs, and filtered PyPI fallback.
- `stage_r2.py` — One-shot stdlib staging & validation script that runs `gen_static_index.py`, hardlinks/copies `ports-wheelhouse-manylinux/*.whl`, `python-jit-*.tar.zst`, `python-downloads.json`, and `manifest.json` into `release-dist/r2-staging/`, verifies every SHA-256 and `GLIBC <= 2.34` floor across all staged wheels, and prints exact `rclone sync` & `wrangler deploy` commands.
- `package_standalone.py` — Audits a `python-jit` prefix (`ldd` + `readelf -V`), enforces `--max-glibc 2.34`, bundles non-glibc shared libraries with `patchelf` (`$ORIGIN/../lib`), creates `python-jit-3.16-x86_64-manylinux_2_34.tar.zst`, and emits `python-downloads.json`.
- `build_manylinux_wheel.py` — Wraps `pyjit/ports/build_ports.py --in-container` inside `pyjit-manylinux-{base,fortran}:latest`, runs `auditwheel repair --plat manylinux_2_34_x86_64`, verifies `GLIBC <= 2.34` on every `.so`, and optionally runs `PYTHON_JIT=on PYTHON_TRACE=on` smoke tests (`--smoke`).
- `gen_static_index.py` — Emits static PEP 503 + PEP 691 index files, `manifest.json`, and optional `--github-release` asset lists.
- `../ports/docker/Dockerfile.manylinux-{cpython,base,fortran}` — AlmaLinux 9 (`quay.io/pypa/manylinux_2_34_x86_64`) builder Dockerfiles.

---

## End-User Quickstart

```bash
uvx python-jit doctor
uvx python-jit run --with numpy --with scipy --with torch script.py
uvx python-jit python -c "import sys; print(sys.version, sys._jit.is_enabled())"

# Native uv installation from Cloudflare R2:
uv python install 3.16 \
  --python-downloads-json-url https://pypi.python-jit.dev/python-downloads.json \
  --install-dir ~/.local/share/python-jit
```

Override defaults for staging or local mirrors:

```bash
export PYTHON_JIT_INDEX_URL="https://pypi.python-jit.dev/simple/"
export PYTHON_JIT_RELEASE_URL="https://pypi.python-jit.dev/releases/python-jit-3.16-x86_64-manylinux_2_34.tar.zst"
```

---

## Operator Guide (Build -> Stage -> Deploy to Cloudflare R2 + Workers)

### 1. Build `manylinux_2_34` Docker Images

```bash
DOCKER_DIR=pyjit/ports/docker
docker build -t pyjit-manylinux-cpython:latest -f $DOCKER_DIR/Dockerfile.manylinux-cpython $DOCKER_DIR
docker build -t pyjit-manylinux-base:latest    -f $DOCKER_DIR/Dockerfile.manylinux-base    $DOCKER_DIR
docker build -t pyjit-manylinux-fortran:latest -f $DOCKER_DIR/Dockerfile.manylinux-fortran $DOCKER_DIR
```

### 2. Build & Package Optimized `manylinux_2_34` Standalone Interpreter

Build inside `pyjit-manylinux-cpython:latest` with **Clang 22 Full-LTO + PGO + mimalloc + shapes** (note: `llvm-bolt` is not packaged in AlmaLinux 9/EPEL 9 repos; to add BOLT post-link layout on top, install an LLVM 21/22 BOLT toolchain into `Dockerfile.manylinux-cpython` and pass `--enable-bolt` with `BOLT_INSTRUMENT_FLAGS`/`BOLT_APPLY_FLAGS`):

```bash
BUILD_ROOT=/home/power/code/cpython/.worktrees/python-boil-the-ocean/build
docker run --rm --user "$(id -u):$(id -g)" \
  -v "${BUILD_ROOT}/worktrees/tj95:/src/tj95:ro" \
  -v "${BUILD_ROOT}:${BUILD_ROOT}:rw" \
  -v "$PWD/pyjit/ports/docker:/docker:ro" \
  pyjit-manylinux-cpython:latest bash -c '
    set -euo pipefail
    BUILD_DIR="'"${BUILD_ROOT}"'/tj95-manylinux-pgo"
    PREFIX="'"${BUILD_ROOT}"'/tj95-manylinux-prefix"
    mkdir -p "$BUILD_DIR" && cd "$BUILD_DIR"
    /src/tj95/configure \
      --prefix="$PREFIX" \
      CC=clang CXX=clang++ LDFLAGS="-fuse-ld=lld" \
      --enable-optimizations --with-lto=full --with-mimalloc --with-shapes
    make -j4 PROFILE_TASK="/docker/pgo_capi_train.py"
    make -j4 install
  '

# Package & enforce GLIBC <= 2.34 across all ELFs + bundled AlmaLinux 9 shared libs:
docker run --rm --user "$(id -u):$(id -g)" \
  -v "${BUILD_ROOT}:${BUILD_ROOT}:rw" \
  -v "$PWD/pyjit/release:/release:ro" \
  pyjit-manylinux-cpython:latest \
  python3 /release/package_standalone.py \
    --prefix "${BUILD_ROOT}/tj95-manylinux-prefix" \
    --output-dir "${BUILD_ROOT}/release-dist" \
    --bundle-libs \
    --max-glibc 2.34
```

### 3. Build & Repair Portable `manylinux_2_34` Wheels

```bash
./pyjit/release/build_manylinux_wheel.py --jobs 4 --smoke \
  cffi cython cryptography pydantic-core lxml psycopg-c numpy scipy pandas scikit-learn
```

> **Persistent cross-build caches**:
> - **C/C++ (`ccache`)**: Enabled by default via `--ccache-dir` (default `build/ports-ccache`, mounted at `/ccache`, 20 GiB compressed) using `/opt/ccache-bin` + `CMAKE_{C,CXX}_COMPILER_LAUNCHER=ccache` + `USE_CCACHE=1` (PyTorch); pass `--no-ccache` to opt out.
> - **Rust (`CARGO_HOME` / `CARGO_TARGET_DIR`)**: Persisted under `<work-dir>/container/{cargo,cargo-target,target}` across rebuilds so compiled crates are reused even on `--force`.
> - **Sdists & package caches (`src/`, `uv-cache/`, `pip-cache/`)**: Persisted under `<work-dir>/container/` (or shared across concurrent workers via `--shared-cache-dir`).
> - **Incremental CMake/Ninja (`torch`)**: `torch/build.sh` persists `<work-dir>/container/cmake-build-torch-<ver>` and fast-path packages when `libtorch_cpu.so` + `libtorch_python.so` already exist.

### 4. Stage & Validate R2 Bucket Tree

```bash
./pyjit/release/stage_r2.py \
  --wheelhouse /home/power/code/cpython/.worktrees/python-boil-the-ocean/build/ports-wheelhouse-manylinux \
  --release-dist /home/power/code/cpython/.worktrees/python-boil-the-ocean/build/release-dist \
  --output-dir /home/power/code/cpython/.worktrees/python-boil-the-ocean/build/release-dist/r2-staging
```

### 5. Deploy to Cloudflare R2 + Workers

```bash
# One-time bucket setup:
npx wrangler r2 bucket create python-jit-pypi

# Sync staged bucket to R2 (configure `r2` remote in ~/.config/rclone/rclone.conf):
rclone sync --copy-links --transfers 8 --checkers 16 --fast-list \
  /home/power/code/cpython/.worktrees/python-boil-the-ocean/build/release-dist/r2-staging \
  r2:python-jit-pypi

# Deploy Cloudflare Worker fronting R2:
(cd pyjit/release/worker && npx wrangler deploy)
```

---

## Pre-Tag ABI Flip Checklist (`SOABI=pyjit-316-*` + `.abi3.so` Disabled)

Before cutting the final public release tag on `tj95` (kept untouched during Iter 28 so existing `boilvalrc3-316` benchmark containers stay intact), apply this 2-part ABI flip:

1. **Rename `SOABI` / `ALT_SOABI` from `boilvalrc3-` to `pyjit-`** in `configure.ac` (lines 7063 & 7071) and regenerate `configure` (lines 29183 & 29192) -> yields `.pyjit-316-x86_64-linux-gnu.so`.
2. **Update the two SOABI test assertions** in `Lib/test/test_rc_runtime.py:60-63` and `Lib/test/test_importlib/extension/test_finder.py:72` from `boilvalrc3-` to `pyjit-`.
3. **Confirm `.abi3.so` stays disabled** in `Python/dynload_shlib.c:39-49` (`_PyImport_DynLoadFiletab[]` permits ONLY `"." SOABI ".so"` and `"." ALT_SOABI ".so"`).
4. Rebuild `tj95-manylinux-prefix`, repackage with `package_standalone.py --bundle-libs --max-glibc 2.34`, rebuild the wheelhouse via `build_manylinux_wheel.py --force`, re-run `stage_r2.py`, and sync to R2.
