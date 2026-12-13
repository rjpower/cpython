# PyJIT Containerized Real-World Benchmark Suite

Reproducible, minimal-privilege Docker benchmark suite comparing **PyJIT 3.16** (`tj95-pgo-prefix`, Clang 21 ThinLTO+PGO+mimalloc) head-to-head against **official Upstream CPython 3.13.16** (Clang 23 Full-LTO+PGO+BOLT+mimalloc via `uv`) across 8 realistic production workloads using identical pinned pure-Python and native C/C++/Rust/Cython/Fortran extensions.

## Architecture & Minimal-Privilege Execution

- **Shared base images**:
  - `Dockerfile.bench-base` (`FROM pyjit-ports-base:latest`): pre-installs official Upstream CPython 3.13 once into `/opt/uv-python`.
  - `Dockerfile.bench-fortran` (`FROM pyjit-ports-fortran:latest`): adds `gfortran`/OpenBLAS/LAPACK and copies `/opt/uv-python` from `pyjit-bench-base`.
- **Per-benchmark images** (`{name}/Dockerfile`):
  - Creates `/opt/upstream-venv` (Upstream CPython 3.13.16) and `/opt/pyjit-venv` (PyJIT 3.16) with identical pinned package versions.
  - Uses BuildKit `--build-context wheelhouse=... --build-context pyjit=...` with read-only build mounts (`--mount=type=bind,from=...`) so zero host wheel copies are baked into build contexts.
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
- **Correctness invariant**: Every benchmark computes a deterministic SHA-256 digest of its output artifacts. `run_benchmarks.py` asserts **100% byte-identical digests** across Upstream CPython 3.13 and PyJIT (`PYTHON_TRACE=on` and `PYTHON_TRACE=off`) on every repeat.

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

## Snapshot Results (CPU 15, 3 Interleaved Repeats)

Compared against **official Upstream CPython 3.13.16** (`Clang 23 + PGO + Full-LTO + BOLT + mimalloc`). PyJIT is **Iter 19 golden `6a6a4fe37f1`** (`Clang 21 + ThinLTO + PGO + mimalloc`).

| Benchmark | CPy 3.13 | PyJIT (`TRACE=on`) | Speedup | PyJIT (`TRACE=off`) | Speedup (`-Tr`) | RSS (CPy / PyJIT) | Digest |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| `etl_parquet_pipeline` | 0.3550s | **0.3133s** | **1.13x** | **0.3118s** | **1.14x** | 99.0 / 142.1 MB | Match |
| `async_greenlet_broker` | 0.2559s | **0.2479s** | **1.03x** | **0.2460s** | **1.04x** | 30.6 / 48.4 MB | Match |
| `api_json_validation` | 0.4316s | 0.4357s | 0.99x | 0.4342s | 0.99x | 177.4 / 222.0 MB | Match |
| `graph_config_policy` | 0.0889s | 0.0932s | 0.95x | 0.0918s | 0.97x | 43.9 / 82.1 MB | Match |
| `template_doc_render` | 0.3176s | 0.3550s | 0.89x | 0.3518s | 0.90x | 36.9 / 78.2 MB | Match |
| `ml_tabular_workflow` | 0.2824s | 0.3192s | 0.88x | 0.3201s | 0.88x | 117.7 / 163.7 MB | Match |
| `orm_sqlite_analytics` | 0.3140s | 0.3639s | 0.86x | 0.3602s | 0.87x | 79.3 / 127.5 MB | Match |
| `nlp_text_protobuf` | 0.2854s | 0.5820s | 0.49x | 0.5795s | 0.49x | 40.0 / 61.5 MB | Match |
| **Geomean (all 8)** | — | — | **0.88x** | — | **0.89x** | — | **8/8** |
| **Geomean (7 ex-borrow-compat outlier)** | — | — | **0.96x** | — | **0.97x** | — | **7/7** |
| **Geomean (pure-Python stages)** | — | — | **1.10x** | — | — | — | — |
