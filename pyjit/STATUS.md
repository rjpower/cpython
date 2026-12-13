# Project Status

Single source of truth for the current local golden, verified benchmark performance, test/lint
health, ecosystem port readiness, and active limits. Sealed historical evaluation archives live
under [results/](results/) (e.g., [results/iter13_16app_eval/README.md](results/iter13_16app_eval/README.md)).

## Current Golden

| Field | Value |
| --- | --- |
| **Commit** | `6a6a4fe37f1` |
| **Local tag** | `pyjit-golden-20261212-iter19` |
| **Branches** | `pyjit/tj95`, local `pyjit/golden` (local-only tagging policy; no `git push`) |
| **Supported profile** | Linux x86-64, GIL enabled (`Py_GIL_DISABLED` and 32-bit unsupported) |

## Verified Performance

All 16-app ratios are candidate wall time over immutable upstream `baseline-default` on quiet
CPU 15 (`bench.slice`, interleaved rounds; `< 1.00×` is faster; 14 baseline-comparable apps across
the 16-app suite).

### 16-App Real-World Suite (`PYTHON_JIT=on PYTHON_TRACE=on`)

| Build | ALL 16 | Core 8 | Other 8 | Beats Upstream |
| --- | ---: | ---: | ---: | ---: |
| **Clang 21 ThinLTO + PGO** (`tj95-pgo-prefix`) | **`0.5680×`** (`1.76×` faster) | **`0.5236×–0.5344×`** (`1.87–1.91×`) | **`0.6036×`** (`1.66×`, all-time best) | **14 / 14** |
| **GCC 15.2 `-O3`** (`tj95-release`) | **`0.6412×`** (`1.56×` faster) | **`0.5928×`** (`1.69×`) | **`0.6935×`** (`1.44×`) | **14 / 14** |

Representative Clang 21 ThinLTO+PGO per-app ratios (`TRACE=on` vs `baseline-default`):

| App | Ratio vs Upstream | Speedup |
| --- | ---: | ---: |
| `tomli_loads` | `0.345×` | `2.90×` |
| `pprint_pformat` | `0.414×` | `2.42×` |
| `hexiom` | `0.489×` | `2.04×` |
| `django_template` | `0.520×–0.523×` | `1.91–1.92×` |
| `sqlglot_optimize` | `0.571×` | `1.75×` |
| `html5lib` | `0.577×–0.591×` | `1.69–1.73×` |
| `bpe_tokeniser` | `0.625×` | `1.60×` |
| `docutils` | `0.742×` | `1.35×` |

### Real-World Workload: Zephyr Shuffle (`ports-zephyr-pgo-venv` vs CPython 3.12)

| Benchmark | PyJIT (Clang PGO) | CPython 3.12 | Speedup |
| --- | ---: | ---: | ---: |
| Zephyr Shuffle `4×50k` | **`2.90–2.99 s`** | `3.89 s` | **`1.30×` faster** |
| Zephyr Shuffle `8×50k` | **`5.87–5.92 s`** | `7.48 s` | **`1.26×` faster** |
| Cold `import zephyr` | **`21.65 ms`** | — | — |

## Verification Health

| Gate | Status |
| --- | --- |
| **`PYTHONMALLOC=debug` test suites (`tj95-assert`)** | **71 / 71 suites PASS** (3,493 tests, 0 failures) |
| **4-config stdlib sweep (`assert`, `release`, `clang`, `pgo`)** | **117 / 117 stdlib modules PASS** across all 4 configs |
| **Static lint (`pyjit/tools/lint_static.py --strict`)** | **25 / 25 rules = 0 findings** (`<2s`) |
| **Header dependency check (`Tools/build/check_header_deps.py`)** | **Exit 0** (0 missing Makefile header prerequisites) |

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
