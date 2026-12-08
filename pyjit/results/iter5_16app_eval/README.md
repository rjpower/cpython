# Iteration 5 (`8bec85b9eb5`) Post-Landing Benchmark & Perf/Asm Evaluation

**Candidate Binary:** `tj95-release` @ `8bec85b9eb5` (`pyjit-golden-20261208-iter5-frame64-nogchead-inline-opt2`)  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), archived Iter 4 (`282245fc07b` in `pyjit/results/iter4_16app_eval/`), Iter 3 (`8181b7b66f6`), Iter 2 (`737b5c82e7d`), Iter 1 (`7ccbe7f3868`), and Stage 6 (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`).  
**Methodology:** Quiet CPU 15 inside `bench.slice` (`bench-run.sh` wrapping outer driver so all children inherit `bench.slice` without stripping `PYTHON_TRACE`/`PYTHONPATH`, gated on `<15%` host CPU via `/proc/stat`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact Stage 6 / Iter 1–4 schedules (`Core 8`: 3 rounds, `Other 8`: 2 rounds, `29 Kernels`: 2 rounds × 5 runs); non-multiplexed 2-pass `perf stat` across 10 canonical apps + `networkx_k_core` + `hexiom` (`TRACE=on`/`off`); `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) using the exact Stage 6/Iter 1–4 calibrated symbol bucketizer; live JIT-M x86-64 disassembly (updated for Iter 5's 64B `_PyInterpreterFrame`: header `<0x40`, `instr_ptr` at `0x20`, `slots[0]` at `0x40`); `-X method_dump=cfg/inline` inlining census; `perf annotate -M intel` on top 25 C hotspots + live JIT-M windows.  
**Artifacts:** `apps_16.json`, `kernels_29.json`, `perf_stat.json`, `perf_buckets.json`, `cont_decomposition.json`, `jitm_patterns.json`, `inlining_census.json`, `hot_annotates.txt`, `annotated_asm.md`.

---

## Executive Headline

1. **16-App Real-World Suite Drops Another −2.0% to `0.761×` (`1.31×` Faster Than CPython; `0.755×` vs `golden87` Across All 16 Apps) — Core 8 Breaks `<0.70×` at `0.689×` (`1.45×` Faster!):**
   - **ALL 16 apps (`TRACE=on`):** **`0.761×`** across the 14 baseline-comparable apps (**−1.6% raw / −1.95% base-norm / −3.7% G87-norm vs Iter 4 `0.776×`**; **−16.0% base-norm cumulative vs Stage 6 `0.906×`**). `TRACE=off` is **`0.763×`** (`on/off = 0.998×`, **−1.5% raw vs I4-off**).
   - **8 Core apps:** `0.818× → 0.785× → 0.764× → 0.743× → 0.714× →` **`0.689×`** (**`1.45×` faster than CPython**, **`0.722×`** vs `golden87`; **−3.55% base-norm / −4.5% G87-norm vs Iter 4**!). Standouts: **`mako` plunged −8.9% raw (`0.641× → 0.579×`!)**, **`django_template` −5.2% (`0.755× → 0.719×`)**, **`html5lib` −3.4% (`0.760× → 0.734×`)**, **`dulwich_log` −2.5% (`0.907× → 0.840×`)**, **`sqlalchemy_declarative` −0.9% (`0.982×` vs G87 — beats `golden87`!)**.
   - **Other 8 apps:** `1.003× → 0.952× → 0.911× → 0.875× → 0.844× →` **`0.841×`** (**`0.791×`** vs `golden87`, **−2.8% G87-norm vs Iter 4**). Standouts: **`networkx_k_core` plunged −7.7% raw (`2466.3 → 2275.5 ms`, `0.944×` vs G87 — completely curing Iter 4's `+8.5%` regression!)**, **`docutils` −2.8% (`1.045× → 1.011×`, `TRACE=off` `1.004×` — effectively at parity with CPython!)**, **`pprint_pformat` −2.2% (`0.758× → 0.737×`)**, **`bpe_tokeniser` `TRACE=off` −6.2% (`4643 → 4356 ms`)**.
2. **29 Canonical Kernels Hold at `0.480×` (`2.09×` Faster Than CPython; `0.544×` vs `golden87`, −0.9% G87-norm vs Iter 4):**
   - **All 29 Kernels (`TRACE=on`):** **`0.480×`** (**−0.12% base-norm / −0.9% G87-norm vs Iter 4**, **−8.6% vs Stage 6**); **`TRACE=off` = `0.669×`** (**−0.6% base-norm vs Iter 4**).
   - **28 Kernels (excl. `unpack_sequence`):** **`0.568×`** (`1.76×` faster, **`0.646×`** vs `golden87`, **−1.0% G87-norm**); **`TRACE=off` = `0.617×`**.
   - Top wins: **`richards` −9.7%** (`0.272× → 0.245×`!), `comprehensions` −4.5%, `deepcopy_reduce` −3.9%, `nqueens` −3.3%, `raytrace` −2.9% (`0.355×`), `coroutines` −2.4%. Offset by **`chaos` (+17.1%, `0.485× → 0.568×`)** and **`deepcopy_memo` (+7.6%, `0.596× → 0.642×`)**.
3. **Iteration 5 Engineering Wins Verified Directly in Hardware & `perf`:**
   - **64B `_PyInterpreterFrame` (`9721b75017c`) + Cold `MJPcWord` (`472fd10ed0c`) + Write-Back Pinning (`5c4b06f412f`):** **IPC rose on 9/10 apps** (`+1.2%` to `+3.5%`, e.g. `pprint` `1.984→2.053`, `docutils` `1.570→1.619`, `sqlglot` `1.688→1.735`, `dulwich` `1.212→1.245`, `sqlalchemy` `1.272→1.306`), **L1i MPKI dropped on 8/10 apps** (`tomli` **−12.6%**, `pprint` **−9.7%**, `sympy` **−6.1%**, `django` **−5.6%**, `sqlalchemy` **−4.7%**), and `frame_header_rw` inside `JIT-M` plunged **−71%** (`1.73% → 0.51%`).
   - **`_Py_NO_GC_HEAD` (`267f7158a72`) + `gen0.count` fix (`23ffb814f4e`) + `r12`-Direct Freelists (`f51efad83a4`):** **`alloc_rc_gc` dropped −1.33 pp (`14.69% → 13.36%`)**; `gc_collect_main` **−89%** (`0.62% → 0.07%`), `_PyRop_TupleAlloc` **−86%** (`0.43% → 0.06%`), `PyObject_GC_UnTrack` **−76%** (`0.17% → 0.04%`), `_PyMem_MiMalloc` **−31%**, `mi_heap_malloc` **−18%**, `list_dealloc` **−18%**, `tuple_dealloc` **−15%**.
   - **Inline `int51`/ptr Dict Probe-0 + `SetItem.Dict` + 4-Tuple `isinstance` (`447fba73a5b`):** **`containers_ops` plunged −2.02 pp (`28.49% → 26.47%`)**; `dict_hash_lookup` fell **`6.14% → 5.18%` (−0.96 pp)**, `_Py_dict_lookup` **−25%**, `_PyRop_Bind_builtins_isinstance` **−28%**, `insertdict` **−14%**.
   - **`PyUnicode_Join` ASCII Fast Path (`5a876c7a1e8`):** `PyUnicode_Join` (`0.48% → 0.04%`) + `_PyUnicode_JoinArray` (`0.69% → 0.15%`) replaced by `unicode_join_values_ascii_fast` (`0.75%`), driving **`mako` −8.9% (`0.579×` vs Base)**!
   - **`O(N)` `mj_dedup_empty_exits` (`10089a5ed17`):** Crushed **−87%** (`0.45% → 0.06%`)!
4. **Three Concrete Regressions / Gaps Exposed by Profile (Immediate Iter 6 Targets):**
   - **Iter 5 BUG — `sqlglot_optimize` (+4.2% on / +9.1% off, `ir_tail_*` `5.06% → 12.08%`!):** The #1, #4, and #5 hottest JIT-M functions in Iter 4 (`Expression.bfs` `2.39%`, `Expression.dfs` `0.84%`, `replace_children` `0.84%`) **stopped compiling in Iter 5**, doubling `switch` exits (`593K → 1,247K`) and inflating `instructions:u` by **+18.9%**!
   - **Compile-Time Inflation (`mj_compute_tpl_liveness` `0.30% → 0.62%` + `mj_dom_build` `0.00% → 0.48%`):** `mj_dom_build` executes 8 `_PyJitZone_Alloc` calls + BFS reachability *before* checking `reachable <= 2`, and whole-method liveness/dom passes run unconditionally on cold methods (`9-app` `Compile` `5.54% → 6.26%`, `Other` `10.68% → 12.07%`).
   - **PEA Tuple Sinking Fired Only 10 Times Across 620 Methods (4 Apps) & `hexiom` Trace Thrash (`on/off = 1.109×`):** `tomli` (`0`), `sympy` (`0`), `sqlglot` (`1`), `docutils` (`9`) — leaving `tuple_dealloc` as the **#1 non-irreducible C hotspot (`1.02%`)**; meanwhile `hexiom` suffers 10 unlinked trace trees + 89–117% exit/iter rates on `constraint_pass`, adding `+5.5%` instructions and `−4.9%` IPC under `TRACE=on`.
5. **Exact Distance to `0.50×` (`2.00×` Speed):** From **`0.761×`** to **`0.500×`** requires a **`−34.3%`** wall-time cut. With the irreducible C-kernel floor at **`9.0%–9.7%`** (**`~90.3%`** addressable), eliminating **`~38%`** of remaining addressable overhead reaches `0.50×`.

---

## 1. Full 16-App Real-World Wall-Time Suite (Quiet CPU 15, Interleaved Rounds)

*(Core 8: median of 3 interleaved rounds; Other 8: median of 2 interleaved rounds — exact Stage 6 / Iter 1–4 methodology.)*

| App | Base (ms) | Gold87 (ms) | I5-off (ms) | I5-on (ms) | **I5 / Base** | I4 / Base | S6 / Base | **I5 / G87** | **I5 / I4 (raw)** | **I5 / I4 (base-norm)** | **I5 / S6 (base-norm)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 115.97 | 112.94 | 113.90 | N/A | N/A | N/A | **0.982×** | **0.991×** | N/A | N/A | 1.009× |
| `dulwich_log` | 68.19 | 66.84 | 58.84 | 57.28 | **0.840×** | 0.907× | 1.015× | **0.857×** | **0.975×** | **0.926×** | **0.828×** | **0.973×** |
| `django_template` | 46.63 | 51.36 | 33.25 | 33.53 | **0.719×** | 0.755× | 0.930× | **0.653×** | **0.948×** | **0.953×** | **0.773×** | 1.008× |
| `mako` | 13.63 | 12.34 | 8.64 | 7.89 | **0.579×** | 0.641× | 0.637× | **0.640×** | **0.911×** | **0.903×** | **0.909×** | **0.914×** |
| `html5lib` | 66.94 | 66.53 | 48.70 | 49.13 | **0.734×** | 0.760× | 0.867× | **0.738×** | **0.966×** | **0.966×** | **0.847×** | 1.009× |
| `tomli_loads` | 2254.67 | 2063.08 | 1047.59 | 1014.64 | **0.450×** | 0.444× | 0.605× | **0.492×** | 1.000× | 1.013× | **0.744×** | **0.969×** |
| `sympy_expand` | 454.60 | 516.07 | 433.09 | 424.64 | **0.934×** | 0.938× | 1.058× | **0.823×** | **0.996×** | **0.996×** | **0.883×** | **0.980×** |
| `hexiom` | 6.27 | 6.08 | 3.85 | 4.27 | **0.681×** | 0.681× | 0.734× | **0.702×** | **0.995×** | 1.000× | **0.928×** | 1.109×† |
| **GEOMEAN (Core 8)** | | | | | **0.689× (7)** | 0.714× (7) | 0.818× (7) | **0.722× (8)** | **0.972× (8)** | **0.965× (7)** | **0.842× (7)** | **0.995× (8)** |
| `chameleon` | 12.23 | 14.21 | 11.40 | 11.61 | **0.950×** | 0.947× | 1.077× | **0.817×** | 1.060× | 1.003× | **0.882×** | 1.019× |
| `docutils` | 2407.36 | 2797.43 | 2416.84 | 2433.32 | **1.011×** | 1.045× | 1.129× | **0.870×** | **0.972×** | **0.968×** | **0.895×** | 1.007× |
| `sqlglot_optimize` | 64.07 | 70.84 | 51.51 | 51.56 | **0.805×** | 0.772× | 0.942× | **0.728×** | 1.042×† | 1.043×† | **0.854×** | 1.001× |
| `pyflate` | 400.86 | 329.48 | 218.65 | 215.53 | **0.538×** | 0.541× | 0.802× | **0.654×** | 1.003× | **0.994×** | **0.671×** | **0.986×** |
| `pprint_pformat` | 2080.24 | 2404.51 | 1534.45 | 1532.98 | **0.737×** | 0.758× | 0.925× | **0.638×** | **0.978×** | **0.972×** | **0.797×** | 0.999× |
| `argparse_many_optionals` | 0.68 | 0.80 | 0.73 | 0.74 | **1.082×** | 1.078× | 1.155× | **0.920×** | 1.001× | 1.003× | **0.937×** | 1.007× |
| `bpe_tokeniser` | 4834.35 | 5337.33 | 4355.95 | 4346.13 | **0.899×** | 0.903× | 1.042× | **0.814×** | **0.991×** | **0.995×** | **0.863×** | 0.998× |
| `networkx_k_core` | N/A* | 2411.11 | 2276.27 | 2275.52 | N/A | N/A | N/A | **0.944×** | **0.923×** | N/A | N/A | 1.000× |
| **GEOMEAN (Other 8)** | | | | | **0.841× (7)** | 0.844× (7) | 1.003× (7) | **0.791× (8)** | **0.996× (8)** | **0.997× (7)** | **0.838× (7)** | 1.002× (8) |
| **GEOMEAN (ALL 16)** | | | | | **0.761× (14)** | **0.776× (14)** | **0.906× (14)** | **0.755× (16)** | **0.984× (16)** | **0.981× (14)** | **0.840× (14)** | **0.998× (16)** |

*\*`baseline-default` lacks `_sqlite3` / `_bz2` (all 16/16 run on `golden87` & `tj95-release`, where **16/16 apps beat `golden87`!**). †Watch items: `sqlglot_optimize` (`+4.2%`, 3 hot generators stopped compiling) and `hexiom` (`on/off=1.109×`, short-trip trace thrash).*

- **Trajectory (`ALL 14 / Base`):** `0.906× (S6) → 0.864× (I1) → 0.834× (I2) → 0.806× (I3) → 0.776× (I4) →` **`0.761× (I5)`** (**−16.0% cumulative**).
- **`TRACE=off` vs `baseline`:** Core 8 = `0.694×`, Other 8 = `0.839×`, **ALL 14 = `0.763×`** (**−1.5% raw vs I4-off**).
- **Iter 5 vs Iter 4 (`G87`-norm, all 16 apps):** Core 8 = **`0.955×` (−4.5%)**, Other 8 = **`0.972×` (−2.8%)**, **ALL 16 = `0.963×` (−3.7%)**.

---

## 2. 29 Canonical Kernels (Quiet CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | **I5 / Base** | I4 / Base | I3 / Base | S6 / Base | **I5 / G87** | **I5 / I4 (base-norm)** | **I5 / S6 (base-norm)** | I5-off / Base | I5 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.480× (2.09×)** | 0.480× | 0.495× | 0.525× | **0.544×** | **0.999× (−0.1%)** | **0.914× (−8.6%)** | **0.669×** | 0.717× |
| **28 Kernels (excl. `unpack_sequence`)** | **0.568× (1.76×)** | 0.568× | 0.586× | 0.623× | **0.646×** | **0.999× (−0.1%)** | **0.912× (−8.8%)** | **0.617×** | 0.919× |

<details>
<summary>Per-kernel ratios vs baseline, golden87, and Iter 4 (all 29 kernels)</summary>

| Kernel | I5 / Base | I4 / Base | I5 / I4 (bn) | I5 / G87 | I5-off / Base | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `richards` | **0.245×** | 0.272× | **−9.7%** | 0.431× | 0.246× | 0.997× |
| `comprehensions` | **0.753×** | 0.789× | **−4.5%** | 0.708× | 0.760× | 0.990× |
| `deepcopy_reduce` | **0.731×** | 0.761× | **−3.9%** | 0.745× | 0.710× | 1.030× |
| `nqueens` | **0.791×** | 0.818× | **−3.3%** | 0.751× | 0.777× | 1.019× |
| `raytrace` | **0.355×** | 0.365× | **−2.9%** | 0.447× | 0.356× | 0.997× |
| `coroutines` | **0.780×** | 0.799× | **−2.4%** | 0.790× | 0.786× | 0.993× |
| `json_dumps` | **0.875×** | 0.892× | **−1.8%** | 0.853× | 0.858× | 1.020× |
| `xml_etree_parse` | **0.845×** | 0.859× | **−1.7%** | 0.936× | 0.850× | 0.994× |
| `deltablue` | **0.538×** | 0.547× | **−1.7%** | 0.550× | 0.800× | 0.672× |
| `xml_etree_generate` | **0.652×** | 0.663× | **−1.7%** | 0.774× | 0.635× | 1.026× |
| `json_loads` | **0.837×** | 0.850× | **−1.6%** | 0.949× | 0.848× | 0.987× |
| `xml_etree_iterparse` | **0.763×** | 0.774× | **−1.4%** | 0.832× | 0.785× | 0.972× |
| `logging_simple` | **0.772×** | 0.782× | **−1.4%** | 0.774× | 0.756× | 1.020× |
| `nbody` | **0.145×** | 0.147× | **−1.4%** | 0.233× | 0.269× | 0.539× |
| `unpack_sequence` | **0.004×** | 0.004× | **−1.0%** | 0.004× | 6.280× | 0.001× |
| `fannkuch` | **0.689×** | 0.695× | **−0.8%** | 0.746× | 0.699× | 0.986× |
| `go` | **0.696×** | 0.699× | **−0.5%** | 0.763× | 0.710× | 0.980× |
| `spectral_norm` | **0.056×** | 0.056× | **−0.5%** | 0.106× | 0.200× | 0.280× |
| `unpickle` | **0.887×** | 0.891× | **−0.4%** | 0.949× | 0.882× | 1.006× |
| `xml_etree_process` | **0.690×** | 0.691× | −0.1% | 0.788× | 0.654× | 1.055× |
| `logging_silent` | 0.452× | 0.451× | +0.3% | 0.476× | 0.379× | 1.194× |
| `logging_format` | 0.816× | 0.810× | +0.8% | 0.763× | 0.808× | 1.010× |
| `pickle` | 1.006× | 0.991× | +1.5% | 0.999× | 0.990× | 1.016× |
| `deepcopy` | 0.785× | 0.771× | +1.8% | 0.751× | 0.752× | 1.044× |
| `generators` | 0.659× | 0.636× | +3.6% | 0.800× | 0.658× | 1.002× |
| `regex_compile` | 0.753× | 0.721× | +4.4% | 0.786× | 0.756× | 0.996× |
| `float` | 0.273× | 0.260× | +4.8% | 0.447× | 0.395× | 0.691× |
| `deepcopy_memo` | 0.642× | 0.596× | **+7.6%** | 0.632× | 0.639× | 1.005× |
| `chaos` | 0.568× | 0.485× | **+17.1%** | 0.774× | 0.575× | 0.988× |

</details>

- **20 of 29 kernels improved** (led by `richards` −9.7%, `comprehensions` −4.5%, `deepcopy_reduce` −3.9%, `nqueens` −3.3%, `raytrace` −2.9%); **28 of 29 remain `<1.0×` vs CPython** and **29/29 beat `golden87`** (`pickle` at `0.999×` vs G87, `0.990×` off vs Base). Without the `chaos` (`+17.1%`) regression alone, all-29 geomean would be `0.477×`.

---

## 3. Post-Iter-5 Hardware Counters (`perf stat`, Quiet CPU 15), THP & JIT Code Size

*(Pass 1: exact Iter 4 6-event set; Pass 2: non-multiplexed `L1-dcache-load-misses:u` + `dTLB-load-misses:u`.)*

| App | IPC (`I4 → I5`) | **L1i MPKI (`I4 → I5`)** | iTLB MPKI (`I4 → I5`) | **L1D MPKI (I5)** | **dTLB MPKI (I5)** | BrMiss% (`I4 → I5`) | Insns (`I4 → I5`) | JIT Code (`I4 → I5` KB) | THP Huge |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.570 →` **`1.619`** (+3.1%) | `5.12 →` **`5.07`** (−1%) | `0.111 → 0.134` | 23.84 | 0.297 | `1.56 → 1.62%` | `53.00 → 53.93G` (+1.7%) | `4438 → 4755` | **4096 KB** |
| `sqlglot_optimize` | `1.688 →` **`1.735`** (+2.8%) | `4.12 → 4.38` (+6%) | `0.059 →` **`0.056`** | 19.85 | 0.220 | `1.99 → 2.01%` | `2.83 → 3.37G` (**+18.9%**†) | `1563 → 1609` | **4096 KB** |
| `argparse_many_optionals` | `1.328 →` **`1.357`** (+2.2%) | `5.26 →` **`5.00`** (−5%) | `0.223 → 0.315` | 26.93 | 0.369 | `3.49 → 3.50%` | `1.27 → 1.31G` (+3.4%) | `917 → 684` | **4096 KB** |
| `pprint_pformat` | `1.984 →` **`2.053`** (+3.5%) | `7.89 →` **`7.12`** (**−10%**) | `0.060 →` **`0.002`** (**−97%**) | 5.72 | 0.096 | `0.25 → 0.26%` | `88.31 →` **`86.39G`** (**−2.2%**) | `395 → 421` | **4096 KB** |
| `django_template` | `1.604 →` **`1.633`** (+1.8%) | `5.33 →` **`5.03`** (−6%) | `0.108 → 0.177` | 27.88 | 0.256 | `1.74 → 1.82%` | `4.16 → 4.18G` (+0.4%) | `1139 → 1249` | **4096 KB** |
| `dulwich_log` | `1.212 →` **`1.245`** (+2.7%) | `6.44 →` **`6.32`** (−2%) | `0.478 → 0.554` | 31.50 | 0.401 | `3.12 →` **`3.03%`** | `2.19 → 2.21G` (+0.8%) | `660 → 687` | **4096 KB** |
| `sqlalchemy_declarative` | `1.272 →` **`1.306`** (+2.7%) | `6.17 →` **`5.88`** (−5%) | `0.193 → 0.230` | 26.43 | 0.577 | `3.61 → 3.64%` | `5.16 → 5.29G` (+2.5%) | `2921 →` **`2817`** | **4096 KB** |
| `sympy_expand` | `1.601 →` **`1.620`** (+1.2%) | `6.54 →` **`6.14`** (−6%) | `0.117 →` **`0.102`** | 22.20 | 0.236 | `1.46 →` **`1.45%`** | `18.59 → 18.63G` (+0.2%) | `1842 → 2229` | **4096 KB** |
| `tomli_loads` | `2.309 →` **`2.342`** (+1.4%) | `4.79 →` **`4.19`** (**−13%**) | `0.016 → 0.026` | 15.40 | 0.107 | `0.35 → 0.37%` | `32.03 →` **`31.87G`** (−0.5%) | `548 → 589` | **4096 KB** |
| `mako` | `2.277 → 2.158` (−5.2%) | `1.05 → 1.16` (+10%) | `0.030 → 0.038` | 10.71 | 0.123 | `1.04 → 1.28%` | `3.25 →` **`2.78G`** (**−14.4%**) | `885 → 915` | **4096 KB** |
| *`networkx_k_core` (extra)* | **0.914** | 3.96 | 0.024 | 20.31 | **2.006** | 0.82% | 46.85G | 1264 | **4096 KB** |
| *`hexiom` (`TRACE=on`)* | **1.736** | 2.24 | 0.054 | 16.25 | 0.200 | 2.44% | 1.248G | 693 | **4096 KB** |
| *`hexiom` (`TRACE=off`)* | **1.825** (+5.1%) | **2.02** (−10%) | 0.060 | **14.22** (−13%) | **0.159** (−21%) | 2.44% | **1.183G** (−5.2%) | 693 | **4096 KB** |

**Key Hardware Takeaways:**
- **64B Frame + `_Py_NO_GC_HEAD` + Lazy `instr_ptr` delivered broad microarchitectural gains:** IPC improved on **9/10 apps** (`+1.2%` to `+3.5%`) and L1i MPKI dropped on **8/10 apps** (`tomli` −12.6%, `pprint` −9.7%, `sympy` −6.1%, `django` −5.6%), while **all 13/13 runs retained 4,096 KB (2 × 2 MiB THP)**.
- **Code size grew modestly (+4–10% on most apps, +21% on `sympy_expand`)** from inlining dict/list/tuple/isinstance fast paths — yet L1i MPKI *still fell* because cold `MJPcWord` eliminated hot `movabs; mov [r13+0x20]` sequences!
- **`networkx_k_core` is memory/TLB-bound:** `IPC = 0.914` and **`dTLB MPKI = 2.006`** (4–20× higher than other apps), confirming graph-dict pointer chasing dominates even after `-7.7%` speedup.
- **`hexiom` `TRACE=off` beats `TRACE=on` on every counter:** `−5.2%` fewer instructions, `+5.1%` higher IPC, `−13%` L1D MPKI, `−21%` dTLB MPKI.

---

## 4. Post-Iter-5 `perf record -F 997 -e cycles:u` Cycle Buckets & Top 25 C Symbols

### 4.1 Per-App Cycle Profile (Iter 5, `TRACE=on`) & Evolution (Stage 6 → Iter 4 → Iter 5)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | `ir_tail_*` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | 12.5% | 0.9% | 13.4% | 8.8% | 20.8% | 23.9% | **12.3%** | 8.9% | 12.5% | 10.80% |
| `mako` | 4.8% | 13.9% | 18.7% | 0.2% | 5.0% | 49.6% | **10.2%** | 5.7% | 10.6% | 1.22% |
| `django_template` | 16.3% | 3.0% | 19.3% | 4.8% | 13.5% | **18.6%** | 14.9% | 11.5% | 17.6% | 3.55% |
| `dulwich_log` | 20.8% | 0.2% | 21.0% | 2.5% | **11.8%** | 25.8% | 15.6% | 7.3% | 16.6% | **3.44%** |
| `tomli_loads` | **31.3%** | 4.8% | **36.1%** | 2.7% | **6.6%** | 30.0% | **13.1%** | 2.0% | 9.5% | **0.46%** |
| `sympy_expand` | 16.3% | 1.5% | 17.8% | 11.5% | 16.4% | 23.4% | 12.9% | 4.8% | 12.5% | 2.71% |
| `docutils` | 13.6% | 0.7% | 14.3% | 11.0% | 16.9% | 29.4% | **15.6%** | 4.0% | 10.1% | 9.60% |
| `sqlglot_optimize` | 14.4% | 0.3% | 14.7% | 5.6% | **19.7%**† | **20.1%** | **15.8%** | 11.6% | 12.3% | **12.08%**† |
| `argparse_many_optionals`* | 1.7% | 0.4% | 2.1% | 1.8% | 15.2% | 12.9% | 11.6% | 27.1% | 29.2% | 6.66% |
| `pprint_pformat` | **28.4%** | 0.0% | 28.4% | 5.6% | 16.3% | 31.1% | **11.6%** | 0.5% | 7.0% | 7.48% |
| **Iter 5 10-APP MEAN** | **16.02%** | **2.58%** | **18.59%** | **5.43%** | **14.21%** | **26.47%** | **13.36%** | **8.35%** | **13.79%** | **5.80%** |
| *Iter 4 10-APP MEAN* | *16.62%* | *3.25%* | *19.87%* | *5.72%* | *14.04%* | *28.49%* | *14.69%* | *6.13%* | *11.17%* | *5.00%* |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (I5 − I4, 10-app)** | **−0.61 pp** | −0.67 pp | **−1.28 pp** | **−0.29 pp** | +0.17 pp | **−2.02 pp** | **−1.33 pp** | +2.22 pp* | +2.62 pp* | +0.80 pp† |
| **Iter 5 9-APP MEAN (excl. `argparse`*)** | **17.61%** | **2.82%** | **20.43%** | **5.84%** | **14.10%** | **27.98%** | **13.55%** | **6.26%** | **12.07%** | **5.70%** |
| *Iter 4 9-APP MEAN (excl. `argparse`)* | *16.75%* | *3.57%* | *20.32%* | *5.89%* | *13.60%* | *29.34%* | *14.75%* | *5.54%* | *10.68%* | *4.76%* |
| *Extra: `networkx_k_core`* | *14.4%* | *2.1%* | *16.5%* | *3.5%* | *2.6%* | ***55.1%*** | *15.8%* | *0.9%* | *6.1%* | *0.84%* |
| *Extra: `hexiom` (`TRACE=on`)* | *15.2%* | *7.4%* | *22.5%* | *0.8%* | *14.7%* | *15.4%* | *5.0%* | *19.8%* | *21.8%* | *4.08%* |
| *Extra: `hexiom` (`TRACE=off`)* | *20.6%* | *0.0%* | *20.6%* | *1.6%* | *17.3%* | *15.1%* | *6.3%* | *19.4%* | *19.9%* | *6.60%* |

*\*In Iter 5's `perf record`, `argparse_many_optionals` calibrated fewer loops (`0.82G` cycles / `252` samples vs `2.28G` / `580` in Iter 4), amplifying startup+compile in the 10-app mean; the 9-app steady-state mean shows the clean steady-state shift (`Cont/Op −1.36 pp`, `Mem/GC −1.20 pp`, `JIT-M +0.86 pp`, `Compile +0.72 pp`, `Other +1.39 pp`). †`sqlglot_optimize` accounts for `+0.70 pp` of the `+0.80 pp` `ir_tail_*` rise after `Expression.bfs`/`dfs`/`replace_children` stopped compiling. Irreducible C-kernel floor = **`8.97%`** (`9.72%` incl. `unicode_join_values_ascii_fast` `0.75%`); Avoidable `Cont/Op` = **`17.50%`** (`dict_hash_lookup` dropped **`6.14% → 5.18%`**, `list_tuple_deque` **`3.72% → 3.19%`**, `type_isinstance` **`1.22% → 1.06%`**).*

### 4.2 Top 25 Individual Non-JIT C Symbols (10-App Mean `% cycles:u`)

| Rank | Symbol | Bucket | **Iter 5** | Iter 4 | Delta (I5−I4) | Apps ≥0.1% | Notes |
| ---: | --- | --- | ---: | ---: | ---: | ---: | --- |
| 1 | `replace` | `Cont/Op` (Irred) | **1.35%** | 1.24% | +0.11 pp | 3 | `11.53%` `mako` (`str.replace`) |
| 2 | `unicode_replace` | `Cont/Op` (Irred) | **1.15%** | 0.86% | +0.29 pp | 2 | `10.55%` `mako` (arg unpack wrapper) |
| 3 | **`tuple_dealloc`** | `Mem/GC` | **1.02%** | 1.20% | **−0.18 pp** | 9 | **#1 non-irred C symbol** (`1.94%` `sympy`, `1.31%` `sqlglot`) |
| 4 | **`_PyObject_GenericGetAttrValue`** | `Attr` | **0.95%** | 1.05% | **−0.10 pp** | 7 | `2.55%` `docutils`, `1.46%` `sqlglot` |
| 5 | **`mi_free_ex`** | `Mem/GC` | **0.92%** | 1.03% | **−0.11 pp** | 9 | `1.60%` `sqlglot` |
| 6 | **`mi_heap_malloc`** | `Mem/GC` | **0.87%** | 1.06% | **−0.19 pp** | 10 | `2.27%` `sqlglot` |
| 7 | **`_PyObject_MiMalloc`** | `Mem/GC` | **0.80%** | 0.72% | +0.08 pp | 10 | `55.5%` spent in 3 TLS/thread-id guards! |
| 8 | **`unicode_join_values_ascii_fast`** | `Cont/Op` | **0.75%** | N/A | NEW | 4 | Replaced `PyUnicode_Join`+`JoinArray` (`1.17% → 0.19%`); `5.70%` `mako` |
| 9 | `sre_ucs1_match` | `Cont/Op` (Irred) | **0.75%** | 0.76% | −0.01 pp | 1 | `7.42%` `docutils` |
| 10 | **`unicodekeys_lookup_unicode`** | `Cont/Op` | **0.70%** | 0.72% | −0.02 pp | 9 | `1.90%` `tomli` (**`11.25%`** `networkx`!) |
| 11 | **`ir_tail_Return_Empty`** | `Calls` | **0.66%** | 0.36% | +0.30 pp | 7 | `1.82%` `argparse`, `0.93%` `sqlglot` |
| 12 | **`mj_compute_tpl_liveness`** | `Compile` | **0.62%** | 0.30% | **+0.32 pp** | 9 | **NEW #1 compile hotspot** (DOUBLED from Iter 4!) |
| 13 | **`_PyEval_VectorValue`** | `Calls` | **0.54%** | 0.58% | −0.04 pp | 8 | `1.57%` `sympy` |
| 14 | **`dict_lookup_general`** | `Cont/Op` | **0.54%** | 0.47% | +0.06 pp | 7 | `1.87%` `pprint_pformat` |
| 15 | **`_PyIR_Assemble`** | `Compile` | **0.54%** | 0.40% | +0.13 pp | 8 | `2.08%` `argparse` |
| 16 | **`list_dealloc`** | `Mem/GC` | **0.53%** | 0.65% | **−0.12 pp** | 9 | Down −18% |
| 17 | **`PyUnicode_New.part.0`** | `Mem/GC` | **0.52%** | 0.49% | +0.03 pp | 10 | `1.80%` `mako` (still checks tracemalloc global!) |
| 18 | **`_Py_type_getattro_impl`** | `Attr` | **0.49%** | 0.63% | **−0.13 pp** | 6 | `2.18%` `pprint_pformat` (still 2× L1 probes!) |
| 19 | **`ir_tail_Call_Exact`** | `Calls` | **0.48%** | 0.39% | +0.09 pp | 6 | `1.71%` `pprint`, `1.19%` `sqlglot` |
| 20 | **`mj_dom_build`** | `Compile` | **0.48%** | 0.00% | **+0.48 pp** | 8 | **NEW #3 compile hotspot** (8 allocs before `<=2` gate!) |
| 21 | **`_Py_dict_lookup`** | `Cont/Op` | **0.44%** | 0.59% | **−0.14 pp** | 8 | Down −25% via inline dict probe-0 |
| 22 | **`_PyGC_VisitDecref`** | `Mem/GC` | **0.43%** | 0.41% | +0.01 pp | 9 | `1.30%` `docutils`, `3.53%` `networkx` |
| 23 | **`unicode_dealloc`** | `Mem/GC` | **0.42%** | 0.38% | +0.04 pp | 9 | `1.06%` `mako` (`50%` on freelist cap check `cmp rax, 0x3f`) |
| 24 | **`compact_op`** | `Other` (Compile) | **0.42%** | 0.32% | +0.10 pp | 7 | RegCFG compaction helper |
| 25 | **`_PyRop_UnicodeAsciiChar`** | `Cont/Op` | **0.42%** | 0.45% | −0.03 pp | 1 | **`4.21%` of `tomli_loads`** (UCS4 input misses ASCII fast path!) |

*Notable Iteration 5 Eliminations (outside Top 25): `gc_collect_main` **`0.62% → 0.07%` (−89%)**, `_PyUnicode_JoinArray` **`0.69% → 0.15%` (−78%)**, `PyUnicode_Join` **`0.48% → 0.04%` (−92%)**, `mj_dedup_empty_exits` **`0.45% → 0.06%` (−87%)**, `_PyRop_TupleAlloc` **`0.43% → 0.06%` (−86%)**, `PyObject_GC_UnTrack` **`0.17% → 0.04%` (−76%)**, `_PyRop_Bind_builtins_isinstance` **`0.46% → 0.33%` (−28%)**, `_PyType_LookupValueAndVersion` **`0.50% → 0.39%` (−22%)**.*

---

## 5. Top 5 Evidence-Backed Iteration 6 Levers (Path from `0.761×` → `0.50×`)

See [`annotated_asm.md`](annotated_asm.md) for full x86-64 disassembly of every hotspot below.

| Rank | Iteration 6 Lever | Assembly / Profile Evidence | Target Share | Est. 16-App Wall Impact |
| ---: | --- | --- | ---: | ---: |
| **1** | **Direct Native JIT-to-JIT `call` ABI + 2-Arm/Poly Inlining (`15.3% → 35–45%`)** | Still **84.7% of Python calls (`3,173/3,745`) out-of-line**; `endbr64; sub rsp; mov r12/r13; jmp` stubs burn **`17.7%`** of `Variable._resolve_lookup`, **`11.9%`** of `sqlalchemy::_instance`, **`9.6%`** of `_CommitTimeQueue.next`, **`4.5%`** of `tomli::key_value_rule`; `Calls` (`14.21%`) + stubs (`1.46%`) = **`15.67%`**. | **`15.67%`** | **−6% to −9%** |
| **2** | **Fix Iter 5 Regressions (`sqlglot` generator compile + `chaos` + `hexiom` short-trip trace thrash) + Two-Tier Compile Diet** | `sqlglot` `Expression.bfs`/`dfs`/`replace_children` stopped compiling (`ir_tail_*` `5.06%→12.08%`, `insns +18.9%`); `hexiom` `constraint_pass` loops have `89%–117%` exit/iter rates (`on/off=1.109×`, `+5.5%` insns); `mj_dom_build` (`0.48%`) allocates 8 arrays before `<=2` check; `mj_compute_tpl_liveness` doubled (`0.30%→0.62%`). Fast Tier-1 baseline compile + `mj_dom_build` early-exit + trip-count gate in Trace JIT. | **`~14%`** (`Compile`+`ir_tail_*`+thrash) | **−3.5% to −5.5%** |
| **3** | **Fix Post-`own.Close` Slot Forwarding + Unboxed Loop-Iter Indices + Cross-Inline PEA Tuple Sinking** | `docutils::check_line` (`11.8%`), `sqlglot::_norm_args` (`8.0%`), `tomli::get_or_create_nest` (`10.7%`) immediately reload `[r13+off]` right after writing it; `networkx::core_number` (`21.4%`!), `sympy::_expand_hint` (`8.1%`) box iterator indices (`shl 16; shr 16; or 0x10000...`) every step; PEA only fired `10` times across `620` fns leaving `tuple_dealloc` #1 non-irred C symbol (`1.02%`). | **`~10%`** (`JIT-M` RC/slots + `tuple_dealloc`) | **−3% to −5%** |
| **4** | **Inline Polymorphic Attr PIC (`GenericGetAttr` / `type_getattro`) + Inline UCS4 `GetItem.Str` + `dict.get` (`_PyDict_TryGetFastBorrow`) + `unicode_join` Inline Small Copy** | `_PyObject_GenericGetAttrValue` (`0.95%`, `2.55%` `docutils`), `_Py_type_getattro_impl` (`0.49%`, 2× L1 probes on `type`), `_PyRop_UnicodeAsciiChar` (`4.21%` `tomli` — UCS4 input misses ASCII fast path!), `unicode_join_values_ascii_fast` (`5.70%` `mako` — `memcpy@plt` + 6-reg spill on tiny fragments!), `_PyDict_TryGetFastBorrow` (`12.84%` `networkx`!). | **`~11%`** (`Attr` `5.4%` + `dict`/`str` `5.5%`) | **−3% to −5%** |
| **5** | **Inline `r12`-Direct `mi_heap_malloc` / `PyObject_Free` Fast Path + `list_dealloc` Non-GC Skip + Eliminate `_PyObject_MiMalloc` TLS Triple-Check** | `_PyObject_MiMalloc` (`0.80%`) burns `55.5%` on 3 TLS guards; `mi_heap_malloc` (`0.87%`) + `mi_free_ex` (`0.92%`) + `list_dealloc` (`0.53%`) + `PyUnicode_New`/`dealloc` (`0.94%`) = `4.06%`; plus card-mark coalescing (`sqlalchemy::BaseRow.__init__` `14.05%`). | **`~5.5%`** (`Mem/GC` hot slice) | **−2% to −3.5%** |

**Combined Iteration 6 Projection:** **`0.761× → ~0.58–0.62×`** (with Core 8 approaching **`~0.50–0.55×`**!).
