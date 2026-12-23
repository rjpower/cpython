# `python-jit` Public Rollout Runbook (Cloudflare R2 + Workers + PyPI CLI)

Copy-pasteable launch checklist for the live hardened **`manylinux_2_34`** (`GLIBC <= 2.34`) `python-jit` release built from Iter 48 golden **`ca6a4c1d964`** (`pyjit-golden-20261222-iter48-bolt`) and deployed to **`https://pyjit.rjp.io`**.

## Live Release Snapshot (Verified at `ca6a4c1d964`)

| Artifact | Value |
|---|---|
| Interpreter commit | `ca6a4c1d964` (`pyjit/tj95:ca6a4c1d96`, tag `pyjit-golden-20261222-iter48-bolt`, Clang 22.1.8 Full-LTO + dual-mode PGO + BOLT 22 + mimalloc + shapes via Iris; `check_bolt_layout.py --check-bolt` PASS, `0` core-hot in `.bolt.org.text`) |
| `SOABI` / `EXT_SUFFIX` | `boilvalrc3-316-x86_64-linux-gnu` / `.boilvalrc3-316-x86_64-linux-gnu.so` (`.abi3.so` disabled) |
| Standalone tarball | `releases/python-jit-3.16-x86_64-manylinux_2_34.tar.zst` (**24.08 MiB** / `25,251,658` bytes, **95/95 ELFs `<= GLIBC_2.34`**, 16 bundled libs) |
| Tarball SHA-256 | `473d98f9889a423c0edda4c17b9940b740c8906f064d37b41129c4ec4fd9892d` |
| Runtime manifest | `runtime-manifest.json` (`runtime_commit=ca6a4c1d96`, `python_bin_sha256=4b4b95c3f232...`, `headers_tree_sha256=4251018dc136...`, 340 headers) |
| `manylinux_2_34` wheelhouse | **71/71** `releasable: true` wheels across 70 packages bound to `ca6a4c1d96` (54 Iris `bwrap`-verified + 17 local warm-`ccache` builds incl. OpenBLAS-bundled `numpy`, plus both `coverage-7.3.2` & `coverage-7.18.0`, **434.47 MiB**, **610/610 ELFs `<= GLIBC_2.34`**, 100% SHA-256 verified across `manifest.json`, PEP 691 `index.json`, PEP 503 `index.html`) |
| Fail-closed ELF audit | **705/705 total ELFs** (95 tarball + 610 wheel) audited via shared fail-closed `pyjit/release/elf_audit.py` (`<= GLIBC_2.34`, zero header shadow shim) |
| Staged bucket root | `/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/release-dist/r2-staging` (**458.56 MiB** total) |
| Stock `ubuntu:22.04` E2E | Offline (`--network=none`, glibc 2.35, zero apt packages): standalone boot (17 core bundled-lib stdlib modules incl. `ssl`, `sqlite3`, `compression.zstd`) + hot JIT loop + `coverage-7.3.2` `CTracer` + **28 flagship wheels** unpacked & verified |
| Live origin / R2 bucket | **`https://pyjit.rjp.io`** (Workers Static Assets for Site v4.3 — **151** benchmarks vs matched Iris `main-bolt` `3a440b65695` `--with-tail-call-interp` + Clang 22.1.8 + BOLT 22, 151/151 static `/sources/<suite>/<name>.py` links, 150/150 canonical zero-error schema-v4 ASM profiles [`138 captured`, `12 no_compiled_units`] + Worker Cache API fronting R2 bucket `python-jit-pypi`, Worker version `86250d93-5a29-4292-b0dc-fe6be0fd4441`, `worker.test.mjs` `10/10 PASS`, headless Playwright live E2E `0` console/page/HTTP errors) |

### Hardening & Value-Aware Cython Highlights (Iter 30–39c)

- **Zero header shadow shim (`A04`)**: Removed `/tmp/pyjit-include-shim/internal/pycore_frame.h` and compiler wrappers from `build_manylinux_wheel.py`; all 70 wheels compile cleanly against unmodified `f87f6f30a54` headers with `/opt/ccache-bin` masquerade symlinks.
- **Single-source fail-closed ELF audit (`A02`)**: Consolidated all `readelf -h -V` and `ldd` checks into `pyjit/release/elf_audit.py` (imported by `package_standalone.py`, `build_manylinux_wheel.py`, and `stage_r2.py`); unreadable/corrupted/truncated ELFs and timeouts fail loudly.
- **Verified runtime-to-wheel provenance (`A02` / Tier-1 #5)**: `package_standalone.py` emits `runtime-manifest.json`; `build_manylinux_wheel.py` records ordered stage proofs (`built -> repaired -> abi_verified -> elf_verified -> smoke_verified -> releasable`) in `.stamps/<port>.stamp.json`; `stage_r2.py` refuses any unstamped, non-releasable, or wrong-runtime wheel.
- **Value-aware Cython 3.3.2 (`Perf Rank 3`)**: Updated `pyjit/ports/patches/cython/0001-cython-pyjit-compat.patch` to emit zero-PLT inline `PyList_GET_DOUBLE` / `PyTuple_GET_DOUBLE` / `PyList_GET_INT64` / `PyTuple_GET_INT64` (and `PyTuple_GetItemRef`), raising `PyValue` scalar API adoption from `0/70` to `16/70` wheels (cold fallback symbols imported while inline scalar paths execute zero PLT/box ops).

---

## Required Credentials (Set Once Before Running)

```bash
export CLOUDFLARE_API_TOKEN="<cf-token-with-r2-and-workers-edit>"
export CLOUDFLARE_ACCOUNT_ID="<cf-account-id>"
export UV_PUBLISH_TOKEN="<pypi-api-token-for-python-jit>"

# Configure rclone `r2` remote (one-time, using Cloudflare R2 S3 API keys):
#   rclone config create r2 s3 provider=Cloudflare \
#     access_key_id="$R2_ACCESS_KEY_ID" secret_access_key="$R2_SECRET_ACCESS_KEY" \
#     endpoint="https://${CLOUDFLARE_ACCOUNT_ID}.r2.cloudflarestorage.com" acl=private
```

---

## 4-Step Rollout Commands

### 1. Create Bucket (One-Time) & Sync Staged Tree to Cloudflare R2

```bash
# One-time bucket creation (safe to skip if bucket already exists):
npx wrangler r2 bucket create python-jit-pypi

# Upload immutable wheel/tarball blobs + fresh PEP 503/691 simple/ index & manifests:
rclone sync --copy-links --transfers 8 --checkers 16 --fast-list \
  /home/power/code/cpython/.worktrees/python-boil-the-ocean/build/release-dist/r2-staging \
  r2:python-jit-pypi
```

### 2. Deploy Cloudflare Worker Fronting R2

Uncomment the custom domain `routes` block in `pyjit/release/worker/wrangler.toml` once the `python-jit.dev` DNS zone is attached in Cloudflare, then deploy:

```bash
(cd /home/power/code/cpython/.worktrees/python-jit/pyjit/release/worker && npx wrangler deploy)
```

### 3. Build & Publish the `python-jit` CLI Launcher to PyPI

```bash
(
  cd /home/power/code/cpython/.worktrees/python-jit/pyjit/release/pyjit-cli
  rm -rf dist/
  uv build
  uv publish
)
```

### 4. Live End-to-End Verification

```bash
# Verify R2 + Worker endpoints (PEP 691 JSON, python-downloads.json, runtime-manifest.json, tarball HEAD):
curl -fsSI https://pypi.python-jit.dev/releases/python-jit-3.16-x86_64-manylinux_2_34.tar.zst
curl -fsS https://pypi.python-jit.dev/runtime-manifest.json | head -c 300; echo
curl -fsS -H "Accept: application/vnd.pypi.simple.v1+json" https://pypi.python-jit.dev/simple/ | head -c 300; echo

# Verify zero-config end-user launcher via uvx:
uvx python-jit doctor
uvx python-jit run \
  --with numpy --with scipy --with pandas --with scikit-learn \
  --with torch --with pyarrow --with duckdb --with polars==1.42.1 \
  --with msgspec --with lxml --with sqlalchemy --with psycopg --with psycopg-c --with hiredis \
  --with orjson --with asyncpg --with cython \
  -c 'import sys, numpy, scipy, pandas, sklearn, torch, pyarrow, duckdb, polars, msgspec, lxml, sqlalchemy, psycopg, psycopg_c, hiredis, orjson, asyncpg, Cython; print("LIVE OK:", sys._git, "JIT:", sys._jit.is_enabled())'
```

---

## Optional Pre-Release `SOABI=pyjit-316-*` Flip Note

Current staged artifacts match `tj95` (`bbf9a744fa5`) with `SOABI=boilvalrc3-316-x86_64-linux-gnu` so zero patches to `worktrees/tj95` are needed and existing benchmark containers stay intact. Flipping `SOABI=pyjit-316-*` remains an optional 1-line tag-cutover step before cutting a public `v0.1.0` tag:

1. **Flip `SOABI` / `ALT_SOABI`** from `boilvalrc3-` to `pyjit-` in `configure.ac` (lines 7063 & 7071) and regenerate `configure` -> produces `.pyjit-316-x86_64-linux-gnu.so`.
2. **Update the two SOABI test assertions** in `Lib/test/test_rc_runtime.py:60-63` and `Lib/test/test_importlib/extension/test_finder.py:72` from `boilvalrc3-` to `pyjit-`.
3. **Keep `.abi3.so` disabled** in `Python/dynload_shlib.c:39-49` (`_PyImport_DynLoadFiletab[]` admits only `"." SOABI ".so"` and `"." ALT_SOABI ".so"`).
4. *(Resolved in Iter 30)* Cython `pycore_frame.h` header interoperability is fixed directly in `bbf9a744fa5` headers (`070504ed718` + Iter 30A `#undef` guards) and the release shadow-header workaround has been completely stripped from `build_manylinux_wheel.py`.
5. Rebuild `tj95-manylinux-prefix`, re-run `package_standalone.py --bundle-libs --max-glibc 2.34` (emits updated `runtime-manifest.json`), rebuild wheels with `build_manylinux_wheel.py --force --smoke` (warmed by 1.2 GiB `ports-ccache`), re-run `stage_r2.py`, and execute Steps 1–4 above.
