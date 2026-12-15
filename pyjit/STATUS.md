# Project Status

Single source of truth for the current local golden, verified benchmark performance, test/lint
health, ecosystem port readiness, and active limits. Sealed historical evaluation archives live
under [results/](results/) (e.g., [results/iter13_16app_eval/README.md](results/iter13_16app_eval/README.md)).

## Current Golden

| Field | Value |
| --- | --- |
| **Commit** | `1a8a8e1da9e` |
| **Local tag** | `pyjit-golden-20261215-iter26` |
| **Branches** | `pyjit/tj95`, local `pyjit/golden` (local-only tagging policy; no `git push`) |
| **Supported profile** | Linux x86-64, GIL enabled (`Py_GIL_DISABLED` and 32-bit unsupported) |

## Verified Performance

All 16-app ratios are candidate wall time over immutable upstream `baseline-default` on quiet
CPU 15 (`bench.slice`, interleaved rounds; `< 1.00×` is faster; 14 baseline-comparable apps across
the 16-app suite).

### 16-App Real-World Suite (`PYTHON_JIT=on PYTHON_TRACE=on`)

| Build / Baseline | ALL 16 | Core 8 | Other 8 | Beats Baseline |
| --- | ---: | ---: | ---: | ---: |
| **Clang 21 Full-LTO + PGO + BOLT (`-hugify`)** vs **`main-bolt`** (identical CPy 3.16 BOLT+tail-call, all 16) | **`0.7399×`** (`1.35×` faster) | **`0.7062×`** (`1.42×`) | **`0.7753×`** (`1.29×`) | **14 / 16** |
| **Clang 21 Full-LTO + PGO + BOLT (`-hugify`)** vs `baseline-default` (14 comparable) | **`0.5139×`** (`1.95×` faster, record) | **`0.4713×`** (`2.12×`, record) | **`0.5603×`** (`1.79×`) | **14 / 14** |
| **GCC 15.2 `-O3`** vs `baseline-default` (14 comparable) | **`0.6197×`** (`1.61×` faster) | **`0.5794×`** (`1.73×`) | **`0.6627×`** (`1.51×`) | **14 / 14** |

Representative Clang 21 Full-LTO+PGO+BOLT per-app ratios (`TRACE=on` vs `main-bolt` / `baseline-default`):

| App | vs `main-bolt` (Speedup) | vs `baseline-default` (Speedup) |
| --- | ---: | ---: |
| `tomli_loads` | `0.476×` (`2.10×`) | `0.330×` (`3.03×`) |
| `hexiom` | `0.495×` (`2.02×`) | `0.383×` (`2.61×`) |
| `mako` | `0.512×` (`1.95×`) | `0.392×` (`2.55×`) |
| `pyflate` | `0.563×` (`1.78×`) | `0.488×` (`2.05×`) |
| `pprint_pformat` | `0.602×` (`1.66×`) | `0.379×` (`2.64×`) |
| `html5lib` | `0.653×` (`1.53×`) | `0.488×` (`2.05×`) |
| `chameleon` | `0.730×` (`1.37×`) | `0.531×` (`1.88×`) |
| `bpe_tokeniser` | `0.776×` (`1.29×`) | `0.584×` (`1.71×`) |

### Real-World Containerized Ecosystem Suite (8 Fair ~2–3s Apps vs CPython 3.15.1)

Compared on quiet CPU 15 (2 interleaved repeats × `warmup=2, iters=3`, 8/8 SHA-256 byte-identical, pure-C OpenBLAS/SQLite/`libxml2`/PyArrow parity within 1.6%, single-threaded) against **official Upstream CPython 3.15.1** (`Clang 23.1.3 + tail-call + Full-LTO + PGO + BOLT + mimalloc`). See [ports/benchmarks/README.md](ports/benchmarks/README.md).

- **8-App Geomean**: **`1.189×` (`1.19×` faster, `TRACE=on`, record) / `1.192×` (`1.19×`, `TRACE=off`, record) — 8 / 8 beat CPython 3.15.1** (`api_json_validation` **`1.33×`**, `graph_config_policy` **`1.30×`** [with `networkx` **`1.50×`**], `async_greenlet_broker` **`1.26×`** / **`1.27×`** `-Tr` [with `asyncio` **`1.48×`/`1.49×`** & `greenlet` **`1.10×`/`1.11×`**], `template_doc_render` **`1.19×`** [with `jinja2` **`1.83×`**], `orm_sqlite_analytics` **`1.15×`**, `etl_parquet_pipeline` **`1.12×`**, `nlp_text_protobuf` **`1.10×`**, `ml_tabular_workflow` **`1.09×`** [with `feature_engineering` **`1.52×`**]).
- **All 11 Pure-Python Stages Geomean**: **`1.395×` (`1.40×` faster)** (**`1.358×`** on the 10 `python_*` stages; up to **`1.83×`** on `jinja2_template_render`, **`1.80×`** on `api_json_validation.python_business_rules`, **`1.67×`** on `ml_tabular_workflow.python_eval_calibration`, **`1.52×`** on `python_feature_engineering`, **`1.50×`** on `python_networkx_dag_analysis`, **`1.48×`** on `python_asyncio_msgpack_broker`).
- **Pure JIT Showcase Aside (5 Compute Kernels vs CPython 3.15.1, 5/5 SHA-256 match)**: **`2.95×` (`+Tr`) / `3.03×` (`-Tr`) geomean** (`bytecode_vm_and_expr_eval` **`4.27×`/`4.32×`**, `numpy_seam_carving` **`3.52×`/`4.05×`**, `raytrace_spheres_vec3` **`2.77×`/`2.78×`**, `fixed_key_dict_marshal` **`2.74×`** w/ `−97 MB` RSS, `astar_grid_pathfinding` **`1.96×`**). See [ports/benchmarks/jit_showcase/README.md](ports/benchmarks/jit_showcase/README.md).

### Real-World Workload: Zephyr Shuffle (`ports-zephyr-pgo-venv` vs CPython 3.12)

| Benchmark | PyJIT (Clang BOLT) | CPython 3.12 | Speedup |
| --- | ---: | ---: | ---: |
| Zephyr Shuffle `4×50k` | **`2.65 s` best / `2.80–3.24 s` med** | `3.84 s` med | **`1.19–1.37×` faster** |
| Zephyr Shuffle `8×50k` | **`5.87–5.92 s`** | `7.48 s` | **`1.26×` faster** |
| Cold `import zephyr` | **`21.65 ms`** | — | — |

## Verification Health

| Gate | Status |
| --- | --- |
| **`PYTHONMALLOC=debug` test suites (`tj95-assert`)** | **400 / 400 runnable suites PASS** (29,909+ tests, 0 failures; 1 `test_dtrace` skipped) |
| **`PYTHON_JIT=always` stress & THP safety suites** | **20 / 20 suites PASS** (2,308 tests, 0 failures; incl. `test_asyncgen` & `test_iter26*`) |
| **4-config stdlib sweep (`assert`, `release`, `clang`, `bolt`)** | **117 / 117 stdlib modules PASS** across all 4 configs |
| **Static lint + IR verifier (`lint_static.py --strict` / `verify.c`)** | **39 / 39 static lint rules = 0 findings** (`<4s`) + unconditional IR **Verifier Rules 40–42** |
| **Header dependency check (`Tools/build/check_header_deps.py`)** | **Exit 0** (0 missing Makefile header prerequisites) |
| **Ports ELF `-O0` audit (`pyjit/ports/build_ports.py --list-o0`)** | **0 real `-O0` wheels** across all 112 verified wheels (1 `-O3` tiny-function heuristic false positive on `pycryptodomex._raw_cast`) |

## Ecosystem Ports & Marin Health

Built against PyJIT (`SOABI=boilvalrc3-316-x86_64-linux-gnu`) using minimal-privilege Docker
containers (`pyjit-ports-base`, `pyjit-ports-fortran`, `pyjit-ports-bazel`) and verified with
`nm -D -u` ABI checks plus isolated `PYTHON_JIT=on PYTHON_TRACE=on` smoke tests. See
[ports/README.md](ports/README.md) for the complete wheel inventory and container build commands,
and [release/README.md](release/README.md) for public static PEP 503/691 mirror, Cloudflare Worker,
`uvx pyjit-run`, and standalone tarball packaging.

- **Verified wheelhouse**: **112 / 112 verified wheels** — **93 native** (incl. `torch` 2.12.1 CPU
  w/ OpenBLAS + oneDNN + FBGEMM, `numpy`, `scipy`, `scikit-learn`, `xgboost`, `lightgbm`,
  `statsmodels`, `scikit-image`, `pandas`, `pyarrow` w/ S3 + Substrait, `polars-runtime-32` &
  `polars-runtime-64`, `duckdb`, `cython`, `grpcio`, `protobuf` native `upb`, `orjson`, `ujson`,
  `simplejson`, `cbor2`, `asyncpg`, `hiredis`, `greenlet`, `memray`, `sqlalchemy`, `h5py`,
  `matplotlib`, `tensorstore`, `tokenizers`, `tiktoken`, `cryptography`, `bcrypt`, `pynacl`,
  `blake3`, `pycryptodomex`, `coverage`, `msgspec`, `pydantic-core`, `vortex-data`),
  **8 ELF-verified Tier 0**, and **11 pure-Python** (7 Marin local + 4 pure-Python fallbacks).
  `jaxlib` (`0.12.0`) is staged in `pyjit-ports-bazel` (`654/654` smoke actions verified);
  `shapely`, `psycopg-c`, and `google-crc32c` recipes are staged awaiting system dev headers in
  `Dockerfile.base`.
- **Marin unit tests (`PYTHON_JIT=on PYTHON_TRACE=on`)**: **100% pass** on:
  - `lib/iris/tests`: **3,194 / 3,194 PASS**
  - `lib/zephyr/tests`: **438 / 438 PASS**
  - `lib/fray/tests`: **87 / 87 PASS**

## Current Known Limits

- **Platform scope**: Linux x86-64 with the GIL only (`Py_GIL_DISABLED` and 32-bit builds are
  rejected at compile time).
- **Trace JIT boundaries**: Heap facts do not persist across opaque `PYTHON` calls in traces;
  loop-carried `bool` values stay boxed words; `PYTHON_TRACE=exits` `Call.DescriptorFast_TT`
  refleak (#803) and >6-arg row tracing (#802) remain deferred.
- **Cold-import latency**: On-the-fly RegCFG lowering for imported `CO_OPTIMIZED` functions and
  BOLT binary layout are not yet implemented.
- **Extension API**: No opaque-handle (HPy-style) extension backend exists yet; extensions rebuild
  against PyJIT's private ABI using the shared patches in [ports/README.md](ports/README.md).
- **Intentionally skipped**: Separate LIR tier and inline short strings.

See [ROADMAP.md](ROADMAP.md) for active forward workstreams.
