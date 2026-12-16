# `python-jit` Public Rollout Runbook (Cloudflare R2 + Workers + PyPI CLI)

Copy-pasteable launch checklist for publishing the staged **`manylinux_2_34`** (`GLIBC <= 2.34`) `python-jit` release built from Iter 28 golden **`6fe97d5c860`**.

## Staged Release Snapshot (Verified)

| Artifact | Value |
|---|---|
| Interpreter commit | `6fe97d5c860` (`tags/pyjit-golden-20261216-iter28`, Clang 22.1.8 Full-LTO + PGO + mimalloc + shapes) |
| Standalone tarball | `releases/python-jit-3.16-x86_64-manylinux_2_34.tar.zst` (**20.16 MiB**, **95/95 ELFs `<= GLIBC_2.34`**, 16 bundled libs) |
| Tarball SHA-256 | `7a3901fd7b3b88e9344438e340feb682f42b0ab194014623b478af8e8a9e976e` |
| `manylinux_2_34` wheelhouse | **70/70** stamped & SHA-256 verified wheels (**433.98 MiB**, **609/609 ELFs `<= GLIBC_2.34`**) |
| Staged bucket root | `/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/release-dist/r2-staging` (**454.14 MiB** total) |
| Target origin / R2 bucket | `https://pypi.python-jit.dev` / R2 bucket `python-jit-pypi` |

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
# Verify R2 + Worker endpoints (PEP 691 JSON, python-downloads.json, tarball Range/HEAD):
curl -fsSI https://pypi.python-jit.dev/releases/python-jit-3.16-x86_64-manylinux_2_34.tar.zst
curl -fsS -H "Accept: application/vnd.pypi.simple.v1+json" https://pypi.python-jit.dev/simple/ | head -c 300; echo

# Verify zero-config end-user launcher via uvx:
uvx python-jit doctor
uvx python-jit run \
  --with numpy --with scipy --with pandas --with scikit-learn \
  --with torch --with pyarrow --with duckdb --with polars \
  --with msgspec --with lxml --with sqlalchemy --with psycopg --with psycopg-c --with hiredis \
  -c 'import sys, numpy, scipy, pandas, sklearn, torch, pyarrow, duckdb, polars, msgspec, lxml, sqlalchemy, psycopg, psycopg_c, hiredis; print("LIVE OK:", sys._git, "JIT:", sys._jit.is_enabled())'
```

---

## Optional Pre-Release `SOABI=pyjit-316-*` Flip Note

Current staged artifacts use the internal development tag `SOABI=boilvalrc3-316-x86_64-linux-gnu` so existing `boilvalrc3-316` benchmark containers stay intact. Before cutting a public `v0.1.0` tag:

1. **Flip `SOABI` / `ALT_SOABI`** from `boilvalrc3-` to `pyjit-` in `configure.ac` (lines 7063 & 7071) and regenerate `configure` (lines 29183 & 29192) -> produces `.pyjit-316-x86_64-linux-gnu.so`.
2. **Update the two SOABI test assertions** in `Lib/test/test_rc_runtime.py:60-63` and `Lib/test/test_importlib/extension/test_finder.py:72` from `boilvalrc3-` to `pyjit-`.
3. **Keep `.abi3.so` disabled** in `Python/dynload_shlib.c:39-49` (`_PyImport_DynLoadFiletab[]` admits only `"." SOABI ".so"` and `"." ALT_SOABI ".so"`).
4. **Fix Cython `pycore_frame.h` header guard in `tj95`** (recommended before external users compile Cython extensions): `#undef PyValue_IsNull`, `PyValue_IsObject`, `PyValue_IsInlineInt`, `PyValue_IsInlineFloat` before declaring internal functions in `Include/internal/pycore_pyvalue.h` and `Include/internal/pycore_value.h` (currently handled inside `build_manylinux_wheel.py` via a container-local `#include_next` shim).
5. Rebuild `tj95-manylinux-prefix`, re-run `package_standalone.py --bundle-libs --max-glibc 2.34`, rebuild wheels with `build_manylinux_wheel.py --force` (warmed by `ports-ccache`), re-run `stage_r2.py`, and execute Steps 1–4 above.
