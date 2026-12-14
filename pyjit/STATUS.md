# Project Status

Single source of truth for the current local golden, verified benchmark performance, test/lint
health, ecosystem port readiness, and active limits. Sealed historical evaluation archives live
under [results/](results/) (e.g., [results/iter13_16app_eval/README.md](results/iter13_16app_eval/README.md)).

## Current Golden

| Field | Value |
| --- | --- |
| **Commit** | `8d1808e73e8` |
| **Local tag** | `pyjit-golden-20261213-iter20` |
| **Branches** | `pyjit/tj95`, local `pyjit/golden` (local-only tagging policy; no `git push`) |
| **Supported profile** | Linux x86-64, GIL enabled (`Py_GIL_DISABLED` and 32-bit unsupported) |

## Verified Performance

All 16-app ratios are candidate wall time over immutable upstream `baseline-default` on quiet
CPU 15 (`bench.slice`, interleaved rounds; `< 1.00×` is faster; 14 baseline-comparable apps across
the 16-app suite).

### 16-App Real-World Suite (`PYTHON_JIT=on PYTHON_TRACE=on`)

| Build / Baseline | ALL 16 | Core 8 | Other 8 | Beats Baseline |
| --- | ---: | ---: | ---: | ---: |
| **Clang 21 ThinLTO + PGO** vs **`main-pgo`** (CPy 3.16, Clang 21+ThinLTO+PGO+tail-call, all 16) | **`0.7485×`** (`1.34×` faster) | **`0.7042×`** (`1.42×`) | **`0.7955×`** (`1.26×`) | **14 / 16** |
| **Clang 21 ThinLTO + PGO** vs `baseline-default` (14 comparable) | **`0.5571×`** (`1.80×` faster, record) | **`0.5185×`** (`1.93×`) | **`0.5986×`** (`1.67×`, record) | **14 / 14** |
| **GCC 15.2 `-O3`** vs `baseline-default` (14 comparable) | **`0.6306×`** (`1.59×` faster, record) | **`0.5876×`** (`1.70×`) | **`0.6767×`** (`1.48×`, record) | **14 / 14** |

Representative Clang 21 ThinLTO+PGO per-app ratios (`TRACE=on` vs `main-pgo` / `baseline-default`):

| App | vs `main-pgo` (Speedup) | vs `baseline-default` (Speedup) |
| --- | ---: | ---: |
| `tomli_loads` | `0.455×` (`2.20×`) | `0.341×` (`2.93×`) |
| `mako` | `0.488×` (`2.05×`) | `0.391×` (`2.56×`) |
| `hexiom` | `0.586×` (`1.71×`) | `0.478×` (`2.09×`) |
| `pprint_pformat` | `0.612×` (`1.63×`) | `0.412×` (`2.43×`) |
| `pyflate` | `0.619×` (`1.62×`) | `0.535×` (`1.87×`) |
| `html5lib` | `0.710×` (`1.41×`) | `0.595×` (`1.68×`) |
| `bpe_tokeniser` | `0.786×` (`1.27×`) | `0.608×` (`1.64×`) |
| `sqlglot_optimize` | `0.821×` (`1.22×`) | `0.560×` (`1.79×`) |

### Real-World Containerized Ecosystem Suite (8 Apps vs CPython 3.15.1)

Compared on quiet CPU 15 (3 interleaved repeats, 8/8 SHA-256 byte-identical) against **official Upstream CPython 3.15.1** (`Clang 23.1.3 + tail-call + Full-LTO + PGO + BOLT + mimalloc`). See [ports/benchmarks/README.md](ports/benchmarks/README.md).

- **8-App Geomean**: **`1.00×`** (`1.0006×` `TRACE=on`, `1.0021×` `TRACE=off`) — parity with shipping CPython 3.15.1 BOLT+Full-LTO+tail-call (`api_json_validation` **`1.17×`**, `etl_parquet_pipeline` **`1.14×`**, `nlp_text_protobuf` **`1.02×`**, `graph_config_policy` **`0.99×–1.00×`**, `template_doc_render` **`0.98×`**).
- **10 Pure-Python Stages Geomean**: **`1.17×` faster** (up to **`2.25×`** on `ml_tabular_workflow.python_eval_calibration` and **`1.43×`** on `api_json_validation.python_business_rules`).

### Real-World Workload: Zephyr Shuffle (`ports-zephyr-pgo-venv` vs CPython 3.12)

| Benchmark | PyJIT (Clang PGO) | CPython 3.12 | Speedup |
| --- | ---: | ---: | ---: |
| Zephyr Shuffle `4×50k` | **`2.88 s` best / `2.94 s` med** | `3.84 s` med | **`1.31×` faster** |
| Zephyr Shuffle `8×50k` | **`5.87–5.92 s`** | `7.48 s` | **`1.26×` faster** |
| Cold `import zephyr` | **`21.65 ms`** | — | — |

## Verification Health

| Gate | Status |
| --- | --- |
| **`PYTHONMALLOC=debug` test suites (`tj95-assert`)** | **72 / 72 suites PASS** (4,203 tests, 0 failures) |
| **4-config stdlib sweep (`assert`, `release`, `clang`, `pgo`)** | **117 / 117 stdlib modules PASS** across all 4 configs |
| **Static lint (`pyjit/tools/lint_static.py --strict`)** | **25 / 25 rules = 0 findings** (`<4s`) |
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
