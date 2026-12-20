# PyJIT Containerized Real-World Benchmark Suite

Reproducible, minimal-privilege Docker benchmark suite comparing **PyJIT 3.16** (`tj95-pgo-prefix`, Clang 21 + Full-LTO + PGO + BOLT 21 + mimalloc) head-to-head against our **local CPython `main` (3.16)** built from the exact local git commit (`/home/power/code/cpython`) using the **identical Ubuntu 26.04 + Clang 21 + LLD 21 + Full-LTO + PGO + BOLT 21 (`-hugify`) + mimalloc** toolchain across 8 realistic production workloads using identical pinned pure-Python and native C/C++/Rust/Cython/Fortran extensions. Legacy `--upstream-mode cpython315` (official CPython 3.15.1 via `uv`) is preserved for historical comparisons.

## Architecture & Minimal-Privilege Execution

- **Unified local-`main` upstream image (`Dockerfile.upstream-main`)**:
  - Packages `git archive HEAD` from `--upstream-repo` (`/home/power/code/cpython`, read-only; never scans `.worktrees/`) into `cpython-main.tar.gz`, compiles it out-of-tree inside `pyjit-cpython-bolt:latest` with Clang 21 + Full-LTO + PGO + BOLT 21 (`-hugify`) + mimalloc + tail-call-interp into `/opt/upstream-main`, and records `/opt/upstream-main/PROVENANCE.json`.
- **Shared base images**:
  - **Local `main` (default)**: `Dockerfile.bench-base-main` (`FROM pyjit-ports-base:latest`, copies `/opt/upstream-main` from `pyjit-upstream-main:<short_sha>`) and `Dockerfile.bench-fortran-main` (`FROM pyjit-ports-fortran:latest`).
  - **Legacy CPy 3.15.1 reference**: `Dockerfile.bench-base` and `Dockerfile.bench-fortran` (`uv python install 3.15.1` into `/opt/uv-python`).
- **Per-benchmark images** (`{name}/Dockerfile`):
  - Parameterized via `BENCH_BASE_IMAGE`, `UPSTREAM_PYTHON`, and `UPSTREAM_VENV_PREF` (defaulting to `/opt/upstream-main/bin/python3.16`, tagged `pyjit-bench-<name>:main-<short_sha>` and `:main`).
  - Creates `/opt/upstream-venv` (local CPython `main`) and `/opt/pyjit-venv` (PyJIT 3.16) with identical pinned package versions.
  - Uses BuildKit `--build-context wheelhouse=... --build-context pyjit=...` (plus `--build-context arrow_cpp=...` for `etl_parquet_pipeline`) with read-only build mounts (`--mount=type=bind,from=...`) so zero host wheel copies are baked into build contexts.
- **Minimal-privilege runtime**:
  Every benchmark container runs strictly non-root with dropped Linux capabilities, no privilege escalation, pinned quiet CPU core, and read-only host mounts:
  ```bash
  docker run --rm \
    --user "$(id -u):$(id -g)" \
    --cap-drop=ALL \
    --security-opt=no-new-privileges:true \
    --cpuset-cpus=15 \
    -v "$PYJIT_PREFIX:$PYJIT_PREFIX:ro" \
    -v "$WHEELHOUSE:/wheelhouse:ro" \
    -e PYTHONHASHSEED=0 \
    --entrypoint /opt/pyjit-venv/bin/python \
    pyjit-bench-<name>:latest /bench/bench.py
  ```
- **Correctness invariant**: Every benchmark computes a deterministic SHA-256 digest of its output artifacts. `run_benchmarks.py` asserts **100% byte-identical digests** across Upstream CPython 3.15.1 and PyJIT (`PYTHON_TRACE=on` and `PYTHON_TRACE=off`) on every repeat.

## Workloads

| Benchmark | Native Ported Extensions | Workload Summary |
| :--- | :--- | :--- |
| `api_json_validation` | `orjson`, `pydantic-core`, `msgspec` | FastAPI-style batch processing of 15,000 checkout payloads: JSON decode, Pydantic v2 nested validation + Python validators, fraud/discount/tax/inventory business rules, `msgspec` response encoding. |
| `orm_sqlite_analytics` | `sqlalchemy` (Cython), `greenlet`, `sqlite3` | 4-table relational schema bulk insert, eager-loaded multi-join ORM queries & hydration, Python cohort retention, RFM segmentation, and category margin analytics. |
| `template_doc_render` | `markupsafe`, `pyyaml` (libyaml), `lxml` | Static-site / SSR pipeline across 420 docs: YAML frontmatter + Markdown parse, Jinja2 template inheritance/macros/filters, `lxml.html` DOM anchor injection, link rewriting & search index. |
| `etl_parquet_pipeline` | `pyarrow`, `zstandard`, `msgspec`, `xxhash` | Zephyr/Marin-style ETL over 50,000 Zstd-NDJSON crawl docs: decompress/decode, Python cleaning/URL canonicalization/xxhash exact & prefix dedup/bucketing, PyArrow Zstd Parquet write & filtered readback. |
| `ml_tabular_workflow` | `numpy`, `scipy`, `scikit-learn` (Fortran/OpenBLAS) | 5,000-row tabular ML pipeline: Python feature engineering (imputation, frequency encoding, interactions, sparse hashing), 3-fold CV (`RandomForestClassifier`, `Ridge`, `KMeans`, `spearmanr`), Python ROC-AUC/ECE/threshold sweep. |
| `nlp_text_protobuf` | `regex`, `protobuf` (native `upb`), `orjson` | 700-doc NLP & RPC export pipeline: Unicode regex cleaning/tokenization, Python BPE merge training & TF-IDF keyword extraction, dynamic native `upb` Protobuf wire serialize/deserialize + `orjson` summary. |
| `graph_config_policy` | `pyyaml` (libyaml) (+ pure-Py `networkx`) | 500-node microservice DAG analyzer: libyaml manifest load, NetworkX acyclicity, topological waves, Dijkstra latency paths, blast radius, betweenness & closeness centrality, Python SLO/PII/quota policy evaluator. |
| `async_greenlet_broker` | `greenlet`, `msgpack` (+ stdlib `asyncio`) | 45,000-message pub/sub broker (`asyncio` producers/router/consumers with `msgpack` framing) + 32-worker cooperative `greenlet` fiber pipeline with rate-limiting & explicit context switching. |

## Quickstart

```bash
# Build base + all 8 benchmark images (parallel) and run 3 interleaved repeats on CPU 15
python3 pyjit/ports/benchmarks/run_benchmarks.py --cpu 15 --repeats 3 --output results.json

# Build only
python3 pyjit/ports/benchmarks/run_benchmarks.py --build-only --build-jobs 4

# Fast smoke run on selected benchmarks
python3 pyjit/ports/benchmarks/run_benchmarks.py --skip-build --quick --only etl_parquet_pipeline async_greenlet_broker
```

## Snapshot Results (CPU 15, Fair ~2–3s Suite, 2 Interleaved Repeats × `warmup=2, iters=3`)

Compared against **official Upstream CPython 3.15.1** (`Clang 23.1.3 + tail-call + Full-LTO + PGO + BOLT + mimalloc`) with normalized OpenBLAS 0.3.32, system `libsqlite3.so.0` 3.46.1 (`pysqlite3`), system `libxml2 2.15.2`, matching `Clang 21 -O3` C/Cython flags, and 1-thread pinning (pure-C probes within `−0.6%` to `+1.6%`). PyJIT is **Iter 39c golden `f87f6f30a54`** (`tags/pyjit-golden-20261217-iter39c`, `Clang 21.1.8 + Full-LTO + PGO + BOLT 21 -hugify + mimalloc`).

| Benchmark | CPy 3.15.1 | PyJIT (`TRACE=on`) | Speedup | PyJIT (`TRACE=off`) | Speedup (`-Tr`) | RSS (CPy / PyJIT) | Digest |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| `graph_config_policy` | 2.0279s | **1.4181s** | **1.43x** | 1.4305s | **1.42x** | 73.2 / 127.3 MB | Match |
| `async_greenlet_broker` | 2.6202s | **1.9480s** | **1.35x** | 1.9543s | **1.34x** | 29.4 / 56.3 MB | Match |
| `api_json_validation` | 1.9921s | 1.4980s | **1.33x** | **1.4784s** | **1.35x** | 190.7 / 237.7 MB | Match |
| `orm_sqlite_analytics` | 2.8292s | **2.3534s** | **1.20x** | 2.3567s | **1.20x** | 143.9 / 234.1 MB | Match |
| `template_doc_render` | 2.4324s | 2.0402s | **1.19x** | **2.0212s** | **1.20x** | 62.1 / 94.9 MB | Match |
| `etl_parquet_pipeline` | 2.6120s | **2.2384s** | **1.17x** | 2.2649s | **1.15x** | 136.7 / 249.9 MB | Match |
| `nlp_text_protobuf` | 2.4026s | **2.1284s** | **1.13x** | 2.1532s | **1.12x** | 158.2 / 188.8 MB | Match |
| `ml_tabular_workflow` | 2.6718s | **2.3775s** | **1.12x** | 2.3855s | **1.12x** | 215.7 / 270.5 MB | Match |
| **Geomean (all 8)** | — | — | **1.2354x (`1.24x`)** | — | **1.2327x (`1.23x`)** | — | **8/8** |
| **Geomean (10 `python_*` / 11 pure-Py stages)** | — | — | **1.55x / 1.58x** | — | **1.53x / 1.56x** | — | — |

For pure-Python + NumPy compute-kernel JIT scaling (2D seam carving, fixed-key dict marshaling, 3D ray tracing, A* pathfinding, bytecode VM — **`4.73x` (`+Tr`) / `4.71x` (`-Tr`) geomean**, up to **`12.68x`** vs CPython 3.15.1), see the standalone [Pure JIT Showcase aside](jit_showcase/README.md).
