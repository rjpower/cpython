# Project Status

Single source of truth for the current local golden, verified benchmark performance, test/lint
health, ecosystem port readiness, and active limits. Sealed historical evaluation archives live
under [results/](results/) (e.g., [results/iter13_16app_eval/README.md](results/iter13_16app_eval/README.md)).

## Current Golden

| Field | Value |
| --- | --- |
| **Commit** | `11a15909ba2` |
| **Local tag** | `pyjit-golden-20261214-iter23` |
| **Branches** | `pyjit/tj95`, local `pyjit/golden` (local-only tagging policy; no `git push`) |
| **Supported profile** | Linux x86-64, GIL enabled (`Py_GIL_DISABLED` and 32-bit unsupported) |

## Verified Performance

All 16-app ratios are candidate wall time over immutable upstream `baseline-default` on quiet
CPU 15 (`bench.slice`, interleaved rounds; `< 1.00×` is faster; 14 baseline-comparable apps across
the 16-app suite).

### 16-App Real-World Suite (`PYTHON_JIT=on PYTHON_TRACE=on`)

| Build / Baseline | ALL 16 | Core 8 | Other 8 | Beats Baseline |
| --- | ---: | ---: | ---: | ---: |
| **Clang 21 Full-LTO + PGO + BOLT** vs **`main-bolt`** (identical CPy 3.16 BOLT+tail-call, all 16) | **`0.7466×`** (`1.34×` faster) | **`0.7071×`** (`1.41×`, record) | **`0.7883×`** (`1.27×`) | **13 / 16** |
| **Clang 21 Full-LTO + PGO + BOLT** vs `baseline-default` (14 comparable) | **`0.5201×`** (`1.92×` faster, record) | **`0.4730×`** (`2.11×`, record) | **`0.5719×`** (`1.75×`) | **14 / 14** |
| **GCC 15.2 `-O3`** vs `baseline-default` (14 comparable) | **`0.6307×`** (`1.59×` faster) | **`0.5818×`** (`1.72×`, record) | **`0.6837×`** (`1.46×`) | **14 / 14** |

Representative Clang 21 Full-LTO+PGO+BOLT per-app ratios (`TRACE=on` vs `main-bolt` / `baseline-default`):

| App | vs `main-bolt` (Speedup) | vs `baseline-default` (Speedup) |
| --- | ---: | ---: |
| `tomli_loads` | `0.477×` (`2.10×`) | `0.331×` (`3.02×`) |
| `mako` | `0.508×` (`1.97×`) | `0.388×` (`2.58×`) |
| `hexiom` | `0.543×` (`1.84×`) | `0.420×` (`2.38×`) |
| `pyflate` | `0.583×` (`1.72×`) | `0.504×` (`1.98×`) |
| `pprint_pformat` | `0.633×` (`1.58×`) | `0.399×` (`2.51×`) |
| `html5lib` | `0.633×` (`1.58×`) | `0.473×` (`2.11×`) |
| `dulwich_log` | `0.814×` (`1.23×`) | `0.624×` (`1.60×`) |
| `docutils` | `0.895×` (`1.12×`) | `0.671×` (`1.49×`) |

### Real-World Containerized Ecosystem Suite (8 Fair ~2–3s Apps vs CPython 3.15.1)

Compared on quiet CPU 15 (2 interleaved repeats × `warmup=2, iters=3`, 8/8 SHA-256 byte-identical, pure-C OpenBLAS/SQLite/`libxml2`/PyArrow parity within 1.6%, single-threaded) against **official Upstream CPython 3.15.1** (`Clang 23.1.3 + tail-call + Full-LTO + PGO + BOLT + mimalloc`). See [ports/benchmarks/README.md](ports/benchmarks/README.md).

- **8-App Geomean**: **`1.155×` (`1.16×` faster, `TRACE=on`) / `1.149×` (`1.15×`, `TRACE=off`) — 8 / 8 beat CPython 3.15.1** (`api_json_validation` **`1.31×`**, `async_greenlet_broker` **`1.18×`** [with `asyncio` **`1.34×`** & `greenlet` **`1.05×`**!], `graph_config_policy` **`1.17×`**, `orm_sqlite_analytics` **`1.15×`**, `template_doc_render` **`1.12×–1.13×`** [with `jinja2` **`1.52×–1.55×`**!], `nlp_text_protobuf` **`1.12×`**, `etl_parquet_pipeline` **`1.11×`**, `ml_tabular_workflow` **`1.10×`** [with `feature_engineering` **`1.52×`**!]).
- **10 `python_*` Pure-Python Stages Geomean**: **`1.32×` faster** (**`1.34×`** across all 11 pure-Python stages incl. `jinja2`; up to **`1.86×`** on `ml_tabular_workflow.python_eval_calibration`, **`1.75×`** on `api_json_validation.python_business_rules`, **`1.52×`** on `ml_tabular_workflow.python_feature_engineering` and `jinja2_template_render`, **`1.34×`** on `python_asyncio_msgpack_broker`, **`1.24×`** on `python_networkx_dag_analysis`).

### Real-World Workload: Zephyr Shuffle (`ports-zephyr-pgo-venv` vs CPython 3.12)

| Benchmark | PyJIT (Clang BOLT) | CPython 3.12 | Speedup |
| --- | ---: | ---: | ---: |
| Zephyr Shuffle `4×50k` | **`2.65 s` best / `2.80–3.24 s` med** | `3.84 s` med | **`1.19–1.37×` faster** |
| Zephyr Shuffle `8×50k` | **`5.87–5.92 s`** | `7.48 s` | **`1.26×` faster** |
| Cold `import zephyr` | **`21.65 ms`** | — | — |

## Verification Health

| Gate | Status |
| --- | --- |
| **`PYTHONMALLOC=debug` test suites (`tj95-assert`)** | **231 / 231 runnable suites PASS** (17,900+ tests, 0 failures; 2 Windows-only skipped) |
| **`PYTHON_JIT=always` stress & THP safety suites** | **6 / 6 suites PASS** (221 tests, 0 failures) |
| **4-config stdlib sweep (`assert`, `release`, `clang`, `bolt`)** | **117 / 117 stdlib modules PASS** across all 4 configs |
| **Static lint (`pyjit/tools/lint_static.py --strict`)** | **30 / 30 rules = 0 findings** (`<4s`) |
| **Header dependency check (`Tools/build/check_header_deps.py`)** | **Exit 0** (0 missing Makefile header prerequisites) |
| **Ports ELF `-O0` audit (`pyjit/ports/build_ports.py --list-o0`)** | **0 `-O0` wheels** across all 89 verified wheels |

## Ecosystem Ports & Marin Health

Built against PyJIT (`SOABI=boilvalrc3-316-x86_64-linux-gnu`) using minimal-privilege Docker
containers (`pyjit-ports-base`, `pyjit-ports-fortran`, `pyjit-ports-bazel`) and verified with
`nm -D -u` ABI checks plus isolated `PYTHON_JIT=on PYTHON_TRACE=on` smoke tests. See
[ports/README.md](ports/README.md) for the complete wheel inventory and container build commands.

- **Verified wheelhouse**: **89 / 89 verified wheels** — **70 native** (incl. `numpy`, `scipy`,
  `scikit-learn`, `pandas`, `pyarrow` w/ S3 + Substrait, `polars-runtime-32`, `duckdb`, `grpcio`,
  `protobuf` native `upb`, `orjson`, `greenlet`, `memray`, `sqlalchemy`, `h5py`, `matplotlib`,
  `tensorstore`, `tokenizers`, `tiktoken`, `cryptography`, `msgspec`, `pydantic-core`, `vortex-data`),
  **8 ELF-verified Tier 0**, and **11 pure-Python** (7 Marin local + 4 pure-Python fallbacks).
  `jaxlib` (`0.12.0`) is staged in `pyjit-ports-bazel` (`654/654` smoke actions verified).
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
