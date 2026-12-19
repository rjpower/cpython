# Pure JIT Showcase (Aside Compute-Kernel Suite)

> [!NOTE]
> **Framing:** This directory is an **aside** benchmark suite that complements — rather than replaces — our two primary evaluation suites:
> 1. **8-app Real-World Ecosystem Suite** ([`pyjit/ports/benchmarks/`](../README.md)) — end-to-end production pipelines mixing Python with heavy native C/C++/Rust/Cython/Fortran extensions (where Amdahl's law caps overall speedups when most wall time sits inside OpenBLAS, Arrow, SQLite, libxml2, or `upb`).
> 2. **16-app Pure-Python Suite** — broad pure-Python application benchmarks.
>
> The **Pure JIT Showcase** isolates five realistic, self-contained **pure-Python and Python-over-NumPy compute kernels** — algorithms with sequential data dependencies, tight object/dict manipulation, or interpreter-style control flow that cannot simply be offloaded to a single vectorized C call.

## Zero New Docker Images

`bench_showcase.py` depends **only on Python stdlib + `numpy`**. It runs directly inside the existing `pyjit-bench-ml_tabular_workflow:latest` image (which already provides identical `numpy==2.3.5` on both official Upstream CPython 3.15.1 BOLT at `/opt/upstream-venv/bin/python` and PyJIT 3.16 BOLT at `/opt/pyjit-venv/bin/python`), or directly on host Python (automatically skipping NumPy-only kernels if `numpy` is not installed).

## Workloads (~0.8–1.5s each on CPython 3.15.1)

| Kernel | Category | Workload & JIT Strengths Showcased |
| :--- | :--- | :--- |
| `numpy_seam_carving` | NumPy 2D | Content-aware seam carving (Avidan & Shamir): vectorized NumPy dual-gradient energy map + inherently sequential row-by-row 2D dynamic programming (`memoryview` over `np.float64`/`np.int64`) + backtracking & in-place seam removal across 34 seams (`240×300`). Showcases zero-copy 2D PEP 3118 buffer reads/writes and unboxed `float64` loops. |
| `fixed_key_dict_marshal` | Pure Python | High-throughput validation, financial/risk computation, compact fixed-key wire-dict marshaling, unmarshaling, and multi-dimensional aggregation over 260,000 nested structured records (3 line items + `meta` dict each). Showcases fixed-schema dict fast paths and unboxed `int`/`float` arithmetic. |
| `raytrace_spheres_vec3` | Pure Python | 3D Whitted ray-sphere tracer (`256×192`, 6 spheres incl. procedural checkerboard ground, 2 lights, hard shadows, Blinn-Phong specular, recursive reflections to depth 3) using a `__slots__`-backed `Vec3` class with short-lived temporaries. Showcases PEA/allocation sinking, unboxed `float64`, and method inlining. |
| `astar_grid_pathfinding` | NumPy 2D | Multi-query 2D A* shortest-path search (16 cross-map queries over a `240×240` weighted `np.float64` terrain/barrier grid) using `heapq`, int-packed coordinates (`(r << 16) | c`), `memoryview` 2D reads, and `dict`/`set` `g_score`/`closed` maps. Showcases 2D buffer reads, int51 arithmetic, and dict/set fast paths. |
| `bytecode_vm_and_expr_eval` | Pure Python | Mini-language lexer & recursive-descent compiler emitting flat integer bytecode for a register VM executing recursive/modular Fibonacci, Sieve of Eratosthenes, and Collatz-polynomial kernels, plus a 2,400-expression direct recursive-descent evaluator. Showcases tight interpreter-loop dispatch, unboxed int51 ops, and direct function calls. |

## Correctness Invariant

Every kernel computes a **deterministic SHA-256 digest** of its full output artifact (quantized carved image + seam trace, aggregated financials + rolling record checksum, raw 8-bit RGB framebuffer, canonical shortest-path traces, exact VM + expression results). `run_showcase.py` asserts **5/5 byte-identical SHA-256 digests** across Upstream CPython 3.15.1, PyJIT `TRACE=on`, and PyJIT `TRACE=off` on every repeat.

## Quickstart

```bash
# Containerized head-to-head run (3 interleaved repeats on CPU 15, minimal-privilege Docker)
python3 pyjit/ports/benchmarks/jit_showcase/run_showcase.py \
  --cpu 15 --repeats 3 --output showcase_results.json

# Fast containerized smoke check (~0.1s/kernel, 1 repeat)
python3 pyjit/ports/benchmarks/jit_showcase/run_showcase.py --quick --cpu 15

# Standalone host Python check (auto-skips NumPy kernels if numpy is absent)
python3 pyjit/ports/benchmarks/jit_showcase/bench_showcase.py --quick
```

## Snapshot Results (CPU 15, Iter 39c Golden `f87f6f30a54` vs Official CPython 3.15.1 BOLT)

| Kernel | Category | CPy 3.15.1 | PyJIT (`TRACE=on`) | Speedup | PyJIT (`TRACE=off`) | Speedup (`-Tr`) | RSS (CPy / PyJIT) | Digest |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| `numpy_seam_carving` | NumPy 2D DP | 0.7536s | 0.0596s | **12.65x** | **0.0594s** | **12.68x** | 33.9 / 70.2 MB | Match |
| `bytecode_vm_and_expr_eval` | Pure Python | 1.4915s | **0.3129s** | **4.77x** | 0.3145s | **4.74x** | 30.6 / 60.2 MB | Match |
| `raytrace_spheres_vec3` | Pure Python | 0.7223s | **0.1940s** | **3.72x** | **0.1940s** | **3.72x** | 30.3 / 78.0 MB | Match |
| `astar_grid_pathfinding` | NumPy 2D | 0.9767s | **0.2969s** | **3.29x** | 0.2982s | **3.28x** | 46.0 / 76.9 MB | Match |
| `fixed_key_dict_marshal` | Pure Python | 0.8959s | **0.2786s** | **3.22x** | 0.2826s | **3.17x** | 583.7 / **491.7 MB** | Match |
| **Geomean (5 / 5)** | — | — | — | **4.7330x (`4.73x`)** | — | **4.7127x (`4.71x`)** | — | **5/5** |
