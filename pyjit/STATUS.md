# Project Status

Single source of truth for the current local golden, verified benchmark performance, test/lint
health, ecosystem port readiness, and active limits. Sealed historical evaluation archives live
under [results/](results/) (e.g., [results/iter13_16app_eval/README.md](results/iter13_16app_eval/README.md)).

## Current Golden

| Field | Value |
| --- | --- |
| **Commit** | `6fe97d5c860` |
| **Local tag** | `pyjit-golden-20261216-iter28` |
| **Branches** | `pyjit/tj95`, local `pyjit/golden` (local-only tagging policy; no `git push`) |
| **Supported profile** | Linux x86-64 JIT (`manylinux_2_34` portable release proven); **AArch64 Method-JIT + Trace-JIT** (`_PY_JIT_SUPPORTED=1`, verified live under `qemu-aarch64`, Darwin `arm64-apple-macos14` clean via `Python/jit/core/platform/darwin.c`; GIL enabled, `Py_GIL_DISABLED` & 32-bit unsupported) |

## Verified Performance

All 16-app ratios are candidate wall time over immutable upstream `baseline-default` on quiet
CPU 15 (`bench.slice`, interleaved rounds; `< 1.00×` is faster; 14 baseline-comparable apps across
the 16-app suite).

### 16-App Real-World Suite (`PYTHON_JIT=on PYTHON_TRACE=on`)

| Build / Baseline | ALL 16 | Core 8 | Other 8 | Beats Baseline |
| --- | ---: | ---: | ---: | ---: |
| **Clang 21 Full-LTO + PGO + BOLT (`-hugify`, `TRACE=off` / `on`)** vs **`main-bolt`** (identical CPy 3.16 BOLT+tail-call, all 16) | **`0.7118×`** (`1.40×`, record) / **`0.7259×`** (`1.38×`, record) | **`0.7047×`** (`1.42×`) / **`0.6961×`** (`1.44×`, record) | **`0.7190×`** (`1.39×`, record) / **`0.7568×`** (`1.32×`) | **15 / 16** (`-Tr`) / **14 / 16** (`+Tr`) |
| **Clang 21 Full-LTO + PGO + BOLT (`-hugify`, `TRACE=off` / `on`)** vs `baseline-default` (14 comparable) | **`0.4947×`** (`2.02×`, record!) / **`0.5057×`** (`1.98×`, record) | **`0.4675×`** (`2.14×`, record) | **`0.5250×`** (`1.90×`, record) | **14 / 14** |
| **GCC 15.2 `-O3` (`TRACE=on`)** vs `baseline-default` (14 comparable) | **`0.6044×`** (`1.65×` faster) | **`0.5716×`** (`1.75×`) | **`0.6391×`** (`1.56×`, record) | **14 / 14** |

Representative Clang 21 Full-LTO+PGO+BOLT per-app ratios (`TRACE=off` / `on` vs `main-bolt` / `baseline-default`):

| App | vs `main-bolt` (Speedup `-Tr` / `+Tr`) | vs `baseline-default` (Speedup `+Tr`) |
| --- | ---: | ---: |
| `tomli_loads` | `0.471×` (`2.12×`) / `0.472×` (`2.12×`) | `0.328×` (`3.05×`) |
| `hexiom` | `0.504×` (`1.98×`) / `0.491×` (`2.04×`) | `0.380×` (`2.63×`) |
| `bpe_tokeniser` | **`0.503×` (`1.99×`)** / `0.765×` (`1.31×`) | `0.575×` (`1.74×`, `2.64×` `-Tr`) |
| `mako` | `0.571×` (`1.75×`) / `0.518×` (`1.93×`) | `0.397×` (`2.52×`) |
| `pyflate` | `0.558×` (`1.79×`) / `0.551×` (`1.81×`) | `0.478×` (`2.09×`) |
| `pprint_pformat` | `0.593×` (`1.69×`) / `0.583×` (`1.71×`) | `0.367×` (`2.72×`) |
| `html5lib` | `0.667×` (`1.50×`) / `0.677×` (`1.48×`) | `0.506×` (`1.98×`) |
| `chameleon` | `0.716×` (`1.40×`) / `0.717×` (`1.39×`) | `0.522×` (`1.92×`) |

### Real-World Containerized Ecosystem Suite (8 Fair ~2–3s Apps vs CPython 3.15.1)

Compared on quiet CPU 15 (2 interleaved repeats × `warmup=2, iters=3`, 8/8 SHA-256 byte-identical, pure-C OpenBLAS/SQLite/`libxml2`/PyArrow parity within 1.6%, single-threaded) against **official Upstream CPython 3.15.1** (`Clang 23.1.3 + tail-call + Full-LTO + PGO + BOLT + mimalloc`). See [ports/benchmarks/README.md](ports/benchmarks/README.md).

- **8-App Geomean**: **`1.216×` (`TRACE=off`, record) / `1.212×` (`TRACE=on`, record) — 8 / 8 beat CPython 3.15.1** (`graph_config_policy` **`1.44×`** [with `networkx` **`1.74×`** & `policy_slo_eval` **`1.49×`**!], `async_greenlet_broker` **`1.30×`** [with `asyncio` **`1.53×`** & `greenlet` **`1.13×`**], `api_json_validation` **`1.32×`/`1.30×`**, `template_doc_render` **`1.21×`/`1.20×`** [with `jinja2` **`1.87×`/`1.85×`**], `orm_sqlite_analytics` **`1.16×`/`1.15×`**, `etl_parquet_pipeline` **`1.13×`/`1.11×`**, `nlp_text_protobuf` **`1.13×`/`1.12×`**, `ml_tabular_workflow` **`1.12×`/`1.10×`** [with `eval_calibration` **`2.72×`** `-Tr` & `feature_engineering` **`1.60×`**]).
- **All 11 Pure-Python Stages Geomean**: **`1.538×` (`-Tr`, record!) / `1.488×` (`+Tr`, record)** (**`1.508×` / `1.456×`** on the 10 `python_*` stages; up to **`2.72×`** on `ml_tabular_workflow.python_eval_calibration` `-Tr`, **`1.87×`** on `jinja2_template_render`, **`1.80×`** on `api_json_validation.python_business_rules`, **`1.74×`** on `python_networkx_dag_analysis`, **`1.60×`** on `python_feature_engineering`, **`1.53×`** on `python_asyncio_msgpack_broker`, **`1.49×`** on `python_policy_slo_eval`).
- **Pure JIT Showcase Aside (5 Compute Kernels vs CPython 3.15.1, 5/5 SHA-256 match)**: **`4.19×` (`-Tr`) / `4.15×` (`+Tr`) geomean (record!)** (`numpy_seam_carving` **`13.28×`/`13.06×`**, `bytecode_vm_and_expr_eval` **`4.97×`/`4.83×`**, `raytrace_spheres_vec3` **`3.61×`/`3.64×`**, `fixed_key_dict_marshal` **`2.76×`** w/ `−90 MB` RSS, `astar_grid_pathfinding` **`1.98×`/`1.99×`**). See [ports/benchmarks/jit_showcase/README.md](ports/benchmarks/jit_showcase/README.md).

### Real-World Workload: Zephyr Shuffle (`ports-zephyr-pgo-venv` vs CPython 3.12)

| Benchmark | PyJIT (Clang BOLT) | CPython 3.12 | Speedup |
| --- | ---: | ---: | ---: |
| Zephyr Shuffle `4×50k` | **`2.65 s` best / `2.80–3.24 s` med** | `3.84 s` med | **`1.19–1.37×` faster** |
| Zephyr Shuffle `8×50k` | **`5.87–5.92 s`** | `7.48 s` | **`1.26×` faster** |
| Cold `import zephyr` | **`21.65 ms`** | — | — |

## Verification Health

| Gate | Status |
| --- | --- |
| **`PYTHONMALLOC=debug` test suites (`tj95-assert`)** | **407 / 407 runnable suites PASS** (29,995 tests, 0 failures; 1 `test_dtrace` skipped) |
| **`PYTHON_JIT=always` stress & THP safety suites** | **30 / 30 suites PASS** (1,991 tests, 0 failures; incl. `test_asyncgen` & `test_iter28*`) |
| **4-config stdlib sweep (`assert`, `release`, `clang`, `bolt`)** | **117 / 117 stdlib modules PASS** across all 4 configs |
| **Static lint + IR verifier (`lint_static.py --strict` / `verify.c`)** | **47 / 47 static lint rules = 0 findings** (`<4s`) + unconditional IR **Verifier Rules 40–49** |
| **Cross-platform checks (`aarch64` / Darwin / `manylinux_2_34`)** | **AArch64 live Method-JIT + Trace-JIT under `qemu-aarch64`**: `test_method_jit` 78/78, `test_trace_abi` 22/22, `test_trace_backend` ALL PASS (incl. 30/30 `exits` & `deopt`), 11/11 core suites PASS; Darwin `arm64-apple-macos14` `clang-21 -Werror`: **8/8 TUs + `codegen.c` 0 warnings**; **`manylinux_2_34`** (`95/95 ELFs <= GLIBC_2.34`) + **65/65 wheels (incl. `torch 2.12.1`)** staged in R2 (`309.58 MiB`) & verified on stock **`ubuntu:22.04`** |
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
