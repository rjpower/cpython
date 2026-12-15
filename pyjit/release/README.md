# PyJIT Public Release & Mirror Scaffolding

Self-contained release tooling for packaging PyJIT, generating a static PEP 503/691 wheel repository, deploying the Cloudflare Worker + R2 filtering PyPI mirror, and running scripts via `uvx pyjit-run` or `uv`.

## Layout

- `gen_static_index.py` — Scans `ports-wheelhouse/` and emits PEP 503 HTML, PEP 691 JSON (`application/vnd.pypi.simple.v1+json`), `packages/<wheel>`, and `manifest.json` (including `pyjit/ports/tier0.toml` allowlist).
- `worker/` — Cloudflare Worker (`worker.js` + `wrangler.toml`) serving R2-hosted wheels and strictly filtering upstream PyPI (`*-none-any.whl` + allowlisted `tier0.toml` `py3-none-manylinux*x86_64*` wheels only; strips all `cp3*`/`abi3`/sdists).
- `pyjit-cli/` — Pure-Python zero-dependency `pyjit-run` CLI launcher (`uvx pyjit-run ...`).
- `package_standalone.py` — Audits a PyJIT install prefix (`ldd` + `readelf -V` glibc floor), builds a relocatable `.tar.zst` / `.tar.gz`, and emits a `uv`-compatible `python-downloads.json`.

---

## 1. Local Testing with `serve_pypi.py`

Start the local filtering PEP 503 server and test `uv` or `pyjit-run` against it:

```bash
python3 pyjit/ports/serve_pypi.py --port 8765

PYJIT_PYTHON=/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix/bin/python3.16 \
PYJIT_INDEX_URL=http://127.0.0.1:8765/simple/ \
PYTHONPATH=pyjit/release/pyjit-cli/src \
  python3 -m pyjit_run.cli doctor
```

---

## 2. Generate the Static PEP 503 / PEP 691 Index

```bash
# Build full static tree (for R2 upload; use /packages/ or https://pypi.pyjit.dev/packages/)
./pyjit/release/gen_static_index.py \
  --wheel-base-url https://pypi.pyjit.dev/packages/ \
  --output-dir /tmp/pyjit-repo

# Metadata-only dry run or skip copying wheels
./pyjit/release/gen_static_index.py --output-dir /tmp/pyjit-repo --no-copy-wheels
```

---

## 3. Deploy Cloudflare Worker + R2

1. Create the R2 bucket and upload the generated tree (`simple/`, `packages/`, `manifest.json`):
   ```bash
   wrangler r2 bucket create pyjit-pypi
   # Upload files under /tmp/pyjit-repo preserving paths (simple/..., packages/..., manifest.json)
   ```
2. Configure custom route in `pyjit/release/worker/wrangler.toml` (e.g. `pypi.pyjit.dev/*`) and deploy:
   ```bash
   cd pyjit/release/worker
   wrangler deploy
   ```

---

## 4. Package Standalone Runtime Tarball

```bash
# Audit glibc floor & shared library dependencies + preview python-downloads.json
./pyjit/release/package_standalone.py --dry-run

# Build relocatable .tar.zst + python-downloads.json (add --bundle-libs when patchelf is installed)
./pyjit/release/package_standalone.py \
  --base-url https://releases.pyjit.dev \
  --output-dir /tmp/pyjit-dist
```

---

## 5. End-User Quickstart (`uvx` & `uv`)

### Option A — `uvx pyjit-run`
```bash
uvx pyjit-run doctor
uvx pyjit-run run --with numpy --with scipy my_script.py
uvx pyjit-run -c "import sys; print(sys.version, sys._jit.is_enabled())"
```

### Option B — Native `uv` with `python-downloads.json`
```bash
uv python install 3.16 \
  --python-downloads-json-url https://pyjit.dev/python-downloads.json \
  --install-dir ~/.local/share/pyjit

uv run --python ~/.local/share/pyjit/cpython-3.16*/bin/python3 \
  --default-index https://pypi.pyjit.dev/simple/ \
  --only-binary :all: \
  --with numpy --with polars my_script.py
```
