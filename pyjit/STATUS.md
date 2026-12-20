# Project Status

Single source of truth for the current local golden, verified benchmark performance, test/lint
health, ecosystem port readiness, and active limits. Sealed historical evaluation archives live
under [results/](results/) (e.g., [results/iter13_16app_eval/README.md](results/iter13_16app_eval/README.md)).

## Current Golden

| Field | Value |
| --- | --- |
| **Commit** | `45b8fd13da6` |
| **Local tag** | `pyjit-golden-20261220-iter44` |
| **Branches** | `pyjit/tj95`, local `pyjit/golden` (local-only tagging policy; no `git push`) |
| **Live distribution & site** | **`https://pyjit.rjp.io`** — Site v4.2 (Cloudflare Workers Static Assets, all **150** benchmarks indexed with fresh `iter44` schema-v4 Method+Trace SSA IR, steady-state `loop` depth, split `rc_checks`/`counter_ops` & `frame_slot`/`frame_hdr` counts, mapped Python source lines, and x86-64 disassembly: `143 captured`, `7 no_compiled_units`, `0 failed`) + R2 PEP 503/691 mirror (`70/70` `manylinux_2_34` wheels + standalone runtime tarball bound to `45b8fd13da6`) |
| **Supported profile** | Linux x86-64 JIT (`manylinux_2_34` portable release live); **AArch64 Method-JIT + Trace-JIT** (`_PY_JIT_SUPPORTED=1`, verified live under `qemu-aarch64`, Darwin `arm64-apple-macos14` clean via `Python/jit/core/platform/darwin.c`; GIL enabled, `Py_GIL_DISABLED` & 32-bit unsupported) |

## Verified Performance

All 16-app ratios are candidate wall time over immutable upstream `baseline-default` on quiet
CPU 15 (`bench.slice`, interleaved rounds; `< 1.00×` is faster; 14 baseline-comparable apps across
the 16-app suite).

### Full `pyperformance` 1.14.0 Suite (121 Matched Benchmarks vs `main-bolt`)

Same-baseline apples-to-apples comparison on quiet CPU 15 (`PYTHONHASHSEED=0`, Clang Full-LTO + PGO + BOLT `-hugify`, `PYTHON_JIT=on PYTHON_TRACE=on`) against upstream CPython 3.16 `main-bolt` (`3a440b65695`, identical Clang Full-LTO + PGO + BOLT):

- **Geomean (121/122 matched)**: **`1.3525×` (`1.35×`, new record! `1.3777×` / `1.38×` excl. unported `coverage`)** — **86 faster / 0 tie / 35 slower** (`28` >= `1.5×`, `19` >= `2.0×`).
- **Top wins**: `scimark_lu` **`73.84×`** (new record!), `spectral_norm` **`18.68×`** (new record, up from `17.65×`), `scimark_fft` **`13.79×`** (up from `2.68×`), `scimark_sor` **`13.15×`**, `scimark_sparse_mat_mult` **`13.00×`** (up from `2.28×`), `crypto_pyaes` **`5.22×`**, `nbody` **`4.62×`**, `float` **`4.18×`**, `logging_silent` **`4.07×`**, `richards` **`3.13×`**, `richards_super` **`2.84×`**, `scimark_monte_carlo` **`2.59×`**.
- **Major recovery**: `unpack_sequence` holds **`1.39×`** (recovered from `0.16×` L1i blowout via compact unpack codegen + wide-unpack lifetime retirement).

### 16-App Real-World Suite (`PYTHON_JIT=on PYTHON_TRACE=on`)

| Build / Baseline | ALL 16 | Core 8 | Other 8 | Beats Baseline |
| --- | ---: | ---: | ---: | ---: |
| **Clang 21 Full-LTO + PGO + BOLT (`-hugify`, `TRACE=on` / `off`)** vs **`main-bolt`** (identical CPy 3.16 BOLT+tail-call, all 16) | **`0.7130×`** (`1.40×`) / **`0.7123×`** (`1.40×`) | **`0.7059×`** (`1.42×`) / **`0.7045×`** (`1.42×`) | **`0.7201×`** (`1.39×`) / **`0.7201×`** (`1.39×`) | **14 / 16** (`+Tr`) / **14 / 16** (`-Tr`) |
| **Clang 21 Full-LTO + PGO + BOLT (`-hugify`, `TRACE=on` / `off`)** vs `baseline-default` (14 comparable) | **`0.4900×`** (`2.04×`) / **`0.4895×`** (`2.04×`) | **`0.4676×`** (`2.14×`) / **`0.4667×`** (`2.14×`) | **`0.5135×`** (`1.95×`) / **`0.5134×`** (`1.95×`) | **14 / 14** |
| **GCC 15.2 `-O3` (`TRACE=on`)** vs `baseline-default` (14 comparable) | **`0.5943×`** (`1.68×` faster) | **`0.5782×`** (`1.73×`) | **`0.6109×`** (`1.64×`) | **13 / 14** |

Representative Clang 21 Full-LTO+PGO+BOLT per-app ratios (`TRACE=on` / `off` vs `main-bolt` / `baseline-default`):

| App | vs `main-bolt` (Speedup `+Tr` / `-Tr`) | vs `baseline-default` (Speedup `+Tr`) |
| --- | ---: | ---: |
| `bpe_tokeniser` | **`0.445×` (`2.25×`)** / **`0.449×` (`2.23×`)** | **`0.335×` (`2.98×`)** |
| `hexiom` | **`0.486×` (`2.06×`)** / **`0.469×` (`2.13×`)** | **`0.376×` (`2.66×`)** |
| `tomli_loads` | `0.488×` (`2.05×`) / `0.486×` (`2.06×`) | **`0.338×` (`2.95×`)** |
| `mako` | `0.505×` (`1.98×`) / `0.534×` (`1.87×`) | `0.387×` (`2.59×`) |
| `pyflate` | `0.516×` (`1.94×`) / `0.539×` (`1.86×`) | `0.446×` (`2.24×`) |
| `pprint_pformat` | `0.561×` (`1.78×`) / `0.567×` (`1.76×`) | `0.354×` (`2.83×`) |
| `html5lib` | `0.711×` (`1.41×`) / `0.713×` (`1.40×`) | `0.531×` (`1.88×`) |
| `chameleon` | `0.741×` (`1.35×`) / `0.705×` (`1.42×`) | `0.539×` (`1.86×`) |

### Real-World Containerized Ecosystem Suite (8 Fair ~2–3s Apps vs CPython 3.15.1)

Compared on quiet CPU 15 (2 interleaved repeats × `warmup=2, iters=3`, 8/8 SHA-256 byte-identical, pure-C OpenBLAS/SQLite/`libxml2`/PyArrow parity within 1.6%, single-threaded) against **official Upstream CPython 3.15.1** (`Clang 23.1.3 + tail-call + Full-LTO + PGO + BOLT + mimalloc`). See [ports/benchmarks/README.md](ports/benchmarks/README.md).

- **8-App Geomean**: **`1.2145×` (`TRACE=on`) / `1.2137×` (`TRACE=off`) — 8 / 8 beat CPython 3.15.1** (`graph_config_policy` **`1.42×`/`1.44×`** [with `networkx` **`1.72×`**], `async_greenlet_broker` **`1.33×`/`1.32×`**, `api_json_validation` **`1.32×`/`1.33×`** [with `business_rules` **`1.80×`**], `template_doc_render` **`1.18×`/`1.19×`** [with `jinja2` **`1.87×`**], `etl_parquet_pipeline` **`1.15×`/`1.11×`**, `orm_sqlite_analytics` **`1.13×`/`1.14×`**, `nlp_text_protobuf` **`1.12×`/`1.12×`**, `ml_tabular_workflow` **`1.10×`/`1.11×`** [with `eval_calibration` **`2.71×`** `+Tr`]).
- **All 11 Pure-Python Stages Geomean**: **`1.5429×` (`+Tr`) / `1.5403×` (`-Tr`)** (**`1.5134×` / `1.5063×`** on the 10 `python_*` stages; up to **`2.71×`** on `ml_tabular_workflow.python_eval_calibration`, **`1.87×`** on `jinja2_template_render`, **`1.80×`** on `api_json_validation.python_business_rules`, **`1.72×`** on `python_networkx_dag_analysis`).
- **Pure JIT Showcase Aside (5 Compute Kernels vs CPython 3.15.1, 5/5 SHA-256 match)**: **`5.2878×` (`5.29×`, `+Tr`, new record!) / `5.3661×` (`-Tr`) geomean** (`numpy_seam_carving` **`12.94×`/`12.90×`**, `bytecode_vm_and_expr_eval` **`7.42×`/`7.88×`** [up from `4.77×`!], `raytrace_spheres_vec3` **`4.06×`/`4.06×`**, `astar_grid_pathfinding` **`3.29×`/`3.27×`**, `fixed_key_dict_marshal` **`3.22×`/`3.29×`** w/ `−88.7 MB` RSS). See [ports/benchmarks/jit_showcase/README.md](ports/benchmarks/jit_showcase/README.md).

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
| **Static lint + IR verifier + style (`lint_static.py --strict` / `STYLE.md` v2 / `verify.c`)** | **83 / 83 static lint rules = 0 findings** (`~5.5s`, incl. Rules 76/79/80 self-standing comments) + [STYLE.md](STYLE.md) v2 self-standing comment compliance across all 6 PyJIT shards + unconditional IR **Verifier Rules V1–V66** |
| **Cross-platform checks (`aarch64` / Darwin / `manylinux_2_34` live)** | **AArch64 live Method-JIT + Trace-JIT under `qemu-aarch64`**: `test_method_jit` 78/78, `test_trace_abi` 22/22, `test_trace_backend` ALL PASS (incl. 30/30 `exits` & `deopt`), 11/11 core suites PASS; Darwin `arm64-apple-macos14` `clang-21 -Werror`: **11/11 TUs 0 warnings** (assert + release); **`manylinux_2_34`** (`95/95 ELFs <= GLIBC_2.34`) + **70/70 wheels (`609/609 ELFs <= GLIBC_2.34`, `704/704` total ELFs)** bound to `45b8fd13da6` synced live to **`https://pyjit.rjp.io`** (`454.59 MiB`, Site v4.2, Worker `12fe5a5e-7e9e-4b9c-815b-e0b84da117f3`) & verified offline on stock **`ubuntu:22.04`** (`179/179` stdlib + 23 flagship wheels; see [release/LAUNCH_CHECKLIST.md](release/LAUNCH_CHECKLIST.md)) |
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
