# `python-jit` Public Release & `manylinux_2_34` Distribution Pipeline

Self-contained release tooling for building a portable `manylinux_2_34` (AlmaLinux 9, `GLIBC <= 2.34`, OpenSSL 3) `python-jit` standalone interpreter, repairing portable `manylinux_2_34_x86_64` wheels with `auditwheel`, hosting artifacts on **GitHub Releases**, publishing a static PEP 503/691 index on **GitHub Pages** (optionally fronted by the Cloudflare Worker filtering mirror), and running scripts via `uvx python-jit`.

## Layout

- `pyjit-cli/` — Pure-Python zero-dependency **`python-jit`** CLI launcher (`uvx python-jit run --with numpy --with scipy script.py`, `uvx python-jit python ...`, `uvx python-jit doctor`), defaulting to GitHub Releases (`https://github.com/rjpower/cpython/releases/download/...`, overridable via `PYTHON_JIT_*` env vars).
- `package_standalone.py` — Audits a `python-jit` install prefix (`ldd` + `readelf -V`), enforces `--max-glibc 2.34` (exits non-zero if any ELF links `GLIBC_2.35+`), bundles non-glibc shared libraries with `patchelf` (`$ORIGIN/../lib`), packages `python-jit-3.16-x86_64-manylinux_2_34.tar.zst`, and emits `python-downloads.json` pointing at GitHub Releases.
- `build_manylinux_wheel.py` — Wrapper around `pyjit/ports/build_ports.py --in-container` that builds wheels inside `pyjit-manylinux-base:latest` / `pyjit-manylinux-fortran:latest`, runs `auditwheel repair --plat manylinux_2_34_x86_64`, and verifies `GLIBC <= 2.34` on every `.so`.
- `gen_static_index.py` — Scans a wheelhouse and emits a GitHub Pages (`docs/` / `site/`) static PEP 503 + PEP 691 index, landing `index.html`, `.nojekyll`, `manifest.json`, and `release_assets.txt` for `gh release create`.
- `worker/` — Optional Cloudflare Worker (`worker.js` + `wrangler.toml`) that serves the static GitHub Pages (or R2) index, redirects `/packages/*.whl` to GitHub Releases, and strictly filters upstream PyPI (`*-none-any.whl` + `tier0.toml` allowlist only; strips `cp3*`/`abi3`/sdists).
- `../ports/docker/Dockerfile.manylinux-{cpython,base,fortran}` — AlmaLinux 9 (`quay.io/pypa/manylinux_2_34_x86_64`) Dockerfiles for building the standalone interpreter and portable wheels (including `geos-devel` for `shapely` and `libpq-devel` for `psycopg-c`).

---

## 1. Build `manylinux_2_34` Docker Images

```bash
DOCKER_DIR=pyjit/ports/docker
docker build -t pyjit-manylinux-cpython:latest -f $DOCKER_DIR/Dockerfile.manylinux-cpython $DOCKER_DIR
docker build -t pyjit-manylinux-base:latest    -f $DOCKER_DIR/Dockerfile.manylinux-base    $DOCKER_DIR
docker build -t pyjit-manylinux-fortran:latest -f $DOCKER_DIR/Dockerfile.manylinux-fortran $DOCKER_DIR
```

---

## 2. Build & Package the Portable Standalone `python-jit` Interpreter

Build inside `pyjit-manylinux-cpython:latest` (Clang + LLD + PGO + LTO + mimalloc + mpdecimal + OpenSSL 3 against glibc 2.34):

```bash
# Fast release build (Clang -O3 + ThinLTO + mimalloc + shapes, ~3-5 min at -j4).
# For the final public release tag, add:
#   --enable-optimizations --with-lto=full
#   (and --enable-bolt with LLVM BOLT_INSTRUMENT_FLAGS/BOLT_APPLY_FLAGS when llvm-bolt is installed).
docker run --rm --user "$(id -u):$(id -g)" \
  -v /home/power/code/cpython/.worktrees/python-boil-the-ocean/build:/build:rw \
  pyjit-manylinux-cpython:latest bash -c '
    mkdir -p /build/tj95-manylinux /build/tj95-manylinux-prefix
    cd /build/tj95-manylinux
    /build/worktrees/tj95/configure \
      --prefix=/build/tj95-manylinux-prefix \
      CC=clang CXX=clang++ LDFLAGS="-fuse-ld=lld" \
      --with-lto=thin --with-mimalloc --with-shapes
    make -j4 && make install
  '
```

Package & enforce `GLIBC <= 2.34` inside the AlmaLinux 9 container (so bundled non-glibc shared libraries like `libssl.so.3`, `libcrypto.so.3`, `libmpdec.so.3`, `libbz2.so.1`, `libzstd.so.1`, `libffi.so.8`, `libreadline.so.8`, `libsqlite3.so.0` are also `GLIBC <= 2.34`):

```bash
docker run --rm --user "$(id -u):$(id -g)" \
  -v /home/power/code/cpython/.worktrees/python-boil-the-ocean/build:/build:rw \
  -v "$PWD/pyjit/release:/release:ro" \
  pyjit-manylinux-cpython:latest \
  python3 /release/package_standalone.py \
    --prefix /build/tj95-manylinux-prefix \
    --output-dir /build/release-dist \
    --github-release rjpower/cpython@python-jit-v0.1.0 \
    --bundle-libs \
    --max-glibc 2.34
```

---

## 3. Build & `auditwheel repair` Portable `manylinux_2_34` Wheels

```bash
./pyjit/release/build_manylinux_wheel.py numpy orjson markupsafe pyyaml ujson shapely psycopg-c
```

---

## 4. Publish to GitHub Releases + GitHub Pages (and Optional Cloudflare Worker)

```bash
# Generate static PEP 503 + PEP 691 site/ + release_assets.txt pointing at GitHub Releases
./pyjit/release/gen_static_index.py \
  --wheelhouse /home/power/code/cpython/.worktrees/python-boil-the-ocean/build/ports-wheelhouse-manylinux \
  --github-release rjpower/cpython@python-jit-v0.1.0 \
  --extra-asset /home/power/code/cpython/.worktrees/python-boil-the-ocean/build/release-dist/python-jit-3.16-x86_64-manylinux_2_34.tar.zst \
  --extra-asset /home/power/code/cpython/.worktrees/python-boil-the-ocean/build/release-dist/python-downloads.json \
  --output-dir /tmp/python-jit-site

# Upload release assets via GitHub CLI
gh release create python-jit-v0.1.0 $(cat /tmp/python-jit-site/release_assets.txt) \
  --repo rjpower/cpython --title "python-jit v0.1.0 (manylinux_2_34)"

# Optional: deploy Cloudflare Worker filtering mirror (proxies pure-Python PyPI wheels + GH Pages/Releases)
cd pyjit/release/worker && wrangler deploy
```

---

## 5. End-User Quickstart (`uvx python-jit` & `uv`)

```bash
uvx python-jit doctor
uvx python-jit run --with numpy --with scipy script.py
uvx python-jit python -c "import sys; print(sys.version, sys._jit.is_enabled())"

# Native uv with python-downloads.json from GitHub Releases:
uv python install 3.16 \
  --python-downloads-json-url https://github.com/rjpower/cpython/releases/download/python-jit-v0.1.0/python-downloads.json \
  --install-dir ~/.local/share/python-jit
```

---

## 6. Pre-Tag ABI Flip Checklist (`SOABI=pyjit-316-*` + `.abi3.so` Disabled)

Before cutting the final public release tag on `tj95` (kept untouched during Iter 27 so existing `boilvalrc3-316` benchmark containers stay intact), apply this minimal 2-part ABI check/patch:

1. **Rename `SOABI` / `ALT_SOABI` from `boilvalrc3-` to `pyjit-`** in `configure.ac` (lines 7063 & 7071) and regenerate `configure` (lines 29183 & 29192): `SOABI='pyjit-'...` and `ALT_SOABI='pyjit-'...` (yields `.pyjit-316-x86_64-linux-gnu.so`).
2. **Update the two SOABI test assertions** in `Lib/test/test_rc_runtime.py:60-63` and `Lib/test/test_importlib/extension/test_finder.py:72` from `boilvalrc3-` to `pyjit-`.
3. **Confirm `.abi3.so` stays disabled** in `Python/dynload_shlib.c:39-49` (`_PyImport_DynLoadFiletab[]` already permits ONLY `"." SOABI ".so"` and `"." ALT_SOABI ".so"`, excluding `.abi3.so` and bare `.so` so stock CPython wheels can never load into `python-jit`).
4. Rebuild `tj95-manylinux-prefix`, repackage with `package_standalone.py --bundle-libs --max-glibc 2.34`, and rebuild the wheelhouse via `build_manylinux_wheel.py --force`.
