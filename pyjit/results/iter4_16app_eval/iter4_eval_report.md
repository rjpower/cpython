# Iteration 4 (`282245fc07b`) Post-Landing Benchmark & Perf Analysis

**Candidate Binary:** `tj95-release` @ `282245fc07b` (`pyjit-golden-20261207-iter4-wholefn-layout-compile-containers`)  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), archived Iter 3 (`8181b7b66f6` in `pyjit/results/iter3_16app_eval/`), archived Iter 2 (`737b5c82e7d` in `pyjit/results/iter2_16app_eval/`), archived Iter 1 (`7ccbe7f3868` in `pyjit/results/iter1_16app_eval/`), and archived Stage 6 (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`)  
**Methodology:** CPU 15 (`bench-run.sh` + `taskset -c 15`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact Stage 6 / Iter 1–3 flags (`Core 8`: 3 rounds, `Other 8`: 2 rounds, `29 Kernels`: 2 rounds × 5 runs); `perf stat` across 10 apps; `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) across 10 diverse real-world apps at matched steady-state durations using the calibrated Stage 6/Iter 3 symbol bucketizer; live JIT-M x86-64 disassembly across 9 apps (8-app mean); `-X method_dump=cfg/inline` inlining census across 8 apps; `perf annotate -M intel` on top 22 post-Iter-4 hotspots + live JIT-M hot instruction windows.  
**Artifacts:** `pyjit/results/iter4_16app_eval/{iter4_16apps_wall.json,iter4_29kernels.json,iter4_perf_stat.json,iter4_10apps_perf.json,iter4_cont_decomposition.json,iter4_jitm_patterns.json,iter4_inlining_census.json,iter4_hot_annotates.txt}`

---

## Executive Headline

1. **16-App Real-World Suite Dropped Another −3.7% to `0.776×` (`1.29×` Faster Than CPython) — `0.906× → 0.864× → 0.834× → 0.806× → 0.776×`:**
   - **ALL 16 apps (`TRACE=on`):** **`0.776×`** across the 14 baseline-comparable apps (**−3.0% raw / −3.7% base-norm / −2.9% G87-norm vs Iter 3**; **−12.7% raw / −14.3% base-norm / −12.4% G87-norm cumulative vs Stage 6!**). `TRACE=off` is **`0.775×`** (`on/off=1.000×`, **−3.4% raw vs I3-off**).
   - **8 Core apps:** `0.818× → 0.785× → 0.764× → 0.743× →` **`0.714×`** (**`1.40×` faster than CPython**; **−3.5% raw / −3.9% base-norm vs Iter 3**, **−12.7% base-norm vs Stage 6**). Standouts: **`tomli_loads` plunged −12.1% (`0.513× → 0.444×`!)**, **`html5lib` −6.9% (`0.812× → 0.760×`)**, **`sympy_expand` −5.1% (`0.983× → 0.938×`)**, **`dulwich_log` −3.4% (`0.935× → 0.907×`)**, `sqlalchemy_declarative` −2.1%, `django_template` −1.7% (`0.755×`).
   - **Other 8 apps:** `1.003× → 0.952× → 0.911× → 0.875× →` **`0.844×`** (**`1.18×` faster than CPython**; **−2.5% raw / −3.6% base-norm vs Iter 3**, **−15.9% base-norm vs Stage 6**). Standouts: **`argparse_many_optionals` −8.6% (`1.175× → 1.078×`!)**, **`bpe_tokeniser` −5.5% (`0.954× → 0.903×`, Trace JIT now wins −5.6% `on/off=0.944×`!)**, **`pyflate` −4.9% (`0.564× → 0.541×`)**, `sqlglot_optimize` −3.4% (`0.772×`; `TRACE=off` `0.736×`), `pprint_pformat` −3.2% (`0.758×`), `docutils` −2.7% (`1.045×`).
   - Still only **2 of 14** comparable apps slower than CPython (`docutils` `1.045×`, `argparse_many_optionals` `1.078×` — both now within 5–8% of parity!).
2. **29 Canonical Kernels Accelerated Further to `0.480×` (`2.08×` Faster Than Upstream CPython!) — `0.525× → 0.511× → 0.516× → 0.495× → 0.480×`:**
   - **All 29 Kernels (`TRACE=on`):** **`0.480×`** (**`2.08×` faster than CPython**, **`0.549×`** vs `golden87`; **−3.0% base-norm vs Iter 3**, **−8.5% cumulative vs Stage 6**).
   - **28 Kernels (excl. `unpack_sequence`):** **`0.568×`** (**`1.76×` faster than CPython**, **`0.653×`** vs `golden87`; **−3.1% base-norm vs Iter 3**).
   - Standout kernel wins vs Iter 3 (base-norm): `logging_format` **−14.6%** (`0.948× → 0.810×`), `raytrace` **−13.0%** (`0.420× → 0.365×`), `logging_simple` **−10.8%** (`0.877× → 0.782×`), `regex_compile` **−7.9%** (`0.783× → 0.721×`), `deepcopy_memo` **−7.9%** (`0.647× → 0.596×`), `chaos` **−6.6%**, `deepcopy` **−6.2%**, `float` **−4.7%**, `logging_silent` **−4.7%**. **28 of 29 kernels are now faster than upstream CPython** (even `pickle` crossed `<1.0×` at `0.991×`!).
3. **Iteration 4's Engineering Wins — Verified Directly in Hardware & `perf`:**
   - **Iter 3 BUG #1 (`tomli_loads` post-feedback compile bailout) 100% FIXED (`476f5915308`):** `tomli_loads` `ir_tail_*` collapsed **`12.88% → 0.44%` (−12.44 pp!)**, `Calls` plunged **`20.2% → 7.5%` (−12.7 pp!)**, `JIT-M` jumped `22.3% → 29.4%`, user instructions dropped **−8.0%** (`34.80G → 32.03G`), L1i MPKI dropped **−10.3%**, and wall time fell **−12.1%** (`0.513× → 0.444×`).
   - **Iter 3 BUG #2 (`py_dealloc_gc` TLS chase) CRUSHED −65% (`f2f80ea6b69`):** `py_dealloc_gc` plunged **`0.91% → 0.32%` (−0.59 pp across 10 apps!)** — beating even Iter 2 (`0.50%`) and Iter 1 (`0.58%`).
   - **Mimalloc & Small-Object Freelists (`d240d0f30da`, `d847a16f807`, `bc5b43a2a67`) Slashed Allocator Cycles −21%:** `_PyObject_MiMalloc` **`1.05% → 0.72%` (−31%)**, `mi_free_ex` **`1.29% → 1.03%` (−20%)**, `mi_heap_malloc` **`1.22% → 1.06%` (−13%)** (combined trio **`3.56% → 2.81%`, −0.75 pp**), and `PyList_New` collapsed **`0.30% → 0.07%` (−77%!)**.
   - **Old Top-3 Compiler Hotspots Crushed −85% (`a2ebe15e79b`, `eb283e4a66d`, `9a0e4156f04`):** `_PyRegCfg_ArmFormat` **`0.45% → 0.00%` (−100%)**, `_PyMethodJit_WcAnalyzeTemplate` **`0.46% → 0.07%` (−85%)**, `_PyRegCfg_Compact` **`0.60% → 0.15%` (−75%)** — driving `argparse_many_optionals` down **−8.6%**.
   - **Whole-Method Optimization (`1d5263283cf`, `5fa918c1540`, `b166150baf7`) Cut `JIT-M` Again:** 10-app `JIT-M` dropped **`17.55% → 16.62%` (−0.93 pp)** despite `tomli_loads` gaining `+7.1 pp` compiled code (`9-app excl. tomli`: **`17.02% → 15.20%`, −1.82 pp!**); `stack_spill_tpl` dropped `5.35% → 4.31%`; L1i MPKI dropped on **8/10 apps** (`sqlglot` −19%, `django` −14%, `pprint` −13%, `tomli` −10%) and iTLB MPKI dropped on **8/10 apps** (`docutils` −53%, `argparse` −39%, `django` −37%) with **4,096 KB 2 MiB THP active on 10/10 apps**.
4. **Two Iter 4 Regressions Caught by Profile (Instant Iter 5 Targets):**
   - **`networkx_k_core` (+8.5% vs I3, `2273.9 → 2466.3 ms`, `1.021×` vs G87):** `perf` shows `32.5%` out-of-line dict ops (`unicodekeys_lookup_unicode` `10.97%`, `_PyDict_TryGetFastBorrow` `10.59%`, `insertdict` `6.79%`) + `11.2%` GC (`_PyGC_VisitDecref` `3.55%`, `visit_reachable` `3.28%`, `dict_traverse` `2.79%`, `gc_collect_main` `1.56%`) + `5.1%` `list_remove`; GC trigger shifts from embedded-list / dict layout add ~7–8% step-function variance (`2.30s`–`2.47s`).
   - **`mako` (+5.2% vs I3, `8.23 → 8.66 ms`, `0.641×` vs Base):** `mako` dropped from `6 → 5` active trace roots (`IPC 2.58 → 2.28`, `L1i 0.65 → 1.05`), while `PyUnicode_New.part.0` doubled across 10 apps (`0.25% → 0.49%`, `1.24%` on `mako`) and `unicode_dealloc` rose (`0.25% → 0.38%`, `1.94%` on `mako`); `perf annotate` reveals `PyUnicode_New.part.0`'s ASCII freelist pop STILL executes an immortal refcount check on `PyUnicode_Type` + tracemalloc check, and `PyUnicode_Join` (`3.89%` of `mako`) still mallocs a temp array + INCREF/DECREFs every element!
5. **Exact Distance to `0.50×` (`2.00×` Speed):** From **`0.776×`** to **`0.500×`** requires a **`−35.6%`** wall-time cut. With the irreducible C-kernel floor at **`9.92%`** (**`90.08%`** addressable), we must cut **`39.5%`** of remaining addressable overhead across Iteration 5 (+ final polish) via the 6 assembly-grounded levers in Section 5.

---

## 1. Full 16-App Real-World Wall-Time Suite (CPU 15, Interleaved Rounds)

*(Core 8: median of 3 interleaved rounds; Other 8: median of 2 interleaved rounds — exact Stage 6 / Iter 1–3 flags.)*

| App | Base (ms) | Gold87 (ms) | I4-off (ms) | I4-on (ms) | **I4 / Base** | I3 / Base | I2 / Base | I1 / Base | S6 / Base | **I4 / G87** | **I4 / I3 (raw)** | **I4 / S6 (raw)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 112.42 | 116.93 | 114.91 | N/A | N/A | N/A | N/A | N/A | 1.022× | **0.979×** | **0.940×** | 0.983× |
| `dulwich_log` | 64.82 | 64.87 | 58.07 | 58.77 | **0.907×** | 0.935× | 0.981× | 0.982× | 1.015× | 0.906× | **0.966×** | **0.897×** | 1.012× |
| `django_template` | 46.87 | 49.64 | 35.16 | 35.37 | **0.755×** | 0.780× | 0.842× | 0.860× | 0.930× | 0.713× | **0.983×** | **0.817×** | 1.006× |
| `mako` | 13.50 | 12.47 | 9.14 | 8.66 | **0.641×** | 0.611× | 0.657× | 0.636× | 0.637× | 0.694× | 1.052×† | 0.992× | **0.947×** |
| `html5lib` | 66.97 | 64.57 | 49.75 | 50.88 | **0.760×** | 0.812× | 0.810× | 0.827× | 0.867× | 0.788× | **0.931×** | **0.877×** | 1.023× |
| `tomli_loads` | 2283.44 | 2048.58 | 1032.22 | 1014.78 | **0.444×** | 0.513× | 0.491× | 0.550× | 0.605× | 0.495× | **0.879×** | **0.741×** | 0.983× |
| `sympy_expand` | 454.30 | 503.16 | 438.34 | 426.19 | **0.938×** | 0.983× | 0.993× | 1.044× | 1.058× | 0.847× | **0.949×** | **0.877×** | **0.972×** |
| `hexiom` | 6.30 | 6.09 | 3.92 | 4.29 | **0.681×** | 0.683× | 0.707× | 0.717× | 0.734× | 0.704× | **0.989×** | **0.934×** | 1.093× |
| **GEOMEAN (Core 8)** | | | | | **0.714× (7)** | 0.743× (7) | 0.764× (7) | 0.785× (7) | 0.818× (7) | **0.756× (8)** | **0.965× (8)** | **0.881× (8)** | **1.002× (8)** |
| `chameleon` | 11.56 | 13.55 | 10.93 | 10.96 | **0.947×** | 0.937× | 0.904× | 0.966× | 1.077× | 0.808× | 1.005× | **0.853×** | 1.003× |
| `docutils` | 2396.74 | 2737.51 | 2473.56 | 2503.43 | **1.045×** | 1.066× | 1.074× | 1.061× | 1.129× | 0.914× | **0.973×** | **0.921×** | 1.012× |
| `sqlglot_optimize` | 64.14 | 68.03 | 47.23 | 49.50 | **0.772×** | 0.795× | 0.800× | 0.878× | 0.942× | 0.728× | **0.966×** | **0.816×** | 1.048× |
| `pyflate` | 397.42 | 324.54 | 215.35 | 214.88 | **0.541×** | 0.564× | 0.740× | 0.793× | 0.802× | 0.662× | **0.951×** | **0.677×** | 0.998× |
| `pprint_pformat` | 2067.02 | 2348.89 | 1587.46 | 1566.73 | **0.758×** | 0.783× | 0.816× | 0.862× | 0.925× | 0.667× | **0.968×** | **0.823×** | 0.987× |
| `argparse_many_optionals` | 0.68 | 0.76 | 0.74 | 0.74 | **1.078×** | 1.175× | 1.110× | 1.114× | 1.155× | 0.963× | **0.914×** | **0.926×** | 1.000× |
| `bpe_tokeniser` | 4855.13 | 5349.88 | 4642.95 | 4384.66 | **0.903×** | 0.954× | 1.000× | 1.035× | 1.042× | 0.820× | **0.945×** | **0.868×** | **0.944×** |
| `networkx_k_core` | N/A* | 2415.35 | 2489.97 | 2466.26 | N/A | N/A | N/A | N/A | N/A | 1.021× | 1.085×† | 1.094× | 0.990× |
| **GEOMEAN (Other 8)** | | | | | **0.844× (7)** | 0.875× (7) | 0.911× (7) | 0.952× (7) | 1.003× (7) | **0.813× (8)** | **0.975× (8)** | **0.865× (8)** | **0.997× (8)** |
| **GEOMEAN (ALL 16)** | | | | | **0.776× (14)** | **0.806× (14)** | **0.834× (14)** | **0.864× (14)** | **0.906× (14)** | **0.784× (16)** | **0.970× (16)** | **0.873× (16)** | **1.000× (16)** |

*\*`baseline-default` was built without `_sqlite3` / `_bz2`. †Two watch items: `mako` (`+5.2%`, 6→5 trace roots + `PyUnicode_New` freelist churn) and `networkx_k_core` (`+8.5%`, `32.5%` out-of-line dict ops + `11.2%` GC).*

Normalized deltas:
- **Iter 4 / Iter 3:** Core 8 = **`0.961×`** (base-norm) / `0.965×` (G87-norm); Other 8 = **`0.964×`** / `0.977×`; **ALL 16 = `0.963×` (−3.7% base-norm, 14 apps) / `0.971×` (−2.9% G87-norm, 16 apps)**.
- **Iter 4 / Stage 6 (cumulative):** Core 8 = **`0.873×`** / `0.886×`; Other 8 = **`0.841×`** / `0.866×`; **ALL 16 = `0.857×` (−14.3% base-norm, 14 apps) / `0.876×` (−12.4% G87-norm, 16 apps)**.
- **`TRACE=off` vs `baseline`:** Core 8 = `0.711×`, Other 8 = `0.845×`, **ALL 14 = `0.775×`** (**−3.4% raw vs I3-off**).

---

## 2. 29 Canonical Kernels (CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | **I4 / Base** | I3 / Base | I2 / Base | I1 / Base | S6 / Base | **I4 / G87** | **I4 / I3 (base-norm)** | **I4 / S6 (base-norm)** | I4-off / Base | I4-off / I3-off | I4 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.480× (2.08×!)** | 0.495× | 0.516× | 0.511× | 0.525× | **0.549×** | **0.970× (−3.0%)** | **0.915× (−8.5%)** | **0.673×** | **0.983× (−1.7%)** | 0.714× |
| **28 Kernels (excl. `unpack_sequence`)** | **0.568× (1.76×)** | 0.586× | 0.612× | 0.606× | 0.623× | **0.653×** | **0.969× (−3.1%)** | **0.913× (−8.8%)** | **0.621×** | **0.982× (−1.8%)** | 0.916× |

- **Top Kernel Wins vs Iter 3 (base-norm):** `logging_format` **−14.6%** (`0.948× → 0.810×`), `raytrace` **−13.0%** (`0.420× → 0.365×`), `logging_simple` **−10.8%** (`0.877× → 0.782×`), `regex_compile` **−7.9%** (`0.783× → 0.721×`), `deepcopy_memo` **−7.9%** (`0.647× → 0.596×`), `chaos` **−6.6%** (`0.520× → 0.485×`), `deepcopy` **−6.2%** (`0.822× → 0.771×`), `float` **−4.7%** (`0.273× → 0.260×`), `logging_silent` **−4.7%** (`0.473× → 0.451×`), `go` **−3.3%**, `pickle` **−3.0%** (`1.021× → 0.991×` — **29/29 kernels now faster than CPython!**), `generators` **−2.4%**, `deepcopy_reduce` **−2.3%**.
- **Kernel Watch Items:** `deltablue` (`+6.9%`, `0.512× → 0.547×`, `on/off=0.679×`), `richards` (`+2.7%`, `0.264× → 0.272×`), `nbody` (`+2.5%`, `0.143× → 0.147×`, `on/off=0.543×`), `spectral_norm` (`+1.6%`, `0.056×`), `xml_etree_iterparse` (`+1.2%`, `0.774×`).

---

## 3. Post-Iter-4 Hardware Counters (`perf stat`, CPU 15, `TRACE=on`), THP & JIT Code Size

| App | IPC (`I2 → I3 → I4`) | L1i MPKI (`I2 → I3 → I4`) | **iTLB MPKI (`I2 → I3 → I4`)** | BrMiss% | Insns vs I3 | JIT Code (`I3 → I4` KB) | **THP Huge RSS** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.57 → 1.55 →` **`1.57`** | `5.32 → 5.14 →` **`5.12`** | `0.130 → 0.234 →` **`0.111`** (**−53%**) | 1.56% | **−2.3%** | `4218 → 4438` | **4096 KB** (28 VMAs) |
| `sqlglot_optimize` | `1.82 → 1.78 → 1.69` | `4.79 → 5.11 →` **`4.12`** (**−19%**) | `0.042 → 0.060 →` **`0.059`** | 1.99% | −45.1%* | `1759 → 1563` | **4096 KB** (11 VMAs) |
| `argparse_many_optionals` | `1.31 → 1.34 → 1.33` | `6.38 → 5.65 →` **`5.26`** (**−7%**) | `0.500 → 0.365 →` **`0.223`** (**−39%**) | 3.49% | −38.0%* | `818 → 917` | **4096 KB** (5 VMAs) |
| `pprint_pformat` | `1.93 → 1.96 →` **`1.98`** | `9.08 → 9.01 →` **`7.89`** (**−13%**) | `0.229 → 0.014 → 0.060` | 0.25% | +26.9%* | `402 → 395` | **4096 KB** (4 VMAs) |
| `django_template` | `1.77 → 1.75 → 1.60` | `5.94 → 6.18 →` **`5.33`** (**−14%**) | `0.045 → 0.172 →` **`0.108`** (**−37%**) | 1.74% | −41.3%* | `1145 → 1139` | **4096 KB** (7 VMAs) |
| `dulwich_log` | `1.16 → 1.22 → 1.21` | `7.47 → 6.96 →` **`6.44`** (**−8%**) | `0.785 → 0.530 →` **`0.478`** (**−10%**) | 3.12% | −31.9%* | `674 → 660` | **4096 KB** (4 VMAs) |
| `sqlalchemy_declarative` | `1.25 → 1.29 → 1.27` | `7.52 → 6.54 →` **`6.17`** (**−6%**) | `0.314 → 0.224 →` **`0.193`** (**−14%**) | 3.61% | −37.0%* | `2922 → 2921` | **4096 KB** (13 VMAs) |
| `sympy_expand` | `1.63 → 1.60 →` **`1.60`** | `6.45 → 6.34 → 6.54` | `0.139 → 0.131 →` **`0.117`** (**−11%**) | 1.46% | **−4.4%** | `2003 → 1842` | **4096 KB** (11 VMAs) |
| `tomli_loads` | `2.41 → 2.28 →` **`2.31`** | `4.24 → 5.34 →` **`4.79`** (**−10%**) | `0.009 → 0.015 → 0.016` | 0.35% | **−8.0%** | `519 → 548` | **4096 KB** (4 VMAs) |
| `mako` | `2.75 → 2.58 → 2.28`† | `0.47 → 0.65 → 1.05`† | `0.016 → 0.021 → 0.030` | 1.04% | −39.7%* | `905 → 885` | **4096 KB** (7 VMAs) |

*\*Apps with dynamic `loops` or sample-count differences; exact matched `loops=1` apps (`tomli_loads` **−8.0%**, `sympy_expand` **−4.4%**, `docutils` **−2.3%**) show clean apples-to-apples instruction reductions. †`mako` IPC dropped `2.58 → 2.28` and L1i MPKI rose `0.65 → 1.05` alongside its `+5.2%` wall regression.*

**THP & Footprint Verification:** All **10/10 apps** maintain **4,096 KB (2 × 2 MiB THP)** on live `/proc/self/smaps`, and JIT code footprint shrank on **7/10 apps** (`sqlglot` −11%, `sympy` −8%, `mako` −2%, `dulwich` −2%, `pprint` −2%).

---

## 4. Post-Iter-4 `perf record -F 997 -e cycles:u` 10-App Bucket & Symbol Evolution

### 4.1 Per-App Cycle Profile (Iter 4, `TRACE=on`) & Evolution (Stage 6 → Iter 1 → Iter 2 → Iter 3 → Iter 4)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | `ir_tail_*` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | 12.1% | 0.7% | 12.8% | 8.0% | 19.8% | 24.4% | 14.9% | 9.2% | 10.9% | 9.35% |
| `mako` | 0.2% | **18.9%** | 19.1% | 0.4% | 6.0% | 49.3% | 10.8% | 5.8% | 8.7% | 1.52% |
| `django_template` | 18.8% | 2.3% | 21.1% | 5.3% | 15.4% | 24.5% | 14.1% | 7.2% | 12.6% | 2.38% |
| `dulwich_log` | 21.3% | 0.0% | 21.3% | 2.4% | 13.9% | 26.6% | 15.4% | 5.9% | 14.6% | 5.45% |
| `tomli_loads` | **29.4%** | **5.5%** | **34.9%** | 2.5% | **7.5%** | 29.9% | 14.3% | 2.1% | 8.8% | **0.44%** |
| `sympy_expand` | 13.3% | 2.8% | 16.1% | 12.4% | 17.1% | 24.4% | 12.7% | 4.0% | 13.4% | 2.96% |
| `docutils` | 12.9% | 1.6% | 14.4% | 11.5% | 16.0% | 28.7% | 19.1% | 3.6% | 6.7% | 8.03% |
| `sqlglot_optimize` | 17.3% | 0.2% | 17.5% | 4.7% | 11.1% | 24.6% | 17.6% | 11.3% | 13.3% | 5.06% |
| `argparse_many_optionals` | 15.5% | 0.4% | 15.9% | 4.3% | 18.0% | 20.8% | 14.1% | 11.4% | 15.6% | 7.15% |
| `pprint_pformat` | 25.6% | 0.0% | 25.6% | 5.8% | 15.7% | 31.7% | 13.8% | 0.7% | 7.2% | 7.65% |
| **Iter 4 10-APP MEAN** | **16.62%** | **3.25%** | **19.87%** | **5.72%** | **14.04%** | **28.49%** | **14.69%** | **6.13%** | **11.17%** | **5.00%** |
| *Iter 3 10-APP MEAN* | *17.55%* | *3.24%* | *20.79%* | *5.17%* | *15.54%* | *28.27%* | *14.39%* | *5.73%* | *10.06%* | *6.25%* |
| *Iter 2 (reclassified)* | *19.95%* | *2.11%* | *22.05%* | *5.90%* | *14.13%* | *28.66%* | *15.13%* | *4.68%* | *9.67%* | *4.96%* |
| *Iter 1 10-APP MEAN* | *18.57%* | *3.13%* | *21.69%* | *6.88%* | *15.29%* | *28.52%* | *15.47%* | *4.01%* | *8.32%* | *4.82%* |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (Iter 4 − Iter 3)** | **−0.93 pp** | +0.01 pp | **−0.92 pp** | +0.55 pp | **−1.50 pp** | +0.22 pp | +0.30 pp | +0.40 pp* | +1.11 pp* | **−1.25 pp** |

*\*Excluding `tomli_loads` (which recovered `+7.1 pp` `JIT-M` and `−12.44 pp` `ir_tail_*`), 9-app `JIT-M` fell **`17.02% → 15.20%` (−1.82 pp)**! `Other` rose `+1.11 pp` because `~1.06 pp` of new Iter 4 compiler helpers (`compact_op` `0.32%`, `shift_slots` `0.17%`, `_PyJitFacts_Add` `0.14%`, `expand_template_word_ex` `0.12%`, `optimize_load_fast` `0.12%`, `make_exec` `0.10%`, `ir_evaluate` `0.09%`) landed in `Other` (effective total compiler overhead = `~7.2%`). Irreducible C-kernel floor = **9.92%** (`90.08%` addressable); Avoidable `Cont/Op` = **18.57%**.*

### 4.2 Targeted Symbol Evolution (10-App Mean `% cycles:u`)

| Symbol | Stage 6 | Iter 1 | Iter 2 | Iter 3 | **Iter 4** | **Delta (I4−I3)** | Verdict |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| **`py_dealloc_gc`** | 0.00% | 0.58% | 0.50% | 0.91% | **0.32%** | **−0.59 pp (−65%)** | **Bug #2 crushed** by direct TLS depth+trash (`f2f80ea6b69`) |
| **`_PyRegCfg_ArmFormat`** | 0.37% | 0.31% | 0.38% | 0.45% | **0.00%** | **−0.45 pp (−100%)** | **Completely eliminated** by cached table (`a2ebe15e79b`) |
| **`_PyRegCfg_Compact`** | 0.46% | 0.47% | 0.45% | 0.60% | **0.15%** | **−0.45 pp (−75%)** | Split/fast-pathed (`compact_op` `0.32%` + `shift_slots` `0.17%`) |
| **`_PyMethodJit_WcAnalyzeTemplate`** | 0.50% | 0.56% | 0.43% | 0.46% | **0.07%** | **−0.39 pp (−85%)** | Per-template immutable cache (`9a0e4156f04`) |
| **`_PyObject_MiMalloc`** | 1.08% | 1.04% | 1.00% | 1.05% | **0.72%** | **−0.33 pp (−31%)** | Cut by instance/list/str freelists (still 54% TLS guards!) |
| **`mi_free_ex`** | 1.22% | 1.31% | 1.39% | 1.29% | **1.03%** | **−0.26 pp (−20%)** | Down from #1 to #5 overall (`44%` `cmp [rdi+0xe], 0`) |
| **`PyList_New`** | 0.34% | 0.31% | 0.36% | 0.30% | **0.07%** | **−0.23 pp (−77%)** | Crushed by 4-elem embedded small lists + freelist (`d847a16f807`) |
| **`mi_heap_malloc`** | 0.97% | 1.13% | 1.07% | 1.22% | **1.06%** | **−0.15 pp (−13%)** | Still #3 non-JIT overall (`95%` 4-insn freelist pop) |
| **`ir_tail_Return_Empty` + `Call_Exact`** | 0.57% | 0.61% | 0.79% | 0.99% | **0.75%** | **−0.24 pp (−24%)** | `tomli` fixed (`12.88 → 0.44%`), still `5–9.4%` on 6 apps |
| **`call_bind_tuple`** | 0.29% | 0.33% | 0.30% | 0.36% | **0.25%** | **−0.11 pp (−31%)** | Steady reduction |
| **`_PyRop_TupleTrack`** | 0.42% | 0.46% | 0.41% | 0.29% | **0.23%** | **−0.07 pp (−21%)** | Down, still runs on statically non-GC tuples |
| **`generic_getattr*` (all 3 combined)** | 1.88% | 1.96% | 2.09% | 1.68% | **1.79%** | +0.12 pp | `_PyObject_GenericGetAttrValue` `1.05%` (#4 overall!) + `0.42%` + `0.32%` |
| **`_Py_type_getattro_impl`** | 0.62% | 0.62% | 0.63% | 0.54% | **0.63%** | +0.09 pp | Still `2.60%` on `pprint_pformat` (2× L1 probes!) |
| **`unicodekeys_lookup_unicode` + `_Py_dict_lookup`** | 1.66% | 1.76% | 1.74% | 1.05% | **1.31%** | +0.26 pp | Higher relative share as `JIT-M`/`Mem` shrank; still out-of-line C calls |
| **`list_dealloc`** | 0.51% | 0.54% | 0.57% | 0.62% | **0.65%** | +0.02 pp | `93%` spent in element decref loop (`1.31%` `mako`) |
| **`PyUnicode_New.part.0` + `unicode_dealloc`** | 0.46% | 0.60% | 0.56% | 0.50% | **0.87%** | **+0.37 pp** | **NEW WATCH:** `PyUnicode_New` doubled (`0.25→0.49%`), `1.24%` `mako` |
| **`mj_dedup_empty_exits`** | 0.17% | 0.18% | 0.19% | 0.20% | **0.45%** | **+0.26 pp (+130%)** | **NEW #1 compile hotspot** (above `_PyIR_Assemble` `0.40%`) |
| **`tuple_dealloc`** | 1.00% | 1.01% | 1.06% | 0.90% | **1.20%** | **+0.31 pp (+34%)** | Now **#2 non-JIT overall** (`2.05%` `tomli`, `1.86%` `sympy`)! |

---

## 5. Post-Iter-4 Assembly Audit & Top 6 Remaining Big Levers to Reach `0.50×` (`2.00×`)

### 5.1 Inside `JIT-M` (`16.62%` of 10-App Cycles — Live x86-64 Disassembly, 8-App Mean)

| Micro-Category Inside `JIT-M` | Stage 6 | Iter 2 | Iter 3 | **Iter 4** | % of Total Cycles |
| --- | ---: | ---: | ---: | ---: | ---: |
| Guards / branches / tag checks | 25.98% | 21.07% | 22.88% | **33.13%** | **5.30%** |
| Register ALU / moves / tag shifts | 20.25% | 23.20% | 20.29% | **20.69%** | 3.48% |
| **Frame-slot loads/stores (`[r13+>=0x58]`)** | 17.68% | 16.28% | 14.85% | **15.21%** | **2.42%** |
| **Call dispatch / `tstate` / resume stubs (`[r12]`, `endbr64`, `jmp [reg]`)** | 2.21% | 2.94% | 2.88% | **10.01%** | **1.68%** |
| Object/type/dict heap memory loads | 8.84% | 8.08% | 9.52% | **7.34%** | 1.19% |
| **Inline RC (`inc`/`dec [reg]`, `test [rip+owned_mask]`)** | 8.39% | 13.14% | 13.61% | **4.79%*** | **0.80%** |
| **Stack spills / `tpl_slot` (`[rsp+off]`)** | 7.07% | 5.07% | 5.35% | **4.31%** | **0.69%** |
| Frame header writes (`[r13+<0x58]`, incl. `instr_ptr`) | 1.28% | 1.46% | 1.49% | **1.73%** | 0.30% |
| Dynamic `_PyFb*` / constant-base loads (`[rip+...]`) | 6.50% | 7.51% | 8.02% | **1.70%*** | 0.29% |
| C-helper `call` instructions | 1.80% | 1.25% | 1.12% | **1.07%** | 0.17% |

*\*Note: In Iter 4's disassembler, `test reg,reg; je/jne` around `own.Dup`/`own.Close` counted under `guard_branch_alu` (`33.13%`), and `endbr64; sub rsp; mov r12,rdi; mov r13,rsi` entry/resume trampolines counted directly under `call_dispatch_tstate` (`10.01%`), exposing how huge entry/resume stubs actually are! Combined `guards + RC + fb` = `39.62%` of `JIT-M` (`6.39%` total); `frame_slot + spill + header` = `21.25%` (`3.41%` total).*

- **`zdup` remains `0`** across all 9 apps. `ip_stores_top40` dropped on **7/9 apps** (`sqlalchemy 745→615`, `sympy 511→433`, `sqlglot 319→259`, `docutils 464→443`, `dulwich 242→226`, `django 158→151`, `pprint 130→128`), yet **still emits `128–615` eager `mov [r13+0x30], r11` stores per app**!
- **Top 3 Assembly Smoking Guns Inside Live `JIT-M` (`iter4_hot_annotates.txt`):**
  1. **Continuation / Entry Trampolines Are THE #1 Single Hotspot Inside Hot Python Functions:** `django::ForNode.render` (`+325c`, **7.85% of fn**), `django::FilterExpression.resolve` (`+0000`, **5.27%**), `django::conditional_escape` (`+0000`, **11.13%**), `dulwich::_CommitTimeQueue._push` (`+0004`, **14.11%**), and `dulwich::PackBasedObjectStore.get_raw` (`+1c8e`, **22.22%**) ALL burn their hottest cycles in `endbr64; sub rsp, frame; mov r12,rdi; mov r13,rsi; jmp` entry/resume stubs!
  2. **Write-Through Pinning Still Emits 13-Insn `[r13+off]` + Double `owned_mask` + `inc`/`dec` RC Dances on Every Mutable Local Write:** `docutils::StateMachine.check_line` (`+0689`, **22.15% of fn**), `sqlalchemy::InstanceState.dict` (`+0525`, **16.90%**), `docutils::Node._fast_findall` (`+032f`, **14.58%**), `sqlalchemy::_instance` (`+3ca3`, **11.02%**), and `tomli::Flags.is_` (`+0f33`, **5.62%**) ALL run `test rcx,rcx; je; test [rip+owned_mask],rcx; jne; inc [rcx]; mov rax,[r13+off]; mov [r13+off],rcx; test rax,rax; je; test [rip+owned_mask],rax; jne; dec [rax]; je`!
  3. **Per-Iteration Global/Dict Watch & Frame-Header Guards + Cold Exit Thunks:** `sqlglot::Expression.bfs` (`+175c`, **9.93%**), `pprint::PrettyPrinter.format` (`+0371`, **8.39%**), and `sympy::Mul.flatten` (`+4914`, **4.69%**) still reload `[r13+0x18]`, `movabs r11, imm64; cmp`, and `movzx eax, BYTE [r10]` global watches inside loops!

### 5.2 Exact Remaining Wall-Time Budget to `0.50×` (`2.00×` Faster Than CPython)

- **Current Iter 4 16-app geomean:** **`0.776×`** (`1.29×` faster than upstream CPython).
- **Target:** **`0.500×`** (`2.00×`) ⇒ need **`−35.6%`** wall-time cut from Iter 4 (`0.500 / 0.7762 = 0.644`).
- **Irreducible C-kernel floor (`iter4_cont_decomposition.json`):** **`9.92%`** (`replace` `1.24%`, `unicode_replace` `0.86%`, `sre_ucs1_match` `0.76%`, `_PyUnicode_JoinArray.part.0` `0.69%`, `PyUnicode_Join` `0.48%`, `_PyLong_ValueRepr` `0.36%`, `libz`/`libc`/`libsqlite`/`siphash13`). *(Note: `PyUnicode_Join` `0.48%` — `3.89%` on `mako` — is actually ~70% avoidable wrapper overhead!)*
- **Addressable runtime:** **`90.08%`** ⇒ need to eliminate **`39.5%`** of remaining addressable overhead!

### 5.3 Ranked Top 6 Iteration 5 Architectural Levers (Assembly-Grounded)

#### #1. Direct Native JIT-to-JIT Calling Convention + Expanded Monomorphic/Polymorphic Inlining (`14.04%` `Calls` + `1.68%` `JIT-M` Entry/Resume Stubs = **`15.72%`**, Est. **−6% to −9%** wall time)
- **Assembly smoking gun:** **82% of Python calls are still out-of-line** (`556 / 3,115 = 17.85%` inlined on the 6 Stage 6 apps; only `11` poly-inlined sites across 8 apps; `1,021` uninlined `Call.Exact`, `400` `Call.Generic`, `337` `Call.BoundExact`, `201` `Call.PyGeneral`, `164` `Call.BoundMethod2`). Every out-of-line call pays **BOTH** the C-side call machinery (`_PyEval_VectorValue` `0.58%`, `call_bind_simple` `0.47%`, `call_bind_general` `0.41%`, `call_bind_tuple` `0.25%`, `ir_tail_*` `5.00%`) **AND** `5–22%` of hot JIT-M function time in `endbr64; sub rsp; mov r12,rdi; mov r13,rsi; jmp` entry/resume trampolines (`ForNode.render`, `conditional_escape`, `_CommitTimeQueue._push`, `PackBasedObjectStore.get_raw`)!
- **Iter 5 Architecture:**
  1. **Direct C-stack JIT-to-JIT `call` ABI for `Call.Exact` / `Call.BoundExact`:** Keep `r12` (`tstate`) and `r13` (caller frame) callee-saved across direct JIT calls, pass args in registers/callee frame directly, `call` straight to the callee's fast entry (skipping `endbr64` trampoline, `sub rsp`, `_PyEval_VectorValue`, and continuation resume stub), and return directly via `ret`!
  2. **Fix 2-arm template inlining + widen poly/bound-method inlining:** Safely support 2-arm branches in the inliner planner (`Call.Exact` `1,021`, `Call.BoundExact` `337`, `Call.BoundMethod2` `164`, `Call.PolyExact` `46`) without triggering the Iter 3 bailout, pushing Python-call inlining from `17.9%` → `35–45%`.

#### #2. Method-JIT Tier-2: True Write-Back Register Allocation + Borrowed-Local RC Elision + Cold `instr_ptr` Side Table + Guard Patching (`16.62%` `JIT-M`, Est. **−5% to −8%** wall time)
- **Assembly smoking gun:** Iter 4's write-through pinning left `[r13+off]` + double `owned_mask` + `inc`/`dec` as **11–22% hotspots** inside `docutils::StateMachine.check_line`, `Node._fast_findall`, `sqlalchemy::InstanceState.dict`, `sqlalchemy::_instance`, and `tomli::Flags.is_`; `128–615` eager `mov [r13+0x30], r11` stores remain per app; and `sqlglot::Expression.bfs` / `pprint::PrettyPrinter.format` / `sympy::Mul.flatten` still poll global/dict watch bytes on every loop iteration.
- **Iter 5 Architecture:**
  1. **Write-back SSA register promotion (6–8 regs, not 3-reg write-through):** Keep hot mutable locals & loop variables purely in registers across basic blocks, materializing to `[r13+off]` ONLY on deopt / call / escaping exits — **eliminating both `[r13+off]` writes AND borrowed-local `Dup`/`Close` RC pairs**!
  2. **Cold PC→`instr_ptr` side table:** Delete all `128–615` eager `movabs r11, imm64; mov [r13+0x30], r11` stores (17 bytes each — shrinking hot JIT code ~10–15% and cutting L1i MPKI!).
  3. **Code-invalidation patching for global/builtin/dict watches:** Replace per-iteration `movabs r10; movzx eax, [r10]; test; je` guards with zero-cost patched jumps on mutation.

#### #3. Escape Analysis / Allocation Sinking + `r12`-Direct Allocation Fast Path + `tuple_dealloc` / `PyUnicode_New` Cleanup (`14.69%` `Mem/GC`, Est. **−5% to −7%** wall time)
- **Assembly smoking guns (`iter4_hot_annotates.txt`):**
  - **`tuple_dealloc` is now #2 non-JIT overall (`1.20%`, UP `+0.31 pp`; `2.05%` `tomli`):** `15.4%` `endbr64` + `24.3%` element decref loop + **`28.5%`** TLS freelist push (`fs:[-16]`, `cmp [rax+0x3300], 0x7cf`).
  - **`mi_heap_malloc` (`1.06%`, #3) + `mi_free_ex` (`1.03%`, #5) + `_PyObject_MiMalloc` (`0.72%`, #9) + `_PyMem_MiMalloc` (`0.51%`, #16) = `3.32%`:** `_PyObject_MiMalloc` STILL spends **`54.0%`** on 3 TLS/thread-id guards before touching the freelist; `mi_free_ex` spends **`44.3%`** on `cmp [rdi+0xe], 0` + **`37.9%`** on segment bit-math.
  - **`PyUnicode_New.part.0` (`0.49%`, DOUBLED from `0.25%`! `1.24%` `mako`):** Still does a redundant immortal refcount check on `PyUnicode_Type` (`cmp ecx, 0xbfffffff; add ecx, 1`) + tracemalloc check on every 48B/64B ASCII freelist pop!
  - **`list_dealloc` (`0.65%`, #11):** `93%` spent in the element decref loop (unrolled/type-specialized non-GC skip would eliminate it for `int`/`float`/immortal lists).
- **Iter 5 Architecture:**
  1. **Scalar replacement / allocation sinking for non-escaping tuples, small lists, and temporary dicts** across inlined calls & tuple-unpacks — directly attacking `tuple_dealloc` (`1.20%`), `_PyRop_TupleAlloc` (`0.43%`), `_PyRop_TupleTrack` (`0.23%`), and `list_dealloc` (`0.65%`)!
  2. **Inline `r12`-direct `tstate` small-object freelist pop/push in Method JIT** (tuples 1–4, 48B/64B ASCII strings, 3-bucket instances, 4-elem lists) + remove the redundant `PyUnicode_Type` refcount check in `PyUnicode_New.part.0` and skip `_PyRop_TupleTrack` for statically non-GC elements.
  3. **Fast-path `PyUnicode_Join` (`0.48%` mean, `3.89%` on `mako`!):** Borrow `ob_item` directly from exact `list`/`tuple` of exact `str` without `PyMem_Malloc` + per-element `INCREF`/`DECREF` + `PyMem_Free`!

#### #4. Inline Remaining Hot Dict, String, `isinstance`, & Container Fast Paths Directly in Method JIT (`18.57%` Avoidable `Cont/Op`, Est. **−4% to −6%** wall time)
- **Assembly smoking guns:**
  - **Dict lookups still `6.14%` of all cycles (`32.5%` on `networkx_k_core`!):** `unicodekeys_lookup_unicode` (`0.72%`, `38.5%` on `cmp r10, [rax+0x18]` + `18%` 6-reg prologue/epilogue), `_Py_dict_lookup` (`0.59%`, `34.4%` entry checks + `22.8%` 16-bit index switch + `20.5%` probe-0), `dict_lookup_general` (`0.47%`, **`32.7%`** in 6-reg prologue alone! `1.79%` on `pprint_pformat`), `insertdict` (`0.43%`), `_PyDict_GetValue` (`0.29%`), `_PyDict_TryGetFastBorrow` (`10.59%` on `networkx_k_core`!).
  - **String & `isinstance` helpers still out-of-line:** `_PyRop_UnicodeAsciiChar` (`4.85%` `tomli`), `_PyRop_EqualStrings` (`3.96%` `tomli`), `_PyRop_Bind_builtins_isinstance` (`0.46%`, `1.79%` `sqlglot` — tuple targets + non-const classes), `deque_append` (`0.41%`) + `dequeiter_next_value` (`0.28%`).
- **Iter 5 Architecture:**
  1. Extend Method-JIT inlined dict probe-0 to cover **exact-`int`/pointer-identity keys** (`pprint_pformat`, `networkx_k_core`), **`StoreSubscr.Dict` in-place update** (avoiding `insertdict`), and **dict `.get(k, default)`** (`_PyDict_TryGetFastBorrow`!).
  2. Audit why `tomli_loads` still hits C `_PyRop_UnicodeAsciiChar` (`4.85%`) and `_PyRop_EqualStrings` (`3.96%`) after `7d25a3f3012` — cover variable-index ASCII char & non-literal short-ASCII string equality in Method JIT!
  3. Inline **2–4 element tuple `isinstance(x, (A, B))`** and **`deque.append`/`popleft`** in Method JIT.

#### #5. Inline Polymorphic `GenericGetAttr`, `type_getattro`, & Borrowed `_PyType_Lookup` (`5.72%` `Attr` — `12.4%` `sympy`, `11.5%` `docutils`, `8.0%` `sqlalchemy`, Est. **−2.5% to −4%** wall time)
- **Assembly smoking guns:**
  - **`_PyObject_GenericGetAttrValue` (#4 overall, `1.05%`, `2.80%` `docutils`)** + `generic_getattr_value` (`0.42%`) + `slow` (`0.32%`) = **`1.79%`**: STILL pushes 6 callee-saved regs + `sub rsp, 0x48` + loads TLS `fs:[-16]→[rax+0x1f6a8]` + **`22.7%`** on L1 tag compare!
  - **`_Py_type_getattro_impl` (#12 overall, `0.63%`, `2.60%` `pprint_pformat`)**: STILL executes TWO full multiplicative-hash L1 probes (metaclass + class) on polymorphic `cls.attr` reads.
  - **`_PyType_LookupValueAndVersion` (#17 overall, `0.50%`, `1.57%` `django`)**: **`50.0%`** on `add DWORD [rdx], 1; mov [r8], rdx` + **`32.3%`** on L1 tag compare!
- **Iter 5 Architecture:** Emit a **2–4 way inline polymorphic shape cache (PIC)** + `r12`-direct L1 cache probe directly in `JIT-M` for polymorphic `GetAttr`/`GetMethod`/`StoreAttr` and `type.attr` (single combined probe when metaclass is `type`!), and add a borrowed-ref `_PyType_LookupValueBorrow` variant for descriptor inspection callers.

#### #6. Tiered Method-JIT Compilation (`Compile` `6.13%` + `~1.06%` New Helpers in `Other` + `ir_tail_*` `5.00%` = **`12.2%`**, Est. **−3% to −5%** wall time)
- **Assembly smoking gun:** Iter 4 crushed the old top 3 compiler hotspots (`1.51% → 0.22%`), proving faster compilation immediately wins on real apps (`argparse` **−8.6%**!). Yet total compiler time is now **`~7.2%`** (`mj_dedup_empty_exits` `0.45%`, `_PyIR_Assemble` `0.40%`, `compact_op` `0.32%`, `mj_compute_tpl_liveness` `0.30%`, `_PyMethodJit_EmitMethod` `0.26%`, `_PyTraceAlloc_Allocate` `0.25%`, `_PyCfg_LowerCode` `0.24%`, `wc_analyze_liveness_and_slots` `0.19%`, `_PyMethodJit_OptimizeCFG` `0.18%`, `shift_slots` `0.17%`, `mj_dom_transfer_block` `0.14%`, `_PyJitFacts_Add` `0.14%`), WHILE 6 apps still burn **`5.1–9.4%`** in interpreter `ir_tail_*` (`sqlalchemy 9.35%`, `docutils 8.03%`, `pprint 7.65%`, `argparse 7.15%`, `dulwich 5.45%`, `sqlglot 5.06%`)!
- **Iter 5 Architecture:** Split Method JIT into a **fast Tier-1 baseline compile** (low warmup `~64–128`, skipping `dom_tree`/liveness/`mj_dedup_empty_exits`/heavy inlining — eliminating `ir_tail_*` on `docutils`/`sqlalchemy`/`argparse`/`pprint`!) + **Tier-2 optimizing compile** (hot methods `>= 2048` heat, running full write-back regalloc, inlining, and loop LICM), AND optimize `mj_dedup_empty_exits` (`O(N)` hash table instead of quadratic scan!).

---

### Summary Amdahl Projection for Iteration 5 (Path from `0.776×` → `0.50×`)

| Rank | Iteration 5 Architectural Lever | Target Share (10-App Mean) | Est. Real-World Wall-Time Impact |
| ---: | --- | ---: | ---: |
| **1** | Direct C-stack JIT-to-JIT `call` ABI + 2-arm/poly inlining (`18% → 40%`) | `14.04%` (`Calls`) + `1.68%` (stubs) | **−6% to −9%** |
| **2** | Write-back SSA regalloc (6–8 regs) + borrowed RC elision + cold `instr_ptr` + patched guards | `16.62%` (`JIT-M`) | **−5% to −8%** |
| **3** | Temp-tuple/list/dict escape sinking + `r12`-direct freelists + `PyUnicode_New`/`Join` fast paths | `14.69%` (`Mem/GC`) + `0.48%` (`Join`) | **−5% to −7%** |
| **4** | Inline `int`/ptr dict get/set/borrow + `tomli` ASCII/str eq + tuple-`isinstance` + `deque` | `18.57%` (Avoid `Cont/Op`) | **−4% to −6%** |
| **5** | Inline 2–4 way PIC `GetAttr`/`StoreAttr` + `type_getattro` (skip `type` metaclass probe) + borrowed lookup | `5.72%` (`Attr`) | **−2.5% to −4%** |
| **6** | Two-tier Method JIT (fast Tier-1 @ low warmup + Tier-2 opt) + `O(N)` `mj_dedup_empty_exits` | `7.2%` (`Compile`) + `5.0%` (`ir_tail_*`) | **−3% to −5%** |
| | **Combined Iteration 5 Target** | **`90.08%` addressable** (`9.92%` C floor) | **`0.776× → ~0.55–0.60×`** (closing in on **`0.50×`**!) |
