# Project Status

Single source of truth for the current local golden, verified benchmark performance, test/lint
health, ecosystem port readiness, and active limits. Sealed historical evaluation archives live
under [results/](results/) (e.g., [results/iter13_16app_eval/README.md](results/iter13_16app_eval/README.md)).

## Current Golden

| Field | Value |
| --- | --- |
| **Commit** | `2009497d34e` |
| **Local tag** | `pyjit-golden-20261221-iter47` |
| **Branches** | `pyjit/tj95`, local `pyjit/golden` (local-only tagging policy; no `git push`) |
| **Live distribution & site** | **`https://pyjit.rjp.io`** — Site v4.3 (Cloudflare Workers Static Assets, all **150** benchmarks indexed against unified local CPython 3.16 `main-bolt` `3a440b65695`, **150/150** static Python source links, fresh `iter47` schema-v4 Method+Trace SSA IR & x86-64 disassembly: `143 captured`, `7 no_compiled_units`, `0 failed`) + R2 PEP 503/691 mirror (**71/71** `manylinux_2_34` wheels incl. `coverage==7.3.2` + standalone runtime tarball bound to `2009497d34`, Worker `c831d026-3b4f-48bc-9531-f8739f1fe19a`) |
| **Supported profile** | Linux x86-64 JIT (`manylinux_2_34` portable release live); **AArch64 Method-JIT + Trace-JIT** (`_PY_JIT_SUPPORTED=1`, verified live under `qemu-aarch64`, Darwin `arm64-apple-macos14` clean via `Python/jit/core/platform/darwin.c`; GIL enabled, `Py_GIL_DISABLED` & 32-bit unsupported) |

## Verified Performance

All four benchmark suites are measured sequentially on quiet CPU 15 (`taskset -c 15` / `--cpuset-cpus=15`, `bench.slice`) against the **unified local upstream CPython 3.16 `main-bolt` (`3a440b65695`)** baseline built with identical Clang Full-LTO + PGO + BOLT flags (plus immutable `baseline-default` GCC for 14 comparable apps in the 16-app suite).

### Full `pyperformance` 1.14.0 Suite (121 Matched Benchmarks vs `main-bolt`)

Same-baseline apples-to-apples comparison on quiet CPU 15 (`PYTHONHASHSEED=0`, Clang Full-LTO + PGO + BOLT `-hugify`, `PYTHON_JIT=on PYTHON_TRACE=on`) against local CPython 3.16 `main-bolt` (`3a440b65695`):

- **Geomean (121/122 matched)**: **`1.3831×` (`1.38×`; `1.3886×` excl. `coverage`)** — **87 significant wins / 2 ties / 32 significant losses** (`29` >= `1.5×`, `19` >= `2.0×`, `10` >= `3.0×`).
- **Top wins**: `scimark_lu` **`80.91×`** (all-time record, first >80×!), `spectral_norm` **`18.68×`**, `scimark_fft` **`14.18×`**, `scimark_sparse_mat_mult` **`11.40×`**, `scimark_sor` **`11.34×`**, `logging_silent` **`9.53×`** (+132.4% vs I46!), `crypto_pyaes` **`5.04×`**, `nbody` **`4.67×`**, `float` **`3.75×`**, `richards` **`3.11×`**, `richards_super` **`2.62×`**, `scimark_monte_carlo` **`2.25×`**.
- **Iter 47 highlights**: Mini-MLIR op legality/traits/effects table (47C), unified `JitRewriteSink` atomic rewriter (47D), `special*.c` `lower/`+`runtime/` decomposition across x86-64/AArch64 (47E), and observer-fence / `+Tr` tax elision / tail-gating (47A–47B) lifted `logging_silent` to **`9.53×`**, `coroutines` to **`1.86×`** (+16.4%), `html5lib` to **`1.51×`** (+7.9%), `regex_compile` to **`1.36×`** (+8.4%), `k_core` to **`1.33×`** (+3.8%), and `coverage` holds **`0.86×`** (native `CTracer`).

### 16-App Real-World Suite (`PYTHON_JIT=on PYTHON_TRACE=on`)

| Build / Baseline | ALL 16 | Core 8 | Other 8 | Beats Baseline |
| --- | ---: | ---: | ---: | ---: |
| **Clang 21 Full-LTO + PGO + BOLT (`-hugify`, `TRACE=on`)** vs **`main-bolt`** (`3a440b65695`, all 16) | **`0.7395×`** (**`1.35×`**) | **`0.7171×`** (**`1.39×`**) | **`0.7626×`** (**`1.31×`**) | **13 / 16** |
| **Clang 21 Full-LTO + PGO + BOLT (`-hugify`, `TRACE=on`)** vs `baseline-default` (14 comparable) | **`0.5105×`** (**`1.96×`**) | — | — | **14 / 14** |

Representative Clang 21 Full-LTO+PGO+BOLT per-app speedups (`TRACE=on` vs `main-bolt` / `baseline-default`):

| App | vs `main-bolt` (`+Tr`) | vs `baseline-default` (`+Tr`) |
| --- | ---: | ---: |
| `bpe_tokeniser` | **`2.14×`** | **`2.83×`** |
| `tomli_loads` | **`2.06×`** | **`2.97×`** |
| `mako` | **`1.97×`** | **`2.58×`** |
| `hexiom` | **`1.95×`** | **`2.51×`** |
| `pprint_pformat` | **`1.73×`** | **`2.74×`** |
| `pyflate` | **`1.67×`** | **`1.93×`** |
| `html5lib` | **`1.48×`** | **`1.98×`** |
| `chameleon` | **`1.29×`** | **`1.78×`** |

### Real-World Containerized Ecosystem Suite (8 Fair ~2–3s Apps vs Local `main-bolt`)

Compared on quiet CPU 15 (`--cpuset-cpus=15`, `--repeats 3`, **8/8 SHA-256 byte-identical**, single-threaded) against **unified local CPython 3.16 `main-bolt` (`3a440b65695`)**. See [ports/benchmarks/README.md](ports/benchmarks/README.md).

- **8-App Geomean**: **`1.2058×` (`1.21×`, `TRACE=on`) / `1.2061×` (`TRACE=off`) — 8 / 8 beat `main-bolt`** (`graph_config_policy` **`1.42×`**, `api_json_validation` **`1.35×`**, `async_greenlet_broker` **`1.31×`**, `template_doc_render` **`1.18×`**, `nlp_text_protobuf` **`1.14×`**, `etl_parquet_pipeline` **`1.13×`**, `ml_tabular_workflow` **`1.11×`**, `orm_sqlite_analytics` **`1.06×`**).
- **Pure-Python Stages Geomean (`10 python_*` stages)**: **`1.4909×` (`1.49×`, `+Tr`) / `1.4743×` (`-Tr`)** (**`1.49×`** across all 11 Python + Jinja2 stages).
- **Pure JIT Showcase (5 Compute Kernels vs Local `main-bolt`, 5/5 SHA-256 match)**: **`5.4997×` (`5.50×`, `+Tr`, all-time record; `+Tr` beats `-Tr` by +1.36%) / `5.4261×` (`5.43×`, `-Tr`) geomean** (`numpy_seam_carving` **`15.06×`/`14.79×`**, `bytecode_vm_and_expr_eval` **`8.17×`/`7.93×`** [+19.8% vs I46], `raytrace_spheres_vec3` **`3.94×`/`3.94×`**, `astar_grid_pathfinding` **`3.38×`/`3.40×`**, `fixed_key_dict_marshal` **`3.08×`/`2.99×`** w/ `−98.4 MB` RSS). See [ports/benchmarks/jit_showcase/README.md](ports/benchmarks/jit_showcase/README.md).

### Real-World Workload: Zephyr Shuffle (`ports-zephyr-pgo-venv` vs CPython 3.12)

| Benchmark | PyJIT (Clang BOLT) | CPython 3.12 | Speedup |
| --- | ---: | ---: | ---: |
| Zephyr Shuffle `4×50k` | **`2.65 s` best / `2.80–3.24 s` med** | `3.84 s` med | **`1.19–1.37×` faster** |
| Zephyr Shuffle `8×50k` | **`5.87–5.92 s`** | `7.48 s` | **`1.26×` faster** |
| Cold `import zephyr` | **`21.65 ms`** | — | — |

## Verification Health

| Gate | Status |
| --- | --- |
| **`PYTHONMALLOC=debug` test suites (`tj95-assert`)** | **411 / 411 runnable suites PASS** (30,034 tests, 0 failures; 1 `test_dtrace` skipped) |
| **`PYTHON_JIT=always` stress & THP safety suites** | **34 / 34 suites PASS** (2,030 tests, 0 failures; incl. `test_asyncgen` & `test_iter29*`) |
| **4-config stdlib sweep (`assert`, `release`, `clang`, `bolt`)** | **117 / 117 stdlib modules PASS** across all 4 configs |
| **Static lint + IR verifier + style (`lint_static.py --strict` / `STYLE.md` v2 / `verify.c`)** | **86 / 86 static lint rules = 0 findings** (incl. Method-JIT pass pit-of-success rules & Rules 76/79/80 self-standing comments) + machine-checkable divergence contract ([DIVERGENCES.md](DIVERGENCES.md)) + unconditional IR **Verifier Rules V1–V66** |
| **Cross-platform checks (`aarch64` / Darwin / `manylinux_2_34` live)** | **AArch64 live Method-JIT + Trace-JIT under `qemu-aarch64`**: `test_method_jit` 78/78, `test_trace_abi` 22/22, `test_trace_backend` ALL PASS (incl. 30/30 `exits` & `deopt`), 11/11 core suites PASS; Darwin `arm64-apple-macos14` `clang-21 -Werror`: **11/11 TUs 0 warnings** (assert + release); **`manylinux_2_34`** (`23.26 MiB`, `95/95 ELFs <= GLIBC_2.34`, Clang 22.1.8 Full-LTO + PGO + BOLT built on Iris) + **71/71 wheels (`610/610 ELFs <= GLIBC_2.34`, `705/705` total ELFs, incl. `coverage==7.3.2` CTracer)** bound to `2009497d34` synced live to **`https://pyjit.rjp.io`** (`457.73 MiB`, Site v4.3, Worker `c831d026-3b4f-48bc-9531-f8739f1fe19a`) & verified offline on stock **`ubuntu:22.04`** (`165` stdlib + 28 flagship wheels + `coverage-7.3.2` CTracer; see [release/LAUNCH_CHECKLIST.md](release/LAUNCH_CHECKLIST.md)) |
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
