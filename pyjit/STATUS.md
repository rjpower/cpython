# Project Status

Single source of truth for the current local golden, verified benchmark performance, test/lint
health, ecosystem port readiness, and active limits. Sealed historical evaluation archives live
under [results/](results/) (e.g., [results/iter13_16app_eval/README.md](results/iter13_16app_eval/README.md)).

## Current Golden

| Field | Value |
| --- | --- |
| **Commit** | `ca6a4c1d964` |
| **Local tag** | `pyjit-golden-20261222-iter48-bolt` |
| **Branches** | `pyjit/tj95`, local `pyjit/golden` (local-only tagging policy; no `git push`) |
| **Live distribution & site** | **`https://pyjit.rjp.io`** — Site v4.3 (Cloudflare Workers Static Assets, **151** benchmarks [all 150 canonical + `fastapi`] indexed against matched upstream CPython 3.16 `main-bolt` `3a440b65695` `--with-tail-call-interp` + Clang 22.1.8 Full-LTO + PGO + BOLT 22, **151/151** static Python source links, fresh `iter48` schema-v4 Method+Trace SSA IR & x86-64 disassembly: `138 captured`, `12 no_compiled_units`, `150/150` canonical zero-error) + R2 PEP 503/691 mirror (**71/71** `manylinux_2_34` wheels incl. `coverage==7.3.2` & `7.18.0` + standalone runtime tarball bound to `ca6a4c1d96`, Worker `86250d93-5a29-4292-b0dc-fe6be0fd4441`) |
| **Supported profile** | Linux x86-64 JIT (`manylinux_2_34` portable release live); **AArch64 Method-JIT + Trace-JIT** (`_PY_JIT_SUPPORTED=1`, verified live under `qemu-aarch64`, Darwin `arm64-apple-macos14` clean via `Python/jit/core/platform/darwin.c`; GIL enabled, `Py_GIL_DISABLED` & 32-bit unsupported) |

## Verified Performance

All four benchmark suites use 100% matched AlmaLinux 9 `manylinux_2_34` Clang 22.1.8 Full-LTO + PGO + BOLT 22 binaries (`ca6a4c1d964` vs upstream `main-bolt` `3a440b65695` `--with-tail-call-interp`, both built on Iris without unsafe `-frame-opt=hot`). `pyperformance 1.14.0`, `apps16`, and the Iter 47→48 mover A/B run paired same-worker on Iris `cw-rno2a` (32 homogeneous `Intel(R) Xeon(R) Platinum 8462Y+` workers, non-overlapping pinned cores); containerized `real8` and `showcase` mount the exact same Iris binaries in Docker on quiet CPU 15 (`AMD Ryzen 7 3800X`).

### Full `pyperformance` 1.14.0 Suite (122/122 Matched Benchmarks vs Iris `main-bolt`)

Paired same-worker apples-to-apples comparison on Iris `Xeon Platinum 8462Y+` (`PYTHONHASHSEED=0`, Clang 22.1.8 Full-LTO + dual-mode PGO + BOLT 22, `PYTHON_JIT=on PYTHON_TRACE=on`, fail-closed `coverage==7.3.2` native `CTracer` verified on 32/32 shards):

- **Geomean (122/122 matched)**: **`1.3031×` (`1.30×`; `1.3056×` on the 121-common Iter 47 set)** — **86 / 122 wins** (`fastapi` **`1.04×`**, `coverage` native `CTracer` **`0.85×`**; `genshi==0.7.7` fails identically on both upstream 3.16 and PyJIT).
- **Direct Iter 47 (`2009497d34e`) → Iter 48 (`ca6a4c1d964`) same-pool mover A/B (25/25 paired on Iris `8462Y+`)**: **`1.0449×` (`+4.49%` geomean gain, 23/25 wins)** — led by `scimark_monte_carlo` **`+15.4%`**, `scimark_fft` **`+10.7%`**, `2to3` **`+10.6%`**, `sqlalchemy_declarative` **`+10.2%`**, `deepcopy_reduce` **`+8.0%`**, `sympy_integrate` **`+7.8%`**, `coroutines` **`+7.2%`**, `pyflate` **`+7.0%`**, `regex_compile` **`+6.9%`**.
- **Top wins vs `main-bolt`**: `scimark_lu` **`49.96×`**, `scimark_fft` **`11.63×`**, `spectral_norm` **`10.82×`**, `scimark_sparse_mat_mult` **`10.77×`**, `scimark_sor` **`9.81×`**, `logging_silent` **`9.73×`**, `crypto_pyaes` **`4.72×`**, `nbody` **`4.29×`**, `float` **`2.99×`**, `richards` **`2.39×`**, `scimark_monte_carlo` **`2.34×`**, `deepcopy_memo` **`2.00×`**, `bpe_tokeniser` **`2.00×`**.
- **Iter 48 architecture highlights**: Mini-MLIR op schema & 56B legality bitsets (`48A–48B`), typed `_PyJitB_*` builders & `JitTplSlot` (`48C`), Method-JIT CFG pull iterators (`48D`), canonical `PYJIT_EXTERN` linkage + fail-closed post-BOLT ELF layout gate (`48E`, `check_bolt_layout.py --check-bolt` PASS: `333` externs, `0` core-hot in `.bolt.org.text`, `0` dot-clones), unified callee-saved `MJRegBudget` allocator with RC/tag-strip elision (`48F`), unified `JitBudget` / `TraceProfitabilityBudget` (`48G`), and dual-mode `Tools/pyjit/pgo_train.py` + BOLT `-frame-opt=hot` fix (`ca6a4c1d964`).

### 16-App Real-World Suite (`PYTHON_JIT=on PYTHON_TRACE=on`, Iris `Xeon 8462Y+`)

| Build / Baseline | ALL 16 | Beats Baseline | Top Apps |
| --- | ---: | ---: | --- |
| **Clang 22.1.8 Full-LTO + PGO + BOLT 22 (`TRACE=on`)** vs matched **`main-bolt`** (`3a440b65695`, Iris `8462Y+`) | **`1.2982×` (`1.30×`)** | **13 / 16** | `bpe_tokeniser` **`2.00×`**, `mako` **`1.86×`**, `tomli_loads` **`1.73×`**, `hexiom` **`1.68×`**, `pyflate` **`1.53×`**, `pprint_pformat` **`1.53×`**, `networkx_k_core` **`1.45×`**, `dulwich_log` **`1.36×`**, `html5lib` **`1.26×`** |

### Real-World Containerized Ecosystem Suite (8 Fair ~2–3s Apps vs Matched Iris `main-bolt`)

Compared in Docker on quiet CPU 15 (`--cpuset-cpus=15`, `--repeats 3`, **8/8 SHA-256 byte-identical**, single-threaded) mounting the matched Iris AlmaLinux 9 Clang 22.1.8 `main-bolt` (`3a440b65695`) and Iter 48 `pyjit-bolt` (`ca6a4c1d964`) binaries. See [ports/benchmarks/README.md](ports/benchmarks/README.md).

- **8-App Geomean**: **`1.1994×` (`1.20×`, `TRACE=on`) / `1.2057×` (`TRACE=off`) — 8 / 8 beat `main-bolt`** (`graph_config_policy` **`1.41×`**, `api_json_validation` **`1.33×`**, `async_greenlet_broker` **`1.30×`**, `template_doc_render` **`1.20×`**, `etl_parquet_pipeline` **`1.13×`**, `ml_tabular_workflow` **`1.10×`**, `nlp_text_protobuf` **`1.10×`**, `orm_sqlite_analytics` **`1.08×`**).
- **Pure-Python Stages Geomean (11 Python + Jinja2 stages)**: **`1.5264×` (`1.53×`, `+Tr`) / `1.5303×` (`-Tr`)** (led by `python_eval_calibration` **`2.69×`**, `jinja2_template_render` **`1.92×`**, `python_business_rules` **`1.80×`**, `python_networkx_dag_analysis` **`1.74×`**).
- **Pure JIT Showcase (5 Compute Kernels vs Matched Iris `main-bolt`, 5/5 SHA-256 match)**: **`5.5202×` (`5.52×`, `+Tr`, all-time record; `+Tr` beats `-Tr` by +2.54%) / `5.3836×` (`5.38×`, `-Tr`) geomean** (`numpy_seam_carving` **`14.95×`/`14.79×`**, `bytecode_vm_and_expr_eval` **`8.41×`/`8.06×`**, `raytrace_spheres_vec3` **`4.09×`/`3.89×`**, `astar_grid_pathfinding` **`3.29×`/`3.28×`**, `fixed_key_dict_marshal` **`3.03×`/`2.97×`** w/ `−102.2 MB` RSS). See [ports/benchmarks/jit_showcase/README.md](ports/benchmarks/jit_showcase/README.md).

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
| **Cross-platform checks (`aarch64` / Darwin / `manylinux_2_34` live)** | **AArch64 live Method-JIT + Trace-JIT under `qemu-aarch64`**: `test_method_jit` 78/78, `test_trace_abi` 22/22, `test_trace_backend` ALL PASS (incl. 30/30 `exits` & `deopt`), 11/11 core suites PASS; Darwin `arm64-apple-macos14` `clang-21 -Werror`: **11/11 TUs 0 warnings** (assert + release); **`manylinux_2_34`** (`24.08 MiB`, `95/95 ELFs <= GLIBC_2.34`, Clang 22.1.8 Full-LTO + dual-mode PGO + BOLT 22 built on Iris, `check_bolt_layout.py --check-bolt` PASS with `0` core-hot in `.bolt.org.text`) + **71/71 wheels (`610/610 ELFs <= GLIBC_2.34`, `705/705` total ELFs, incl. `coverage==7.3.2` & `7.18.0` CTracer)** bound to `ca6a4c1d96` synced live to **`https://pyjit.rjp.io`** (`458.56 MiB`, Site v4.3, Worker `86250d93-5a29-4292-b0dc-fe6be0fd4441`) & verified offline on stock **`ubuntu:22.04`** (stdlib + hot JIT loop + 28 flagship wheels + `coverage-7.3.2` CTracer; see [release/LAUNCH_CHECKLIST.md](release/LAUNCH_CHECKLIST.md)) |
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
