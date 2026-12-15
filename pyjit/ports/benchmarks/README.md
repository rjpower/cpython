# PyJIT Containerized Real-World Benchmark Suite

Reproducible, minimal-privilege Docker benchmark suite comparing **PyJIT 3.16** (`tj95-pgo-prefix`, Clang 21 ThinLTO+PGO+mimalloc) head-to-head against **official Upstream CPython 3.15.1** (Clang 23.1.3 + tail-call interpreter + Full-LTO + PGO + BOLT + mimalloc via `uv 0.13.5`) across 8 realistic production workloads using identical pinned pure-Python and native C/C++/Rust/Cython/Fortran extensions.

## Architecture & Minimal-Privilege Execution

- **Shared base images**:
  - `Dockerfile.bench-base` (`FROM pyjit-ports-base:latest`): installs `uv 0.13.5` and pre-installs official Upstream CPython 3.15.1 once into `/opt/uv-python`.
  - `Dockerfile.bench-fortran` (`FROM pyjit-ports-fortran:latest`): adds `gfortran`/OpenBLAS/LAPACK and copies `uv 0.13.5` + `/opt/uv-python` from `pyjit-bench-base`.
- **Per-benchmark images** (`{name}/Dockerfile`):
  - Creates `/opt/upstream-venv` (Upstream CPython 3.15.1) and `/opt/pyjit-venv` (PyJIT 3.16) with identical pinned package versions.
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

Compared against **official Upstream CPython 3.15.1** (`Clang 23.1.3 + tail-call + Full-LTO + PGO + BOLT + mimalloc`) with normalized OpenBLAS 0.3.32, system `libsqlite3.so.0` 3.46.1 (`pysqlite3`), system `libxml2 2.15.2`, matching `Clang 21 -O3` C/Cython flags, and 1-thread pinning (pure-C probes within `−0.6%` to `+1.6%`). PyJIT is **Iter 26 golden `1a8a8e1da9e`** (`Clang 21.1.8 + Full-LTO + PGO + BOLT 21 -hugify + mimalloc`).

| Benchmark | CPy 3.15.1 | PyJIT (`TRACE=on`) | Speedup | PyJIT (`TRACE=off`) | Speedup (`-Tr`) | RSS (CPy / PyJIT) | Digest |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| `api_json_validation` | 1.9968s | **1.5038s** | **1.33x** | **1.5119s** | **1.32x** | 190.9 / 235.0 MB | Match |
| `graph_config_policy` | 2.0391s | **1.5721s** | **1.30x** | **1.5732s** | **1.30x** | 73.0 / 115.5 MB | Match |
| `async_greenlet_broker` | 2.6295s | **2.0839s** | **1.26x** | **2.0660s** | **1.27x** | 29.6 / 54.1 MB | Match |
| `template_doc_render` | 2.4507s | **2.0686s** | **1.19x** | **2.0525s** | **1.19x** | 62.2 / 94.5 MB | Match |
| `orm_sqlite_analytics` | 2.8454s | **2.4833s** | **1.15x** | **2.4864s** | **1.14x** | 144.2 / 218.3 MB | Match |
| `etl_parquet_pipeline` | 2.6097s | **2.3214s** | **1.12x** | **2.3200s** | **1.13x** | 138.4 / 245.8 MB | Match |
| `nlp_text_protobuf` | 2.4080s | **2.1806s** | **1.10x** | **2.1674s** | **1.11x** | 158.2 / 184.2 MB | Match |
| `ml_tabular_workflow` | 2.6873s | **2.4569s** | **1.09x** | **2.4575s** | **1.09x** | 216.5 / 263.6 MB | Match |
| **Geomean (all 8)** | — | — | **1.19x** | — | **1.19x** | — | **8/8** |
| **Geomean (10 `python_*` / 11 pure-Py stages)** | — | — | **1.36x / 1.40x** | — | **1.35x / 1.39x** | — | — |

For pure-Python + NumPy compute-kernel JIT scaling (2D seam carving, fixed-key dict marshaling, 3D ray tracing, A* pathfinding, bytecode VM — **`2.95x` (`+Tr`) / `3.03x` (`-Tr`) geomean**, up to **`4.32x`** vs CPython 3.15.1), see the standalone [Pure JIT Showcase aside](jit_showcase/README.md).
