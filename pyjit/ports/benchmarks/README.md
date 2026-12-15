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

Compared against **official Upstream CPython 3.15.1** (`Clang 23.1.3 + tail-call + Full-LTO + PGO + BOLT + mimalloc`) with normalized OpenBLAS 0.3.32, system `libsqlite3.so.0` 3.46.1 (`pysqlite3`), system `libxml2 2.15.2`, matching `Clang 21 -O3` C/Cython flags, and 1-thread pinning (pure-C probes within `−0.6%` to `+1.6%`). PyJIT is **Iter 23 golden `11a15909ba2`** (`Clang 21.1.8 + Full-LTO + PGO + BOLT 21 + mimalloc`).

| Benchmark | CPy 3.15.1 | PyJIT (`TRACE=on`) | Speedup | PyJIT (`TRACE=off`) | Speedup (`-Tr`) | RSS (CPy / PyJIT) | Digest |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| `api_json_validation` | 1.9948s | **1.5193s** | **1.31x** | **1.5338s** | **1.30x** | 191.4 / 235.1 MB | Match |
| `async_greenlet_broker` | 2.6469s | **2.2432s** | **1.18x** | **2.2508s** | **1.18x** | 29.6 / 53.6 MB | Match |
| `graph_config_policy` | 2.0424s | **1.7497s** | **1.17x** | **1.7537s** | **1.16x** | 72.8 / 115.3 MB | Match |
| `orm_sqlite_analytics` | 2.8407s | **2.4804s** | **1.15x** | **2.4930s** | **1.14x** | 144.4 / 215.7 MB | Match |
| `template_doc_render` | 2.4560s | **2.1854s** | **1.12x** | **2.1691s** | **1.13x** | 62.4 / 101.0 MB | Match |
| `nlp_text_protobuf` | 2.4547s | **2.2001s** | **1.12x** | **2.2243s** | **1.10x** | 158.2 / 183.6 MB | Match |
| `etl_parquet_pipeline` | 2.6318s | **2.3632s** | **1.11x** | **2.3891s** | **1.10x** | 138.8 / 248.8 MB | Match |
| `ml_tabular_workflow` | 2.6888s | **2.4505s** | **1.10x** | **2.4707s** | **1.09x** | 215.6 / 249.7 MB | Match |
| **Geomean (all 8)** | — | — | **1.16x** | — | **1.15x** | — | **8/8** |
| **Geomean (10 `python_*` stages)** | — | — | **1.32x** | — | **1.31x** | — | — |
