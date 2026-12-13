# PyJIT Ports Tree (`boilvalrc3-316`)

Declarative local ports tree, shared Cython/PyO3 patches, and filtering PEP 503
Simple Repository server for building and installing native Python extensions
against PyJIT (`tj95`, `SOABI=boilvalrc3-316-x86_64-linux-gnu`) via `uv`.

All build workspaces, downloaded sdists, buildtools venvs, logs, and wheelhouse
outputs live **outside git** under:
`/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/ports-*`
(and the clean installed PyJIT prefix at `.../build/tj95-ports-prefix`).

## Layout

- `build_ports.py` — Topological recipe builder, ABI verifier (`EXT_SUFFIX` +
  `nm -D -u` zero-missing-`Py*`-symbols check), and isolated `PYTHON_JIT=on`
  smoke-test runner.
- `wheel_retag.py` — Wheel ABI/symbol verifier, `.abi3.so` -> `boilvalrc3-316`
  retagger, read-only `marin-*` local wheel repacker (`Requires-Python: >=3.12`),
  and pure-Python fallback wheel builder.
- `serve_pypi.py` — Filtering localhost PEP 503 Simple Repository (`127.0.0.1`)
  that serves `ports-wheelhouse/` and proxies/caches **strictly `*-none-any.whl`**
  pure-Python wheels from PyPI while **stripping all upstream `abi3`, platform
  wheels, and sdists**.
- `patches/cython/` — Shared Cython 3.3.x patch (`#ifdef Py_VALUE_COMPAT`) for
  removed borrowed container getters, opaque `PyCFunctionObject`, and 3.16
  `PyCodeObject`.
- `patches/pyo3/` — Shared PyO3 / `pyo3-ffi` Cargo patch routing `PyList_GetItem`,
  `PyTuple_GetItem`, `PyDict_GetItemWithError`, and `PyDict_Next` to PyJIT's
  owning `*Ref` / `PyDict_NextEntryRef` APIs (with `_PyBorrow_Keep` for borrowed
  Rust views).
- `recipes/<pkg>/port.toml` — Declarative per-package port recipes + `patches/`.

## Quickstart

### 1. Build native ports

```bash
# List available recipes
python3 pyjit/ports/build_ports.py --list

# Build specific ports (or --phase 1a / --all)
python3 pyjit/ports/build_ports.py xxhash psutil zstandard msgspec
```

### 2. Repack local `marin-*` wheels & pure-Python fallbacks

```bash
# Repacks all 6 marin-* pure-Python wheels without modifying ~/code/marin
python3 pyjit/ports/wheel_retag.py repack-marin

# Builds/copies pure-Python fallback wheels (aiohttp, pyyaml, sqlalchemy, ...)
python3 pyjit/ports/wheel_retag.py pure-fallbacks
```

### 3. Serve localhost PEP 503 index & install with `uv`

```bash
# Terminal 1: start filtering localhost PEP 503 server
python3 pyjit/ports/serve_pypi.py --port 8765

# Terminal 2: create a clean PyJIT venv, install strictly binary wheels, and precompile bytecode
uv venv --python /home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-ports-prefix/bin/python3 /tmp/pyjit-venv
uv pip install --python /tmp/pyjit-venv/bin/python \
  --default-index http://127.0.0.1:8765/simple \
  --only-binary :all: \
  xxhash psutil zstandard msgspec
/tmp/pyjit-venv/bin/python -m compileall -q /tmp/pyjit-venv/lib
```

> Tip: Precompiling the venv's `site-packages` with `python -m compileall -q <venv>/lib`
> eliminates cold `.py` -> `.pyc` compilation overhead on PyJIT startup (and `build_ports.py`
> automatically precompiles its internal `tj95-build-venv` after creating it).
