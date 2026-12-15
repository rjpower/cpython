# Project Status

Single source of truth for the current local golden, verified benchmark performance, test/lint
health, ecosystem port readiness, and active limits. Sealed historical evaluation archives live
under [results/](results/) (e.g., [results/iter13_16app_eval/README.md](results/iter13_16app_eval/README.md)).

## Current Golden

| Field | Value |
| --- | --- |
| **Commit** | `a9e25e78aa9` |
| **Local tag** | `pyjit-golden-20261215-iter27` |
| **Branches** | `pyjit/tj95`, local `pyjit/golden` (local-only tagging policy; no `git push`) |
| **Supported profile** | Linux x86-64 JIT (`manylinux_2_34` portable release proven); Linux AArch64 Tier 1 interpreter verified (`qemu-aarch64`), Darwin OS platform layer isolated (`GIL` enabled; `Py_GIL_DISABLED` & 32-bit unsupported) |

## Verified Performance

All 16-app ratios are candidate wall time over immutable upstream `baseline-default` on quiet
CPU 15 (`bench.slice`, interleaved rounds; `< 1.00×` is faster; 14 baseline-comparable apps across
the 16-app suite).

### 16-App Real-World Suite (`PYTHON_JIT=on PYTHON_TRACE=on`)

| Build / Baseline | ALL 16 | Core 8 | Other 8 | Beats Baseline |
| --- | ---: | ---: | ---: | ---: |
| **Clang 21 Full-LTO + PGO + BOLT (`-hugify`, `TRACE=off` / `on`)** vs **`main-bolt`** (identical CPy 3.16 BOLT+tail-call, all 16) | **`0.7316×`** (`1.37×`, record) / **`0.7377×`** (`1.36×`) | **`0.7041×`** (`1.42×`) / `0.7106×` | **`0.7602×`** (`1.32×`, record) / `0.7658×` | **14 / 16** |
| **Clang 21 Full-LTO + PGO + BOLT (`-hugify`, `TRACE=off` / `on`)** vs `baseline-default` (14 comparable) | **`0.5107×`** (`1.96×`, record) / **`0.5157×`** (`1.94×`) | **`0.4685×`** (`2.13×`, record) | **`0.5567×`** (`1.80×`, record) | **14 / 14** |
| **GCC 15.2 `-O3` (`TRACE=on`)** vs `baseline-default` (14 comparable) | **`0.6035×`** (`1.66×` faster, record) | **`0.5698×`** (`1.76×`, record) | **`0.6393×`** (`1.56×`, record) | **14 / 14** |

Representative Clang 21 Full-LTO+PGO+BOLT per-app ratios (`TRACE=on` vs `main-bolt` / `baseline-default`):

| App | vs `main-bolt` (Speedup) | vs `baseline-default` (Speedup) |
| --- | ---: | ---: |
| `tomli_loads` | `0.491×` (`2.04×`, `2.08×` `-Tr`) | `0.340×` (`2.94×`) |
| `hexiom` | `0.500×` (`2.00×`, `2.03×` `-Tr`) | `0.387×` (`2.58×`) |
| `pyflate` | `0.535×` (`1.87×`) | `0.464×` (`2.16×`) |
| `mako` | `0.544×` (`1.84×`) | `0.417×` (`2.40×`) |
| `pprint_pformat` | `0.633×` (`1.58×`, `1.64×` `-Tr`) | `0.399×` (`2.51×`) |
| `html5lib` | `0.634×` (`1.58×`) | `0.474×` (`2.11×`) |
| `chameleon` | `0.741×` (`1.35×`) | `0.539×` (`1.86×`) |
| `bpe_tokeniser` | `0.764×` (`1.31×`, `1.32×` `-Tr`) | `0.576×` (`1.74×`) |

### Real-World Containerized Ecosystem Suite (8 Fair ~2–3s Apps vs CPython 3.15.1)

Compared on quiet CPU 15 (2 interleaved repeats × `warmup=2, iters=3`, 8/8 SHA-256 byte-identical, pure-C OpenBLAS/SQLite/`libxml2`/PyArrow parity within 1.6%, single-threaded) against **official Upstream CPython 3.15.1** (`Clang 23.1.3 + tail-call + Full-LTO + PGO + BOLT + mimalloc`). See [ports/benchmarks/README.md](ports/benchmarks/README.md).

- **8-App Geomean**: **`1.193×` (`1.19×` faster, `TRACE=on`, record) / `1.196×` (`1.20×`, `TRACE=off`, record) — 8 / 8 beat CPython 3.15.1** (`graph_config_policy` **`1.35×`** [with `networkx` **`1.69×`**!], `async_greenlet_broker` **`1.31×`** [with `asyncio` **`1.52×`** & `greenlet` **`1.15×`**!], `api_json_validation` **`1.30×`/`1.32×`**, `template_doc_render` **`1.18×`** [with `jinja2` **`1.84×`/`1.89×`**], `orm_sqlite_analytics` **`1.14×`/`1.15×`**, `ml_tabular_workflow` **`1.10×`** [with `eval_calibration` **`1.94×`** & `feature_engineering` **`1.56×`**], `etl_parquet_pipeline` **`1.10×`/`1.11×`**, `nlp_text_protobuf` **`1.09×`**).
- **All 11 Pure-Python Stages Geomean**: **`1.421×` (`+Tr`, record) / `1.426×` (`-Tr`, record)** (**`1.384×` / `1.387×`** on the 10 `python_*` stages; up to **`1.94×`** on `ml_tabular_workflow.python_eval_calibration`, **`1.89×`** on `jinja2_template_render` `-Tr`, **`1.73×`/`1.76×`** on `api_json_validation.python_business_rules`, **`1.69×`** on `python_networkx_dag_analysis`, **`1.56×`** on `python_feature_engineering`, **`1.52×`** on `python_asyncio_msgpack_broker`).
- **Pure JIT Showcase Aside (5 Compute Kernels vs CPython 3.15.1, 5/5 SHA-256 match)**: **`4.00×` (`+Tr`) / `4.01×` (`-Tr`) geomean (record!)** (`numpy_seam_carving` **`12.66×`/`12.61×`**, `bytecode_vm_and_expr_eval` **`4.32×`/`4.33×`**, `raytrace_spheres_vec3` **`3.43×`/`3.44×`**, `fixed_key_dict_marshal` **`2.79×`** w/ `−90 MB` RSS, `astar_grid_pathfinding` **`1.97×`/`1.98×`**). See [ports/benchmarks/jit_showcase/README.md](ports/benchmarks/jit_showcase/README.md).

### Real-World Workload: Zephyr Shuffle (`ports-zephyr-pgo-venv` vs CPython 3.12)

| Benchmark | PyJIT (Clang BOLT) | CPython 3.12 | Speedup |
| --- | ---: | ---: | ---: |
| Zephyr Shuffle `4×50k` | **`2.65 s` best / `2.80–3.24 s` med** | `3.84 s` med | **`1.19–1.37×` faster** |
| Zephyr Shuffle `8×50k` | **`5.87–5.92 s`** | `7.48 s` | **`1.26×` faster** |
| Cold `import zephyr` | **`21.65 ms`** | — | — |

## Verification Health

| Gate | Status |
| --- | --- |
| **`PYTHONMALLOC=debug` test suites (`tj95-assert`)** | **403 / 403 runnable suites PASS** (29,947 tests, 0 failures; 1 `test_dtrace` skipped) |
| **`PYTHON_JIT=always` stress & THP safety suites** | **25 / 25 suites PASS** (2,194 tests, 0 failures; incl. `test_asyncgen` & `test_iter27*`) |
| **4-config stdlib sweep (`assert`, `release`, `clang`, `bolt`)** | **117 / 117 stdlib modules PASS** across all 4 configs |
| **Static lint + IR verifier (`lint_static.py --strict` / `verify.c`)** | **42 / 42 static lint rules = 0 findings** (`<4s`) + unconditional IR **Verifier Rules 40–44** |
| **Cross-platform checks (`aarch64` / Darwin / `manylinux_2_34`)** | AArch64 `qemu-aarch64` **22/22 suites (3,197+ tests) PASS**; Darwin `arm64`/`x86_64` Clang **0 warnings**; `manylinux_2_34` (`95/95 ELFs <= GLIBC_2.34`) + 6 wheels PASS on stock **`ubuntu:22.04`** |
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
