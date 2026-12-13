# PyJIT Ports Tree (`boilvalrc3-316`)

Declarative local ports tree, shared Cython/PyO3/pybind11/nanobind patches,
Tier 0 zero-`Py*`-symbol platform wheel pass-through, and filtering PEP 503
Simple Repository server for building and installing native Python extensions
against PyJIT (`tj95`, `SOABI=boilvalrc3-316-x86_64-linux-gnu`) via `uv`.

All build workspaces, downloaded sdists, buildtools venvs, logs, and wheelhouse
outputs live **outside git** under:
`/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/ports-*`
(with installed PyJIT prefixes at `.../build/tj95-pgo-prefix` and `.../build/tj95-ports-prefix`).

## Layout

- `build_ports.py` — Topological recipe builder, ABI verifier (`EXT_SUFFIX` +
  `nm -D -u` zero-missing-`Py*`-symbols check), automatic `depends` build-venv
  installation, Cython re-generation (`cythonize_files`), nanobind patching
  (`nanobind_patch`), and isolated `PYTHON_JIT=on PYTHON_TRACE=on` smoke-test
  runner.
- `wheel_retag.py` — Wheel ABI/symbol verifier, `.abi3.so` -> `boilvalrc3-316`
  retagger, Tier 0 `py3-none-manylinux*` verifier & fetcher (`verify-tier0` /
  `fetch-tier0`), read-only `marin-*` local wheel repacker
  (`Requires-Python: >=3.12`), and pure-Python fallback wheel builder.
- `tier0.toml` — Declarative allowlist of Tier 0 zero-`Py*`-symbol
  `py3-none-manylinux*` wheels (standalone CLI binaries and pure C-ABI shared
  libraries) verified with `nm -D -u` across every ELF inside the wheel before
  caching or publishing.
- `serve_pypi.py` — Filtering localhost PEP 503 Simple Repository (`127.0.0.1`)
  that serves `ports-wheelhouse/` and proxies/caches **strictly `*-none-any.whl`**
  pure-Python wheels plus **`tier0.toml`-allowlisted `py3-none-manylinux*x86_64*`**
  wheels (verified by `nm -D -u` before caching/serving), while **stripping all
  upstream `cp3*`/`abi3` wheels, non-allowlisted platform wheels, and sdists**.
- `patches/cython/` — Shared Cython 3.3.x patch (`#ifdef Py_VALUE_COMPAT`) for
  removed borrowed container getters, opaque `PyCFunctionObject`, 3.16
  `PyCodeObject`, and `METH_VALUE`-safe fast calls (disabling direct
  `PyCFunction_GET_FUNCTION` / `ml_meth` bypasses so `METH_VALUE | METH_NOARGS`
  and `METH_VALUE | METH_O` builtins go through vectorcall).
- `patches/pyo3/` — Shared PyO3 / `pyo3-ffi` Cargo patch (0.24–0.29+) routing
  `PyList_GetItem`, `PyTuple_GetItem`, `PyDict_GetItemWithError`, and
  `PyDict_Next` to PyJIT's owning `*Ref` / `PyDict_NextEntryRef` APIs (with
  `_PyBorrow_Keep` for borrowed Rust views).
- `patches/nanobind/` — Shared nanobind 2.x/3.x patch (`#ifdef Py_VALUE_COMPAT`)
  routing direct `((PyTupleObject*)x)->ob_item` / `((PyListObject*)x)->ob_item`
  fast paths in `common.cpp`, `nb_func.cpp`, and `nb_types.h` to nanobind's
  existing portable `Py_LIMITED_API` / `PYPY_VERSION` fallbacks.
- `recipes/<pkg>/port.toml` — Declarative per-package port recipes + `patches/`.

## Inventory (60 Native Ports + 8 Prefetched Tier 0 Wheels + 7 Marin Local Wheels + 6 Pure-Py Wheels)

### Phase 1A / 1B — Core Data, Arrow, Crypto & Iris Native (15 native ports)

| Package | Version | Kind | Notes |
| --- | --- | --- | --- |
| `cffi` | `2.0.0` | `setuptools` | C-API prelude |
| `cryptography` | `50.0.0` | `maturin` | Shared PyO3 patch |
| `duckdb` | `1.5.0` | `cmake-cython` | Shared pybind11/C-API prelude |
| `hf-xet` | `1.5.1` | `maturin` | Shared PyO3 patch |
| `marin-iris-native` | `0.1.3` | `maturin` | Local `marin/lib/iris/rust` |
| `msgspec` | `0.20.0` | `setuptools` | Single-prelude + owned-ref loops + `_Py_T_VALUE_EX` -> `Py_T_OBJECT_EX` Struct slot normalization |
| `numpy` | `2.3.5` | `meson` | Shared Cython + C-API prelude |
| `polars-runtime-32` | `1.42.1` | `maturin` | Shared PyO3 patch |
| `psutil` | `7.2.2` | `setuptools` | Zero patch |
| `pyarrow` | `23.0.1` | `cmake-cython` | Rebuilt against `METH_VALUE`-safe shared Cython + C-API prelude |
| `pydantic-core` | `2.50.0` | `maturin` | Shared PyO3 patch |
| `pyqwest` | `0.6.1` | `maturin` | Shared PyO3 patch |
| `vortex-data` | `0.61.0` | `maturin` | Shared PyO3 patch |
| `xxhash` | `3.6.0` | `setuptools` | Zero patch |
| `zstandard` | `0.25.0` | `setuptools` | C-API prelude |

### Wave 2A — Marin Rust Companions, Core C/Cython/PyO3 & Native HTTP Upgrades (16 native ports)

| Package | Version | Kind | Patch / Compat Mode |
| --- | --- | --- | --- |
| `marin-finelog-server` | `0.2.0` | `maturin` | Local `marin/lib/finelog/rust`, shared PyO3 patch (0 source patches) |
| `marin-dupekit-native` | `0.1.2` | `maturin` | Local `marin/lib/dupekit/rust`, shared PyO3 patch (0 source patches) |
| `jiter` | `0.11.1` | `maturin` | Shared PyO3 patch (0 source patches) |
| `rpds-py` | `0.30.0` | `maturin` | Shared PyO3 patch (0 source patches) |
| `shellsim` | `0.1.39` | `maturin` | Shared PyO3 patch + 1-line `pyproject.toml` unlock (`locked = true`) |
| `safetensors` | `0.6.2` | `maturin` | Shared PyO3 patch (0 source patches) |
| `markupsafe` | `3.0.3` | `setuptools` | Zero patches |
| `msgpack` | `1.2.3` | `setuptools` | Re-cythonized with shared Cython patch (0 source patches) |
| `mmh3` | `5.3.0` | `setuptools` | `-DPy_VALUE_BORROW_COMPAT` (0 source patches) |
| `ml-dtypes` | `0.5.4` | `setuptools` | `-DPy_VALUE_BORROW_COMPAT` + `numpy` (0 source patches) |
| `regex` | `2026.1.14` | `setuptools` | `-DPy_VALUE_BORROW_COMPAT` (0 source patches) |
| `multidict` | `6.9.1` | `setuptools` | `-DPy_VALUE_BORROW_COMPAT` (0 patches; upgraded from pure-Py fallback) |
| `propcache` | `0.4.1` | `setuptools` | Shared Cython patch (0 patches; upgraded from pure-Py fallback) |
| `yarl` | `1.25.1` | `setuptools` | Shared Cython patch (0 patches; upgraded from pure-Py fallback) |
| `frozenlist` | `1.8.0` | `setuptools` | Shared Cython patch (0 patches; upgraded from pure-Py fallback) |
| `brotli` | `1.2.1` | `setuptools` | `-DPy_VALUE_BORROW_COMPAT` (0 source patches) |

### Wave 2B — NLP Tokenizers, Data/XML/Image/RPC & Native Upgrades (15 native ports)

| Package | Version | Kind | Patch / Compat Mode |
| --- | --- | --- | --- |
| `tokenizers` | `0.22.2` | `maturin` | Shared PyO3 patch, `abi3` retagged (0 source patches) |
| `tiktoken` | `0.14.0` | `setuptools` | `setuptools-rust` + shared PyO3 patch (0 source patches) |
| `openai-harmony` | `0.0.8` | `maturin` | Shared PyO3 patch, `abi3` retagged (0 source patches) |
| `py-rust-stemmers` | `0.1.8` | `maturin` | Shared PyO3 patch (0 source patches) |
| `watchfiles` | `1.1.1` | `maturin` | Shared PyO3 patch (0 source patches) |
| `obstore` | `0.11.1` | `maturin` | Shared PyO3 patch (0 source patches) |
| `pillow` | `13.0.0` | `setuptools` | `-DPy_VALUE_BORROW_COMPAT` + `ports-devlibs` JPEG/PNG/FreeType (0 source patches) |
| `lxml` | `6.1.3` | `setuptools` | Shared Cython patch + `-DPy_VALUE_BORROW_COMPAT` + `ports-devlibs` libxslt (0 source patches) |
| `grpcio` | `1.84.1` | `setuptools` | Shared Cython patch + `-DPy_VALUE_BORROW_COMPAT` + bundled BoringSSL/abseil (0 source patches) |
| `pandas` | `2.2.2` | `meson` | Shared Cython patch + `-DPy_VALUE_BORROW_COMPAT` + 2 tiny patches (Cython 3.3 sig + 1 top-of-file prelude in `khash_python.h`) |
| `fasttext-wheel` | `0.9.2` | `setuptools` | Shared patched `pybind11` + `-DPy_VALUE_BORROW_COMPAT` (0 source patches) |
| `aiohttp` | `3.14.5` | `setuptools` | Shared Cython patch + `-DPy_VALUE_BORROW_COMPAT` (0 patches; upgraded from pure-Py fallback) |
| `pyyaml` | `6.0.3` | `setuptools` | Shared Cython patch + `ports-devlibs` `libyaml` (0 patches; upgraded from pure-Py fallback) |
| `wrapt` | `1.17.3` | `setuptools` | `-DPy_VALUE_BORROW_COMPAT` (0 patches; upgraded from pure-Py fallback) |
| `websockets` | `15.0.1` | `setuptools` | `-DPy_VALUE_BORROW_COMPAT` (0 patches; upgraded from pure-Py fallback) |

### Wave 2C — Marin Ecosystem Finisher: Async/HTTP, Plotting, Web Extraction, Trees & Audio (14 native ports)

| Package | Version | Kind | Patch / Compat Mode |
| --- | --- | --- | --- |
| `httptools` | `0.7.1` | `setuptools` | Shared Cython patch + `-DPy_VALUE_BORROW_COMPAT` (0 source patches) |
| `uvloop` | `0.22.1` | `setuptools` | Shared Cython patch + `-DPy_VALUE_BORROW_COMPAT` + 1-line Py3.16 `asyncio.iscoroutinefunction` patch |
| `tornado` | `6.6` | `setuptools` | `-DPy_VALUE_BORROW_COMPAT` (`TORNADO_EXTENSION=1`, 0 source patches) |
| `argon2-cffi-bindings` | `25.1.0` | `setuptools` | CFFI + `-DPy_VALUE_BORROW_COMPAT` (0 source patches) |
| `audioop-lts` | `0.2.2` | `setuptools` | `-DPy_VALUE_BORROW_COMPAT` + 1 `setup.py` patch disabling `Py_LIMITED_API` (0 C patches) |
| `kiwisolver` | `1.4.9` | `setuptools` | `cppy` + `-DPy_VALUE_BORROW_COMPAT` (0 source patches) |
| `contourpy` | `1.3.3` | `meson` | Shared patched `pybind11` + `-DPy_VALUE_BORROW_COMPAT` (0 source patches) |
| `matplotlib` | `3.10.8` | `meson` | Shared patched `pybind11` + `-DPy_VALUE_BORROW_COMPAT` + bundled FreeType/Qhull (0 source patches) |
| `numexpr` | `2.14.2` | `setuptools` | `-DPy_VALUE_BORROW_COMPAT` + `numpy` (0 source patches) |
| `pyzmq` | `27.1.0` | `setuptools` | Shared Cython patch + `-DPy_VALUE_BORROW_COMPAT` + bundled libzmq/libsodium, `abi3` retagged (0 source patches) |
| `optree` | `0.18.0` | `setuptools` | Shared patched `pybind11` + `-DPy_VALUE_BORROW_COMPAT` (0 source patches) |
| `dm-tree` | `0.1.9` | `setuptools` | Shared patched `pybind11` (`USE_SYSTEM_PYBIND11=ON`) + `-DPy_VALUE_BORROW_COMPAT` (0 source patches) |
| `soxr` | `1.0.0` | `setuptools` | Shared nanobind patch + `-DPy_VALUE_BORROW_COMPAT` + 1-line `CMakeLists.txt` patch removing `STABLE_ABI` (0 C++ patches) |
| `resiliparse` | `0.17.2` | `setuptools` | `marin-community/chatnoir-resiliparse` (`main-legacy`), shared Cython patch + `-DPy_VALUE_BORROW_COMPAT` + `ports-devlibs` lexbor/re2/uchardet (0 source patches) |

> **Non-root C library headers & runtimes (`ports-devlibs`):** `pillow`, `lxml`,
> `pyyaml`, and `resiliparse` compile against Ubuntu `-dev` headers
> (`libjpeg-turbo8-dev`, `libpng-dev`, `libxslt1-dev`, `libyaml-dev`,
> `libfreetype-dev`, `liblexbor-dev`/`liblexbor2`, `libre2-dev`/`libre2-11`,
> `libabsl-dev`/`libabsl20260107`, `libuchardet-dev`) unpacked non-root under
> `.../build/ports-devlibs/root`.

### Tier 0 — Verified Zero-`Py*`-Symbol `py3-none-manylinux*` Wheels (`tier0.toml`)

- **Prefetched & verified in `ports-wheelhouse/` (8):** `bubblewrap-bin==0.11.0`,
  `playwright==1.57.0`, `pyrefly==1.0.0`, `quicksand-qemu==0.5.12`,
  `ruff==0.14.3`, `uv==0.13.5`, `wandb==0.26.0`, `watchdog==6.0.0`.
- **Allowlisted for verified on-demand proxying in `serve_pypi.py`:** `maturin`,
  `cmake`, `ninja`, `patchelf`, `jax-cuda13-pjrt`, `jax-rocm10-pjrt`,
  `libclang`. (Note: `xprof==2.22.3` was rejected by `nm -D -u` because
  `xprof/convert/profiler_plugin_c_api.so` imports `PyModule_Create2` and was
  removed from `tier0.toml`.)

### Pure-Python Fallbacks & Marin Local Wheels (`wheel_retag.py`)

- **Pure-Python fallback / companion wheels (6):** `charset-normalizer==3.4.4`,
  `google-crc32c==1.8.0`, `ijson==3.6.0`, `polars==1.42.1`, `protobuf==6.33.6`,
  `sqlalchemy==2.0.46` (C-ext disabled, `greenlet` stripped).
- **Repacked Marin local pure-Python wheels (7):** `marin-dupekit==0.1.2`,
  `marin-finelog==0.2.11`, `marin-finestore==0.1.0`, `marin-fray==0.2.0`,
  `marin-iris==0.2.0`, `marin-rigging==0.2.0`, `marin-zephyr==0.2.0`.

## Quickstart

### 1. Build native ports

```bash
# List available recipes
python3 pyjit/ports/build_ports.py --list

# Build specific ports or a whole wave against tj95-pgo-prefix
python3 pyjit/ports/build_ports.py \
  --python /home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix/bin/python3 \
  --phase 2c
```

### 2. Fetch Tier 0 wheels, repack local `marin-*` wheels & pure-Python fallbacks

```bash
# Fetch & verify pinned Tier 0 zero-Py*-symbol wheels from tier0.toml
python3 pyjit/ports/wheel_retag.py fetch-tier0

# Repacks all 7 marin-* pure-Python wheels without modifying ~/code/marin
python3 pyjit/ports/wheel_retag.py repack-marin

# Builds/copies pure-Python fallback wheels (skips any already promoted to native)
python3 pyjit/ports/wheel_retag.py pure-fallbacks
```

### 3. Serve localhost PEP 503 index & install with `uv`

```bash
# Terminal 1: start filtering localhost PEP 503 server (with tier0.toml pass-through)
python3 pyjit/ports/serve_pypi.py --port 8765

# Terminal 2: create a clean PyJIT venv, install strictly binary wheels, and precompile bytecode
uv venv --python /home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix/bin/python3 /tmp/pyjit-venv
uv pip install --python /tmp/pyjit-venv/bin/python \
  --default-index http://127.0.0.1:8765/simple \
  --only-binary :all: \
  xxhash psutil zstandard msgspec marin-finelog-server marin-dupekit
/tmp/pyjit-venv/bin/python -m compileall -q /tmp/pyjit-venv/lib
```

> Tip: Precompiling the venv's `site-packages` with `python -m compileall -q <venv>/lib`
> eliminates cold `.py` -> `.pyc` compilation overhead on PyJIT startup (and `build_ports.py`
> automatically precompiles its internal per-prefix build venv after creating it).
