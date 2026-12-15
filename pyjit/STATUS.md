# Project Status

Single source of truth for the current local golden, verified benchmark performance, test/lint
health, ecosystem port readiness, and active limits. Sealed historical evaluation archives live
under [results/](results/) (e.g., [results/iter13_16app_eval/README.md](results/iter13_16app_eval/README.md)).

## Current Golden

| Field | Value |
| --- | --- |
| **Commit** | `910e27522b0` |
| **Local tag** | `pyjit-golden-20261215-iter25` |
| **Branches** | `pyjit/tj95`, local `pyjit/golden` (local-only tagging policy; no `git push`) |
| **Supported profile** | Linux x86-64, GIL enabled (`Py_GIL_DISABLED` and 32-bit unsupported) |

## Verified Performance

All 16-app ratios are candidate wall time over immutable upstream `baseline-default` on quiet
CPU 15 (`bench.slice`, interleaved rounds; `< 1.00×` is faster; 14 baseline-comparable apps across
the 16-app suite).

### 16-App Real-World Suite (`PYTHON_JIT=on PYTHON_TRACE=on`)

| Build / Baseline | ALL 16 | Core 8 | Other 8 | Beats Baseline |
| --- | ---: | ---: | ---: | ---: |
| **Clang 21 Full-LTO + PGO + BOLT (`-hugify`)** vs **`main-bolt`** (identical CPy 3.16 BOLT+tail-call, all 16) | **`0.7376×`** (`1.36×` faster, record) | **`0.7060×`** (`1.42×`, record) | **`0.7707×`** (`1.30×`, record) | **13 / 16** |
| **Clang 21 Full-LTO + PGO + BOLT (`-hugify`)** vs `baseline-default` (14 comparable) | **`0.5157×`** (`1.94×` faster, record) | **`0.4774×`** (`2.09×`) | **`0.5571×`** (`1.79×`, record) | **14 / 14** |
| **GCC 15.2 `-O3`** vs `baseline-default` (14 comparable) | **`0.6119×`** (`1.63×` faster, record) | **`0.5743×`** (`1.74×`, record) | **`0.6518×`** (`1.53×`, record) | **14 / 14** |

Representative Clang 21 Full-LTO+PGO+BOLT per-app ratios (`TRACE=on` vs `main-bolt` / `baseline-default`):

| App | vs `main-bolt` (Speedup) | vs `baseline-default` (Speedup) |
| --- | ---: | ---: |
| `tomli_loads` | `0.475×` (`2.11×`) | `0.329×` (`3.04×`) |
| `mako` | `0.501×` (`2.00×`) | `0.384×` (`2.61×`) |
| `pyflate` | `0.565×` (`1.77×`) | `0.489×` (`2.05×`) |
| `hexiom` | `0.585×` (`1.71×`) | `0.453×` (`2.21×`) |
| `pprint_pformat` | `0.618×` (`1.62×`) | `0.389×` (`2.57×`) |
| `html5lib` | `0.643×` (`1.56×`) | `0.480×` (`2.08×`) |
| `chameleon` | `0.731×` (`1.37×`) | `0.532×` (`1.88×`) |
| `dulwich_log` | `0.783×` (`1.28×`) | `0.600×` (`1.67×`) |

### Real-World Containerized Ecosystem Suite (8 Fair ~2–3s Apps vs CPython 3.15.1)

Compared on quiet CPU 15 (2 interleaved repeats × `warmup=2, iters=3`, 8/8 SHA-256 byte-identical, pure-C OpenBLAS/SQLite/`libxml2`/PyArrow parity within 1.6%, single-threaded) against **official Upstream CPython 3.15.1** (`Clang 23.1.3 + tail-call + Full-LTO + PGO + BOLT + mimalloc`). See [ports/benchmarks/README.md](ports/benchmarks/README.md).

- **8-App Geomean**: **`1.188×` (`1.19×` faster, `TRACE=on`) / `1.186×` (`1.19×`, `TRACE=off`) — 8 / 8 beat CPython 3.15.1** (`graph_config_policy` **`1.34×`** [with `networkx` **`1.61×`**!], `api_json_validation` **`1.32×`**, `async_greenlet_broker` **`1.20×`** [with `asyncio` **`1.39×`** & `greenlet` **`1.05×`**], `template_doc_render` **`1.20×`** [with `jinja2` **`1.85×`**!], `orm_sqlite_analytics` **`1.14×`**, `etl_parquet_pipeline` **`1.13×`**, `nlp_text_protobuf` **`1.12×`**, `ml_tabular_workflow` **`1.09×`** [with `feature_engineering` **`1.48×`**]).
- **All 11 Pure-Python Stages Geomean**: **`1.403×` (`1.40×` faster)** (**`1.365×`** on the 10 `python_*` stages; up to **`1.89×`** on `ml_tabular_workflow.python_eval_calibration`, **`1.85×`** on `jinja2_template_render`, **`1.75×`** on `api_json_validation.python_business_rules`, **`1.61×`** on `python_networkx_dag_analysis`, **`1.48×`** on `python_feature_engineering`).
- **Pure JIT Showcase Aside (5 Compute Kernels vs CPython 3.15.1, 5/5 SHA-256 match)**: **`2.69×` geomean** (`bytecode_vm_and_expr_eval` **`4.33×`**, `numpy_seam_carving` **`4.04×`**, `fixed_key_dict_marshal` **`2.78×`** w/ `−93 MB` RSS, `raytrace_spheres_vec3` **`1.79×`**, `astar_grid_pathfinding` **`1.63×`**). See [ports/benchmarks/jit_showcase/README.md](ports/benchmarks/jit_showcase/README.md).

### Real-World Workload: Zephyr Shuffle (`ports-zephyr-pgo-venv` vs CPython 3.12)

| Benchmark | PyJIT (Clang BOLT) | CPython 3.12 | Speedup |
| --- | ---: | ---: | ---: |
| Zephyr Shuffle `4×50k` | **`2.65 s` best / `2.80–3.24 s` med** | `3.84 s` med | **`1.19–1.37×` faster** |
| Zephyr Shuffle `8×50k` | **`5.87–5.92 s`** | `7.48 s` | **`1.26×` faster** |
| Cold `import zephyr` | **`21.65 ms`** | — | — |

## Verification Health

| Gate | Status |
| --- | --- |
| **`PYTHONMALLOC=debug` test suites (`tj95-assert`)** | **395 / 395 runnable suites PASS** (29,855+ tests, 0 failures; 1 `test_dtrace` skipped) |
| **`PYTHON_JIT=always` stress & THP safety suites** | **15 / 15 suites PASS** (305 tests, 0 failures) |
| **4-config stdlib sweep (`assert`, `release`, `clang`, `bolt`)** | **117 / 117 stdlib modules PASS** across all 4 configs |
| **Static lint (`pyjit/tools/lint_static.py --strict`)** | **39 / 39 rules = 0 findings** (`<4s`) |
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
