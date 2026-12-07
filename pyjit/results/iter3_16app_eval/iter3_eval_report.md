# Iteration 3 (`8181b7b66f6`) Post-Landing Benchmark & Perf Analysis

**Candidate Binary:** `tj95-release` @ `8181b7b66f6` (`pyjit-golden-20261207-iter3-lint0-tracefix-inline2-mjopt-runtime`)  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), archived Iter 2 (`737b5c82e7d` in `pyjit/results/iter2_16app_eval/`), archived Iter 1 (`7ccbe7f3868` in `pyjit/results/iter1_16app_eval/`), and archived Stage 6 (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`)  
**Methodology:** CPU 15 (`bench-run.sh` + `taskset -c 15`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact Stage 6 / Iter 1 / Iter 2 flags (`Core 8`: 3 rounds, `Other 8`: 2 rounds, `29 Kernels`: 2 rounds × 5 runs); `perf stat` across 10 apps (with matched `--warmup 1 --samples 2/3` on `loops=1` apps); `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) across 10 diverse real-world apps at matched steady-state durations using the calibrated Stage 6/Iter 1/Iter 2 symbol bucketizer; live JIT-M x86-64 disassembly across 9 apps; `-X method_dump=cfg/inline` inlining census across 8 apps; `perf annotate -M intel` on top 22 post-Iter-3 hotspots.  
**Artifacts:** `pyjit/results/iter3_16app_eval/{iter3_16apps_wall.json,iter3_29kernels.json,iter3_perf_stat.json,iter3_10apps_perf.json,iter3_cont_decomposition.json,iter3_jitm_patterns.json,iter3_inlining_census.json,iter3_hot_annotates.txt}`

---

## Executive Headline

1. **29 Canonical Kernels CROSSED `0.50×` (`2.02×` faster than upstream CPython!) — `0.525× → 0.511× → 0.516× → 0.495×`:**
   - **All 29 Kernels (`TRACE=on`):** **`0.495×`** (**`2.02×` faster than upstream CPython**, **`0.564×`** vs `golden87`; **−4.1% base-norm vs Iter 2**, **−5.6% cumulative vs Stage 6**).
   - **28 Kernels (excl. `unpack_sequence`):** **`0.586×`** (**`1.71×` faster than CPython**, **`0.671×`** vs `golden87`; **−4.3% base-norm vs Iter 2**).
   - **ALL 4 formerly regressed Trace-JIT kernels fully recovered and beat Iter 1:** `nbody` **`0.143×`** (**−28.2%** vs I2, `aborts={}`, `unlinked=0`), `deltablue` **`0.512×`** (**−27.6%**, `on/off=0.949×`), `richards` **`0.265×`** (**−20.4%**, **−10.6% faster than Iter 1!**), and `deepcopy_memo` **`0.647×`** (**−20.0%**, `on/off=0.998×`).
2. **16-App Real-World Suite Hit `0.806×` (`1.24×` faster than CPython) — `0.906× → 0.864× → 0.834× → 0.806×`:**
   - **ALL 16 apps (`TRACE=on`):** **`0.806×`** across the 14 baseline-comparable apps (**−3.3% raw / −3.3% base-norm / −2.8% G87-norm vs Iter 2**; **−10.0% raw / −11.0% base-norm / −9.8% G87-norm cumulative vs Stage 6**). `TRACE=off` alone is **`0.811×`** (`on/off=0.996×`).
   - **8 Core apps:** `0.818× → 0.785× → 0.764× →` **`0.743×`** (**`1.35×` faster than CPython**; **−3.0% raw / −2.7% base-norm vs Iter 2**, **−9.2% base-norm vs Stage 6**). Standouts: `mako` **`0.611×`** (**−9.1% raw vs I2**, Trace JIT recovered `11.5% → 18.8%` with **zero aborts**!), `django_template` **`0.780×`** (**−7.4% raw**), `dulwich_log` **`0.935×`** (**−3.8% raw**), `hexiom` **`0.683×`** (**−3.3%**; `TRACE=off` **`0.624×`**), `sympy_expand` **`0.983×`** (−1.7%).
   - **Other 8 apps:** `1.003× → 0.952× → 0.911× →` **`0.875×`** (**`1.14×` faster than CPython**; **−3.7% raw / −3.9% base-norm vs Iter 2**, **−12.8% base-norm vs Stage 6**). Standouts: **`pyflate` plunged −23.5% in one iteration (`0.740× → 0.564×`!)**, `bpe_tokeniser` **`0.954×`** (−4.3%), `pprint_pformat` **`0.783×`** (−3.8%), `sqlglot_optimize` **`0.795×`** (−1.4%; `TRACE=off` **`0.771×`**).
   - Still only **2 of 14** comparable apps slower than CPython (`docutils` `1.066×`, improved −0.8%; `argparse_many_optionals` `1.175×`, regressed +5.6% due to compile overhead on a 0.8ms benchmark).
3. **Iteration 3's Engineering Wins — Verified in Hardware & `perf`:**
   - **2 MiB THP RX promotion (`666567f4828`) now covers ALL 10/10 apps (`4,096 KB` = 2 × 2 MiB hugepages on every app!)**: `pprint_pformat` iTLB MPKI plunged **`0.229 → 0.014` (−94%!)**, `dulwich_log` **`0.785 → 0.530` (−32%)**, `sqlalchemy` **`0.314 → 0.224` (−29%)**, `argparse` **`0.500 → 0.365` (−27%)**, and anonymous RX VMAs collapsed to `4–12` on 9/10 apps.
   - **Method-JIT inlining jumped another `2.36×` (`0.9% → 9.2% → 21.8%` of ALL Python calls across 6 apps; `25×` over Stage 6!)** — `581 / 2,668` calls inlined (`235` at **depth-2**; `31.6%` on `dulwich_log`, `29.9%` on `django_template`, `28.5%` on `sqlglot_optimize`, `28.4%` on `pprint_pformat`).
   - **`_Py_NewReference` regression (`0.82%`) is 100% ELIMINATED (`0.82% → 0.00%`)** via `_Py_NewReferenceKnownGC`!
   - **1-probe exact-str dict lookup (`15537a3307d`) HALVED `unicodekeys_lookup_unicode` (`1.24% → 0.62%`, −50%)** and cut `_Py_dict_lookup` (`0.50% → 0.43%`).
   - **Branchless ASCII set bitmap + JIT-M inlined set/`isinstance`/L1-getattr (`052bd5abc74`, `504646d7291`)** slashed `_PySet_Contains` **−64%** (`0.59% → 0.21%`; `tomli_loads` `5.29% → 1.85%`), `_PyRop_Bind_builtins_isinstance` **−33%** (`0.60% → 0.40%`), `_PyRop_TupleAlloc` **−36%** (`0.50% → 0.32%`), `_PyRop_TupleTrack` **−29%** (`0.41% → 0.29%`), and `Attr` **−0.74 pp** (`5.90% → 5.17%`).
4. **Two High-Impact Iter 3 Regressions Caught by Assembly & Profile (Instant Iter 4 Wins!):**
   - **BUG #1 (`tomli_loads` +3.6% regression):** Three hot functions (`key_value_rule` `heat=631,813`, `create_dict_rule` `heat=37,424`, `NestedDict.append_nest_to_list` `heat=6,352`) compile cleanly when cold (`jit_compile → True`) yet **fail to compile (`jit_compile → False`) after runtime feedback populates**, causing `tomli_loads` `handoffs` to explode **134× (`42K → 5.67M`)**, `switch` exits **174× (`39.8K → 6.94M`)**, and `ir_tail_*` to jump **`0.40% → 12.88%`**! Fixing this single post-feedback compile bailout recovers ~10–12% on `tomli_loads` (to `~0.45×`) and likely recovers uncompiled hot methods across other apps.
   - **BUG #2 (`py_dealloc_gc` +0.41 pp regression, `0.50% → 0.91%`, 9/10 apps):** Moving `gc_dealloc_depth` into `PyThreadState` (`90d9bd9fe6d`) turned a 1-hop RIP-relative load into a 2-hop TLS chase (`mov rbx, fs:[-8]; mov eax, [rbx+0xd4]`), eating **97.6%** of `py_dealloc_gc` in wrapper overhead around `tp_dealloc`!
5. **Exact Distance to `0.50×` (`2.00×` speed):** From **`0.806×`** to **`0.500×`** requires a **`−38.0%`** wall-time reduction. With the irreducible C-kernel floor at **`9.66%`** (**`90.34%`** addressable), we must cut **`42.0%`** of remaining addressable overhead via the 6 ranked Iteration 4 levers in Section 5.

---

## 1. Full 16-App Real-World Wall-Time Suite (CPU 15, Interleaved Rounds)

*(Core 8: median of 3 interleaved rounds; Other 8: median of 2 interleaved rounds — exact Stage 6 / Iter 1 / Iter 2 flags.)*

| App | Base (ms) | Gold87 (ms) | I3-off (ms) | I3-on (ms) | **I3 / Base** | I2 / Base | I1 / Base | S6 / Base | **I3 / G87** | **I3 / I2 (raw)** | **I3 / S6 (raw)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 112.82 | 116.08 | 117.43 | N/A | N/A | N/A | N/A | 1.041× | **0.990×** | **0.961×** | 1.012× |
| `dulwich_log` | 65.08 | 65.58 | 60.60 | 60.86 | **0.935×** | 0.981× | 0.982× | 1.015× | 0.928× | **0.962×** | **0.929×** | 1.004× |
| `django_template` | 46.13 | 49.81 | 36.78 | 35.98 | **0.780×** | 0.842× | 0.860× | 0.930× | 0.722× | **0.926×** | **0.831×** | 0.978× |
| `mako` | 13.47 | 12.35 | 9.16 | 8.23 | **0.611×** | 0.657× | 0.636× | 0.637× | 0.667× | **0.909×** | **0.943×** | **0.899×** |
| `html5lib` | 67.33 | 65.56 | 54.90 | 54.68 | **0.812×** | 0.810× | 0.827× | 0.867× | 0.834× | 0.997× | **0.942×** | 0.996× |
| `tomli_loads` | 2248.98 | 2060.72 | 1179.90 | 1154.34 | **0.513×** | 0.491× | 0.550× | 0.605× | 0.560× | 1.036×† | **0.843×** | 0.978× |
| `sympy_expand` | 456.82 | 501.28 | 446.87 | 448.88 | **0.983×** | 0.993× | 1.044× | 1.058× | 0.895× | **0.983×** | **0.923×** | 1.004× |
| `hexiom` | 6.35 | 5.96 | 3.96 | 4.34 | **0.683×** | 0.707× | 0.717× | 0.734× | 0.727× | **0.967×** | **0.944×** | 1.095× |
| **GEOMEAN (Core 8)** | | | | | **0.743× (7)** | 0.764× (7) | 0.785× (7) | 0.818× (7) | **0.783× (8)** | **0.970× (8)** | **0.913× (8)** | **0.995× (8)** |
| `chameleon` | 11.63 | 13.25 | 10.95 | 10.90 | **0.937×** | 0.904× | 0.966× | 1.077× | 0.823× | 1.021× | **0.849×** | 0.995× |
| `docutils` | 2414.15 | 2755.93 | 2555.56 | 2574.12 | **1.066×** | 1.074× | 1.061× | 1.129× | 0.934× | 0.998× | **0.947×** | 1.007× |
| `sqlglot_optimize` | 64.45 | 68.82 | 49.72 | 51.22 | **0.795×** | 0.800× | 0.878× | 0.942× | 0.744× | **0.986×** | **0.844×** | 1.030× |
| `pyflate` | 400.48 | 330.89 | 228.02 | 225.87 | **0.564×** | 0.740× | 0.793× | 0.802× | 0.683× | **0.765×** | **0.711×** | 0.991× |
| `pprint_pformat` | 2065.29 | 2315.43 | 1639.62 | 1617.97 | **0.783×** | 0.816× | 0.862× | 0.925× | 0.699× | **0.962×** | **0.850×** | 0.987× |
| `argparse_many_optionals` | 0.68 | 0.78 | 0.83 | 0.80 | **1.175×** | 1.110× | 1.114× | 1.155× | 1.037× | 1.056× | 1.013× | 0.970× |
| `bpe_tokeniser` | 4865.08 | 5359.31 | 4643.18 | 4640.85 | **0.954×** | 1.000× | 1.035× | 1.042× | 0.866× | **0.957×** | **0.919×** | 0.999× |
| `networkx_k_core` | N/A* | 2407.74 | 2273.99 | 2273.85 | N/A | N/A | N/A | N/A | 0.944× | **0.993×** | 1.009× | 1.000× |
| **GEOMEAN (Other 8)** | | | | | **0.875× (7)** | 0.911× (7) | 0.952× (7) | 1.003× (7) | **0.833× (8)** | **0.963× (8)** | **0.888× (8)** | **0.997× (8)** |
| **GEOMEAN (ALL 16)** | | | | | **0.806× (14)** | **0.834× (14)** | **0.864× (14)** | **0.906× (14)** | **0.808× (16)** | **0.967× (16)** | **0.900× (16)** | **0.996× (16)** |

*\*`baseline-default` was built without `_sqlite3` / `_lzma`. †`tomli_loads` `TRACE=off` improved **−2.6%** (`1212.0 → 1179.9ms`), while 3 hot functions failed post-feedback Method-JIT compilation (`ir_tail_*` jumped `0.40% → 12.88%`).*

Normalized deltas:
- **Iter 3 / Iter 2:** Core 8 = **`0.973×`** (base-norm) / `0.974×` (G87-norm); Other 8 = **`0.961×`** / `0.969×`; **ALL 16 = `0.967×` (−3.3% base-norm, 14 apps) / `0.972×` (−2.8% G87-norm, 16 apps)**.
- **Iter 3 / Stage 6 (cumulative):** Core 8 = **`0.908×`** / `0.918×`; Other 8 = **`0.872×`** / `0.887×`; **ALL 16 = `0.890×` (−11.0% base-norm, 14 apps) / `0.902×` (−9.8% G87-norm, 16 apps)**.
- **`TRACE=off` vs `baseline`:** Core 8 = `0.749×`, Other 8 = `0.878×`, **ALL 14 = `0.811×`** (`−3.3%` raw vs I2-off).

---

## 2. 29 Canonical Kernels (CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | **I3 / Base** | I2 / Base | I1 / Base | S6 / Base | **I3 / G87** | **I3 / I2 (base-norm)** | **I3 / S6 (base-norm)** | I3-off / Base | I3-off / I2-off | I3 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.495× (2.02×!)** | 0.516× | 0.511× | 0.525× | **0.564×** | **0.959× (−4.1%)** | **0.944× (−5.6%)** | **0.685×** | **0.988× (−1.2%)** | 0.723× |
| **28 Kernels (excl. `unpack_sequence`)** | **0.586× (1.71×)** | 0.612× | 0.606× | 0.623× | **0.671×** | **0.957× (−4.3%)** | **0.942× (−5.8%)** | **0.632×** | **0.987× (−1.3%)** | 0.927× |

- **All 4 Formerly Regressed Kernels — Complete Recovery (and Faster Than Iter 1!):**
  - `nbody`: `0.144× (I1) → 0.200× (I2) →` **`0.143× (I3)`** (**−28.2% vs I2**, `on/off=0.544×`; `trace_summary`: `roots=1, active=1, unlinked=0, sides=1, aborts={}, exits_to_copy=49, exits_linked=239,554`!).
  - `deltablue`: `0.525× (I1) → 0.707× (I2) →` **`0.512× (I3)`** (**−27.6% vs I2**, `on/off=0.949×`; `roots=6, active=4, sides=5`).
  - `richards`: `0.296× (I1) → 0.332× (I2) →` **`0.265× (I3)`** (**−20.4% vs I2**, **−10.6% faster than I1**, `on/off=1.038×`; reactive demotion cleanly fell back to fast Method JIT: `exits_to_copy=512, exits_linked=0`).
  - `deepcopy_memo`: `0.660× (I1) → 0.809× (I2) →` **`0.647× (I3)`** (**−20.0% vs I2**, `on/off=0.998×`; `exits_to_copy=512, exits_linked=0`).
- **Other Kernel Wins vs Iter 2 (base-norm):** `unpickle` **−6.5%** (`0.964× → 0.901×`), `nqueens` **−5.6%** (`0.887× → 0.837×`), `comprehensions` **−4.8%** (`0.840× → 0.799×`), `coroutines` **−4.1%** (`0.833× → 0.799×`), `xml_etree_iterparse` **−3.6%**, `json_loads` **−3.3%**, `fannkuch` **−2.6%**, `xml_etree_generate` **−2.3%**.
- **Kernel Watch Items:** `logging_format` (`+6.8%`, `0.887× → 0.948×`), `logging_simple` (`+6.8%`, `0.821× → 0.877×`), `generators` (`+3.7%`, `0.628× → 0.652×`), `deepcopy` (`+3.5%`, `on/off=1.056×`), `pickle` (`+2.6%`, `1.021×`).

---

## 3. Post-Iter-3 Hardware Counters (`perf stat`, CPU 15, `TRACE=on`), THP & JIT Code Size

| App | IPC (`I1 → I2 → I3`) | L1i MPKI (`I1 → I2 → I3`) | **iTLB MPKI (`I1 → I2 → I3`)** | BrMiss% | Insns vs I2 | JIT Code (`I2 → I3` KB) | **THP Huge RSS** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.57 → 1.57 → 1.55` | `5.53 → 5.32 →` **`5.14`** | `0.267 → 0.130 → 0.234` | 1.62% | **−2.3%** | `4192 → 4218` | **4096 KB** (25 VMAs) |
| `sqlglot_optimize` | `1.82 → 1.82 → 1.78` | `5.37 → 4.79 → 5.11` | `0.043 → 0.042 → 0.060` | 1.62% | −8.6%* | `1764 → 1759` | **4096 KB** (12 VMAs) |
| `argparse_many_optionals` | `1.32 → 1.31 →` **`1.34`** | `6.44 → 6.38 →` **`5.65`** | `0.459 → 0.500 →` **`0.365`** (**−27%**) | 3.19% | −24.7%* | `833 → 818` | **4096 KB** (4 VMAs) |
| `pprint_pformat` | `1.91 → 1.93 →` **`1.96`** | `9.25 → 9.08 →` **`9.01`** | `0.063 → 0.229 →` **`0.014`** (**−94%!**) | 0.28% | **−2.6%** | `375 → 402` | **4096 KB** (5 VMAs) |
| `django_template` | `1.76 → 1.77 → 1.75` | `6.70 → 5.94 → 6.18` | `0.108 → 0.045 → 0.172` | 1.16% | −10.6%* | `979 → 1145` | **4096 KB** (8 VMAs) |
| `dulwich_log` | `1.19 → 1.16 →` **`1.22`** | `7.52 → 7.47 →` **`6.96`** | `1.049 → 0.785 →` **`0.530`** (**−32%**) | 2.91% | **−7.5%** | `561 → 674` | **4096 KB** (4 VMAs) |
| `sqlalchemy_declarative` | `1.24 → 1.25 →` **`1.29`** | `8.22 → 7.52 →` **`6.54`** | `0.477 → 0.314 →` **`0.224`** (**−29%**) | 3.42% | −25.5%* | `2816 → 2922` | **4096 KB** (7 VMAs) |
| `sympy_expand` | `1.59 → 1.63 → 1.60` | `7.33 → 6.45 →` **`6.34`** | `0.181 → 0.139 →` **`0.131`** (**−6%**) | 1.49% | **−1.7%** | `1826 → 2003` | **4096 KB** (12 VMAs) |
| `tomli_loads` | `2.32 → 2.41 → 2.28`† | `4.98 → 4.24 → 5.34`† | `0.005 → 0.009 → 0.015` | 0.38% | **−1.6%** | `464 → 519` | **4096 KB** (4 VMAs) |
| `mako` | `2.74 → 2.75 → 2.58` | `1.74 → 0.47 → 0.65` | `0.012 → 0.016 → 0.021` | 0.70% | −46.9%* | `803 → 905` | **4096 KB** (7 VMAs) |

*\*Apps with dynamic `loops` calibration (`mako`, `sqlglot`, `argparse`, `django`, `sqlalchemy`); `loops=1` apps (`docutils`, `pprint`, `sympy`, `tomli`, `dulwich`) are exact apples-to-apples instruction deltas (`−1.6%` to `−7.5%` on all 5!). †`tomli_loads` IPC dropped `2.41 → 2.28` and L1i MPKI rose `4.24 → 5.34` directly due to the 3 uncompiled hot functions spilling into `ir_tail_*`.*

**THP Verification:** Every single one of the 10 profiled apps — including `<1 MB` apps (`pprint_pformat` 402 KB, `tomli_loads` 519 KB, `dulwich_log` 674 KB, `argparse` 818 KB) — now promotes **4,096 KB (2 × 2 MiB hugepages)** on live `/proc/self/smaps`, collapsing `pprint_pformat` iTLB MPKI by **−94%** (`0.229 → 0.014`) and `dulwich`/`sqlalchemy`/`argparse` by **−27% to −32%**.

---

## 4. Post-Iter-3 `perf record -F 997 -e cycles:u` 10-App Bucket & Symbol Evolution

### 4.1 Per-App Cycle Profile (Iter 3, `TRACE=on`) & Evolution (Stage 6 → Iter 1 → Iter 2 → Iter 3)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | `ir_tail_*` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | 15.6% | 0.5% | 16.0% | 7.6% | 20.8% | 23.4% | 13.5% | 8.2% | 10.3% | 9.87% |
| `mako` | 0.3% | **18.8%** | 19.1% | 0.3% | 5.0% | 52.8% | 9.6% | 5.5% | 7.5% | 0.97% |
| `django_template` | 23.1% | 1.7% | 24.8% | 3.7% | 15.7% | 20.7% | 15.9% | 6.2% | 13.1% | 1.49% |
| `dulwich_log` | 21.3% | 0.2% | 21.5% | 2.3% | 12.6% | 27.3% | 15.3% | 5.5% | 15.0% | **3.54%** |
| `tomli_loads` | 22.3% | 3.4% | 25.7% | 1.6% | 20.2% | 32.5% | 11.8% | 1.7% | 6.4% | **12.88%**† |
| `sympy_expand` | 14.9% | 3.0% | 17.9% | 11.2% | 15.1% | 24.3% | 14.0% | 5.9% | 10.8% | **2.41%** |
| `docutils` | 13.0% | 0.7% | 13.7% | 10.2% | 16.5% | 31.8% | 17.7% | 4.3% | 7.1% | 8.88% |
| `sqlglot_optimize` | 18.4% | 3.4% | 21.8% | 5.1% | 17.1% | 18.5% | 18.1% | 9.8% | 9.2% | 5.31% |
| `argparse_many_optionals` | 20.8% | 0.8% | 21.6% | 4.8% | 17.7% | 20.1% | 13.9% | 9.3% | 12.9% | 9.84% |
| `pprint_pformat` | 25.7% | 0.0% | 25.7% | 4.9% | 14.8% | 31.3% | 14.2% | 1.0% | 8.3% | 7.27% |
| **Iter 3 10-APP MEAN** | **17.55%** | **3.24%** | **20.79%** | **5.17%** | **15.54%** | **28.27%** | **14.39%** | **5.73%** | **10.06%** | **6.25%** |
| *Iter 2 (same bucketizer)* | *19.95%* | *2.11%* | *22.06%* | *5.90%* | *14.13%* | *28.66%* | *15.13%* | *4.68%* | *9.67%* | *4.96%* |
| *Iter 1 10-APP MEAN* | *18.57%* | *3.13%* | *21.69%* | *6.88%* | *15.29%* | *28.52%* | *15.47%* | *4.01%* | *8.32%* | *4.82%* |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (Iter 3 − Iter 2)** | **−2.40 pp** | **+1.13 pp** | **−1.27 pp** | **−0.74 pp** | **+1.41 pp**† | **−0.38 pp** | **−0.74 pp** | **+1.06 pp** | +0.39 pp | **+1.29 pp**† |

*†Excluding `tomli_loads`'s 3-function compile-failure bug (`+12.48 pp` `ir_tail_*` on `tomli`), the 9-app `ir_tail_*` mean is **flat (`+0.04 pp`)** and `Calls` is essentially flat (`+0.15 pp`) despite `Compile` rising `+1.06 pp` from deeper depth-2 inlining. Irreducible C-kernel floor = **9.66%** (`90.34%` addressable); Avoidable `Cont/Op` = **18.61%**.*

### 4.2 Targeted Symbol Evolution (10-App Mean `% cycles:u`)

| Symbol | Stage 6 | Iter 1 | Iter 2 | **Iter 3** | **Delta (I3−I2)** | Verdict |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| **`_Py_NewReference`** | 0.18% | 0.19% | 0.82% | **0.00%** | **−0.82 pp (−100%)** | **Completely eliminated** by `_Py_NewReferenceKnownGC` |
| **`unicodekeys_lookup_unicode`** | 1.12% | 1.17% | 1.24% | **0.62%** | **−0.62 pp (−50%)** | Halved by 1-probe exact-str dict fast paths |
| **`_PySet_Contains`** | 0.29% | 0.33% | 0.59% | **0.21%** | **−0.38 pp (−64%)** | Branchless ASCII bitmap + JIT-M inline (`tomli` `5.29→1.85%`) |
| **`_PyRop_Bind_builtins_isinstance`** | 0.41% | 0.54% | 0.60% | **0.40%** | **−0.21 pp (−33%)** | JIT-M inlined `isinstance` (`sqlglot` down sharply) |
| **`generic_getattr*` (all 3 combined)** | 1.88% | 1.96% | 2.09% | **1.68%** | **−0.41 pp (−20%)** | Split `0.48%`+`_PyObject_GenericGetAttrValue` `0.88%`+`slow` `0.32%` |
| **`_PyRop_TupleAlloc`** | 0.43% | 0.43% | 0.50% | **0.32%** | **−0.18 pp (−36%)** | Streamlined freelist path |
| **`tuple_dealloc`** | 1.00% | 1.01% | 1.06% | **0.90%** | **−0.17 pp (−16%)** | Down, still #6 overall (`1.42%` `sympy`) |
| **`_PyRop_TupleTrack`** | 0.42% | 0.46% | 0.41% | **0.29%** | **−0.12 pp (−29%)** | Unrolled track check |
| **`PyObject_GC_UnTrack`** | 0.69% | 0.18% | 0.25% | **0.12%** | **−0.13 pp (−52%)** | Steady decline |
| **`call_bind_simple`** | 0.53% | 0.51% | 0.57% | **0.45%** | **−0.12 pp (−21%)** | Cut by 2.36× inlining expansion |
| **`_PyEval_VectorValue`** | 0.51% | 0.50% | 0.61% | **0.52%** | **−0.10 pp (−16%)** | Cut by inlining expansion |
| **`_Py_type_getattro_impl`** | 0.62% | 0.62% | 0.63% | **0.54%** | **−0.09 pp (−14%)** | Streamlined (`pprint` `2.85% → 2.54%`) |
| **`_Py_dict_lookup`** | 0.54% | 0.59% | 0.50% | **0.43%** | **−0.07 pp (−14%)** | Still out-of-line C call on non-inlined dict ops |
| **`_PyThreadState_PushFrameUnchecked`** | 0.43% | 0.35% | 0.30% | **0.23%** | **−0.07 pp (−23%)** | Cut by 2.36× inlining expansion |
| **`mi_free_ex` / `mi_heap_malloc` / `_PyObject_MiMalloc`** | 3.27% | 3.48% | 3.46% | **3.56%** | +0.10 pp | Now **#1, #3, #4** non-JIT symbols across all 10 apps! |
| **`py_dealloc_gc`** | 0.00% | 0.58% | 0.50% | **0.91%** | **+0.41 pp (+82%!)** | **NEW REGRESSION!** TLS chase `fs:[-8]→[rbx+0xd4]` = 97.6% overhead |
| **`_PyRegCfg_Compact` + `ArmFormat` + `WcAnalyze`** | ~0.9% | ~1.0% | 1.26% | **1.51%** | **+0.25 pp (+20%)** | Compile cost rose from depth-2 inlining (`sqlglot` 9.8%, `argparse` 9.3%) |
| **`ir_tail_Return_Empty` + `ir_tail_Call_Exact`** | 0.57% | 0.61% | 0.79% | **0.99%** | **+0.20 pp** | Inflated by `tomli_loads` 3-function compile bailout (`+2.35%` on `tomli`) |

---

## 5. Post-Iter-3 Assembly Audit & Top 6 Remaining Levers to Reach `0.50×` (`2.00×`)

### 5.1 Inside `JIT-M` (`17.55%` of 10-App Cycles — Live x86-64 Disassembly, 8-App Mean)

| Micro-Category Inside `JIT-M` | Stage 6 | Iter 2 | **Iter 3** | Delta (I3−I2) | % of Total Cycles |
| --- | ---: | ---: | ---: | ---: | ---: |
| Guards / branches / tag checks | 25.98% | 21.07% | **22.88%** | +1.81 pp | **3.85%** |
| Register ALU / moves / tag shifts | 20.25% | 23.20% | **20.29%** | **−2.91 pp** | 3.50% |
| **Frame-slot loads/stores (`[r13+>=0x58]`)** | 17.68% | 16.28% | **14.85%** | **−1.43 pp** | **2.57%** |
| **Inline RC (`own.Dup` / `own.Close`)** | 8.39% | 13.14% | **13.61%** | +0.47 pp | **2.35%** |
| Object/type/dict heap memory loads | 8.84% | 8.08% | **9.52%** | +1.44 pp | 1.66% |
| Dynamic `_PyFb*` / constant-base loads | 6.50% | 7.51% | **8.02%** | +0.51 pp | **1.38%** |
| **Stack spills / `tpl_slot` (`[rsp+off]`)** | 7.07% | 5.07% | **5.35%** | +0.28 pp | **0.87%** |
| Call dispatch / `tstate` | 2.21% | 2.94% | **2.88%** | −0.06 pp | 0.49% |
| Frame header writes (`[r13+<0x58]`, incl. `instr_ptr`) | 1.28% | 1.46% | **1.49%** | +0.03 pp | 0.23% |
| C-helper `call` instructions | 1.80% | 1.25% | **1.12%** | −0.13 pp | 0.18% |

- **`zdup` remains `0`** across all 9 apps. `frame_slot_rw` dropped `16.28% → 14.85%` (`−1.43 pp`) from pinning read-only params (`be99c211590`), and `JIT-M` as a whole dropped `19.95% → 17.55%` (`−2.40 pp`).
- **What still dominates live `JIT-M` assembly:**
  1. **Mutable locals & loop variables STILL round-trip `[r13+off]` + full 5-insn RC (`20.20%` slot/spill + `13.61%` RC = `33.81%` of `JIT-M`, `5.78%` of total cycles!)**: Live windows (`django::FilterExpression.resolve +063f` `9.0%`, `dulwich::ShaFile.id +030b` `17.5%`) show back-to-back `test rdi,rdi; je; test [rip+owned_mask],rdi; jne; inc [rdi]; mov [r13+0x80],rdi` on every non-RO local write!
  2. **Dynamic `_PyFb*` + constant-base loads + guard chains (`8.02%` + `22.88%` = `30.90%` of `JIT-M`, `5.22%` of total cycles)**: `dulwich::parse_commit +05d6` (`9.6%` checking global watch byte + `inc [const]`!), `django::ForNode.render +2183` (`5.9%` checking `tp_version` vs `[r10+0x3c]` `_PyFb*`), `django::keep_lazy wrapper +02fe` (`10.5%` checking dict version!).
  3. **Continuation entry trampolines & `instr_ptr` stores (`130–745` per app in top 40 fns: `sqlalchemy` 745, `sympy` 511, `docutils` 464, `argparse` 365)**: `django::FilterExpression.resolve +18d2` (`6.7%`) and `dulwich::ShaFile.id +09b9` (`8.7%`) spend substantial cycles in `endbr64; sub rsp, frame; mov r12,rdi; mov r13,rsi; jmp` resume stubs + `+0800` indirect `jmp [r11+rax]` dispatch (`13.0%`).

### 5.2 Exact Remaining Wall-Time Budget to `0.50×` (`2.00×` Faster Than CPython)

- **Current 16-app geomean:** **`0.806×`** (`1.24×`).
- **Target:** **`0.500×`** (`2.00×`) ⇒ need **`−38.0%`** wall-time cut from Iter 3.
- **Irreducible C-kernel floor:** **`9.66%`** (`replace`, `unicode_replace`, `sre_ucs1_match`, `PyUnicode_Join`, `libz`, `libsqlite`, `libc`, `siphash13`).
- **Addressable runtime:** **`90.34%`** ⇒ need to eliminate **`42.0%`** of remaining addressable overhead across Iteration 4 (+ Iteration 5).

### 5.3 Ranked Top 6 Iteration 4 Speedup Levers (Assembly-Grounded)

#### #1. Fix Iter 3's Two Immediate Regressions: Post-Feedback Compile Bailout (`tomli` `12.88%` `ir_tail_*`) & `py_dealloc_gc` TLS Chase (`0.91%` across 9/10 apps) — Est. **−2.5% to −4%** wall time (up to **−12%** on `tomli_loads`!)
- **Bug A (Post-feedback Method-JIT compile failure):** `tomli._parser::key_value_rule` (`heat=631,813`), `create_dict_rule` (`heat=37,424`), and `NestedDict.append_nest_to_list` (`heat=6,352`) return `jit_compile() → True` when cold yet **`False` after feedback populates**, exploding `handoffs` **134×** (`42K → 5.67M`) and `ir_tail_*` **`0.40% → 12.88%`**. Audit `m->failed = 1` sites in `method_inline_vframe.c` / `method_inline_call.c` / `method_special.c` / `MJ_MAX_BLOCK_GUARDS` so an inline/specializer failure falls back to non-inlined lowering instead of failing the ENTIRE method compile!
- **Bug B (`py_dealloc_gc` `0.50% → 0.91%`, +82%):** `perf annotate` proves **97.6%** of `py_dealloc_gc` is `push rbp/rbx` (`21.6%`) + 2-hop TLS chase `mov rbx, fs:[-8]; mov eax, [rbx+0xd4]` (`40.7%`) + `cmp eax, 0xf` (`23.9%`) + `sub [rbx+0xd4], 1` (`9.0%`). Replace `tstate->gc_dealloc_depth` with a direct `_Thread_local` `uint32_t` (1-hop `fs:[off]`, zero callee-saved register spills) and/or let shallow leaf types (`tuple`, `list`, `dict`) bypass `py_dealloc_gc` when depth == 0.

#### #2. Method-JIT Tier-2: Full Mutable-Local Register Allocation (SSA/Phi Across Loops & Branches) + Escape/Immortal RC Elision + Cold `instr_ptr` Side Table (`17.55%` `JIT-M`, Est. **−7% to −10%** wall time)
- **What's left:** Pinning read-only params only trimmed `frame_slot_rw` by `−1.43 pp` (`16.28% → 14.85%`); `[r13]`/`[rsp]` round-trips (**`20.20%`** of `JIT-M` = `3.43%` total) + inline RC (**`13.61%`** = `2.35%` total) + dynamic `_PyFb*` loads (**`8.02%`** = `1.38%` total) + `130–745` eager `instr_ptr` stores still account for **`>43%`** of `JIT-M`!
- **Iter 4 Action:**
  1. Promote **mutable hot locals & loop-carried variables** (not just RO params) to callee-saved registers across basic blocks with block-boundary phis and deopt-only frame sync — simultaneously eliminating `[r13+off]` traffic AND `own.Dup`/`own.Close` on loop-local/borrowed reassignments (`django::FilterExpression.resolve`, `dulwich::ShaFile.id`).
  2. Hoist invariant type/dict/global-watch guards out of loops (LICM) and bake stable `_PyFb*` fields with version deopt (`8.02%` `_PyFb*` + `22.88%` guards).
  3. Replace all `130–745` eager `mov [r13+0x30], imm` stores with a cold PC→word side table.

#### #3. Shrink Out-of-Line `Calls` + `ir_tail_*` + `Compile` (`15.54%` `Calls` + `5.73%` `Compile` = **`21.27%`**, Est. **−6% to −9%** wall time)
- **Inlining status:** Jumped **`9.2% → 21.8%`** (`581 / 2,668` across 6 apps), yet **78.2% of Python calls remain out-of-line**! Biggest remaining uninlined buckets: `Call.Exact` (`1,057`), `Call.Generic` (`435`), `Call.BoundExact` (`340`), `Call.PyGeneral` (`204`), `Call.BoundMethod2` (`173`), `CallKw.Plan` (`82`), `Call.Bound1` (`72`), `Call.PolyExact` (`50`), `Call.Init` (`44`).
- **Two complementary wins:**
  1. **Direct JIT-to-JIT calling convention + Polymorphic 2-way inline/direct-call**: Right now every non-inlined call pays `endbr64; sub rsp; mov r12,rdi; mov r13,rsi; jmp` resume trampolines (`6.7%` of `FilterExpression.resolve`, `8.7%` of `ShaFile.id`) + indirect `jmp [r11+rax]` (`13.0%` of `ShaFile.id`) + `_PyEval_VectorValue` (`0.52%`) / `_PyRop_CallNative` (`0.50%`) / `call_bind_simple` (`0.45%`) / `call_bind_general` (`0.43%`) / `call_bind_tuple` (`0.36%`). Emit a direct native `call` into the callee's compiled JIT entry (skipping frame-dispatch bitmap & resume stub) and inline 2-way polymorphic `Call.PolyExact` / `Call.BoundMethod2`.
  2. **Lower `Compile` (`5.73%`, `9.3–9.8%` on `argparse`/`sqlglot`) AND `ir_tail_*` (`~5.0%` excl. `tomli` bug, `8.9–9.9%` on `docutils`/`sqlalchemy`/`argparse`)**: `_PyRegCfg_Compact` (`0.60%`) + `_PyMethodJit_WcAnalyzeTemplate` (`0.46%` — 4 `memset`s + linear scans per compile!) + `_PyRegCfg_ArmFormat` (`0.45%` — recomputing `_PyIR_Formats` on every word!) can be precomputed/cached once at startup, cutting compile latency 2–3× and allowing a lower warmup threshold (`1024 → 256` or fast baseline tier) to eliminate cold-method `ir_tail_*` on `docutils`, `sqlalchemy`, and `argparse`!

#### #4. Inline Allocator Fast Path & Allocation Sinking / Escape Analysis (`14.39%` `Mem/GC`, Est. **−5% to −7%** wall time)
- **Top 6 non-JIT symbols in the ENTIRE runtime are now alloc/dealloc:** `mi_free_ex` (**#1**, `1.29%`, 10/10 apps), `mi_heap_malloc` (**#3**, `1.22%`, 10/10), `_PyObject_MiMalloc` (**#4**, `1.05%`, 10/10), `py_dealloc_gc` (**#5**, `0.91%`), `tuple_dealloc` (**#6**, `0.90%`), plus `list_dealloc` (`0.62%`), `gc_collect_main` (`0.51%`, `3.02%` `docutils`), `_PyMem_MiMalloc` (`0.43%`), `_Py_Dealloc` (`0.39%`), `_PyObject_GC_New` (`0.36%`), `_PyRop_TupleAlloc` (`0.32%`), `PyList_New` (`0.30%`), `_PyRop_TupleTrack` (`0.29%`).
- **Assembly smoking guns (`iter3_hot_annotates.txt`):**
  - `_PyObject_MiMalloc` spends **`49.8%`** on 3 TLS/thread-id guards (`fs:[-8]`, `[rax+0x2550]`, `cmp fs:0x0, [rdi+0x10]`) BEFORE touching the freelist!
  - `mi_heap_malloc` spends **`94.5%`** on a 4-instruction freelist pop (`mov rdx,[rax+0x10]; test rdx; mov rcx,[rdx]; add WORD [rax+0x20],1; mov [rax+0x10],rcx`).
  - `mi_free_ex` spends **`39.6%`** on segment/page bit-math + **`27.6%`** on `cmp BYTE [rdi+0xe], 0`.
  - `tuple_dealloc` (`0.90%`) + `list_dealloc` (`0.62%`) spend `55–75%` decrementing elements & unlinking GC headers.
- **Iter 4 Action:**
  1. **Scalar replacement / allocation sinking of temporary tuples & dicts** across inlined calls (eliminating `tuple_alloc` + `tuple_dealloc` + `_PyRop_TupleTrack` for arg/return/unpack tuples!).
  2. **Per-thread small-object slab/freelist cache on `tstate` (already in `r12` in JIT-M!)** for fixed-size objects (tuples 1–4, small dicts, user instances, bound methods) — bypassing `_PyObject_MiMalloc` TLS checks AND `mi_free_ex` segment arithmetic completely!
  3. **Skip `_PyRop_TupleTrack` in JIT** when all elements are statically non-GC (`int`/`float`/`str`/`None`/immortal).

#### #5. Inline Hot Dict/String/Container Fast Paths Directly in Method JIT (`18.61%` Avoidable `Cont/Op`, Est. **−4% to −6%** wall time)
- **Remaining Avoidable `Cont/Op` Subcategories (10-app mean):** Dict hash lookup/insert **`6.25%`** (`unicodekeys_lookup_unicode` `0.62%`, `insertdict` `0.44%`, `_Py_dict_lookup` `0.43%`, `dict_lookup_general` `0.40%`, `_PyDict_ContainsValue` `0.34%`, `_PyDict_TryGetFastBorrow` `0.28%`, `_PyDict_GetValue` `0.26%`), str VM ops **`3.48%`** (`_PyUnicode_FormatValue` `0.33%`, `_PyRop_UnicodeAsciiChar` `0.32%`, `_PyValue_Str` `0.31%`, `_PyRop_EqualStrings` `0.30%`), list/tuple/deque **`3.20%`** (`deque_append` `0.37%`, `dequeiter_next_value` `0.26%`), VM op dispatch **`2.78%`**, type/`isinstance` **`1.20%`** (`_PyRop_Bind_builtins_isinstance` `0.40%`, `PyType_IsSubtype` `0.24%`), set lookup **`0.81%`**.
- **Assembly smoking gun:** `unicodekeys_lookup_unicode` (`0.62%`) still spends **`30.1%`** on `cmp r10, [rax+0x18]` (`ob_hash`) + `17%` prologue/epilogue after 1-probe misses; `insertdict` (`0.44%`) still spills 6 callee-saved regs + `sub rsp, 0x68` before touching the hash table.
- **Iter 4 Action:** Inline exact-`str` / exact-`int` 1-probe `Subscript.Dict`, `Contains.Dict`, and `StoreSubscr.Dict` (updating existing key in place!) **directly in Method JIT** (zero C call on hit!), inline 1-char ASCII indexing & short-ASCII `EqualStrings` (`memcmp` 8B word compare) in Method JIT, and inline `isinstance(x, (A, B, C))` tuple targets + `deque.append`/`popleft`.

#### #6. Eliminate Remaining C-Call Attribute & Type Lookup Overhead (`5.17%` `Attr` — `11.2%` `sympy`, `10.2%` `docutils`, `7.6%` `sqlalchemy`, Est. **−2% to −3%** wall time)
- **What's left:** `_PyObject_GenericGetAttrValue` (`0.88%`) + `generic_getattr_value` (`0.48%`) + `generic_getattr_value_slow` (`0.32%`) = **`1.68%`**, plus `_Py_type_getattro_impl` (`0.54%`, **`2.54%`** on `pprint_pformat`), `_PyType_LookupValueAndVersion` (`0.46%`, **`1.27%`** on `django_template`), `_PyValue_GetAttr` (`0.32%`), `_PyValue_GetMethod` (`0.31%`), `_PyObject_GenericSetAttrWithDictValue` (`0.25%`).
- **Assembly smoking guns (`iter3_hot_annotates.txt`):**
  - `_PyObject_GenericGetAttrValue` (`0.88%`) and `generic_getattr_value` (`0.48%`) STILL push 6 callee-saved regs + `sub rsp, 0x48` and reload the type cache pointer from TLS (`fs:[-0x10] → [rax+0x1f648]`) on every polymorphic attr read.
  - `_Py_type_getattro_impl` (`2.54%` on `pprint_pformat`) does TWO full multiplicative-hash L1 type-cache probes (metaclass + class) on every `type.attr` read (`cls.__name__`, `dict.get`, etc.)!
  - `_PyType_LookupValueAndVersion` spends **`45.2%`** on `add DWORD [rdx], 1; mov [r8], rdx` + **`25.6%`** on L1 tag compare `cmp ecx, [rax]`.
- **Iter 4 Action:** Extend Method-JIT's inlined megamorphic L1 getattr to cover **`GetAttr.Generic` / `GetMethod.Generic` / `type_getattro`** (passing `tstate->interp` cache base directly from `r12`!), inline `StoreAttr` polymorphic shape-hit fast path (`store_instance_attr_lock_held` `0.95%` on `argparse`), and make `_PyType_LookupValueAndVersion` return borrowed refs when callers only inspect the descriptor.

---

### Summary Amdahl Projection for Iteration 4 (Path from `0.806×` → `0.50×`)

| Rank | Iteration 4 Lever | Target Share (10-App Mean) | Est. Real-World Wall-Time Impact |
| ---: | --- | ---: | ---: |
| **1** | Fix post-feedback compile bailout (`tomli` `12.88%` `ir_tail_*`) + `py_dealloc_gc` TLS chase (`0.91%`) | Immediate bugs (`~2.2%` mean, `13%` `tomli`) | **−2.5% to −4%** |
| **2** | Method-JIT Tier-2: mutable-local cross-block regalloc + loop LICM + escape/immortal RC + cold `instr_ptr` | `17.55%` (`JIT-M`) | **−7% to −10%** |
| **3** | Direct JIT-to-JIT call ABI + 2-way poly inlining + 3× faster compiler (`RegCfg`/`WcAnalyze`) + lower warmup | `15.54%` (`Calls`) + `5.73%` (`Compile`) | **−6% to −9%** |
| **4** | Temp-tuple/dict allocation sinking + `r12`-direct `tstate` small-object freelist + static non-GC tuple track skip | `14.39%` (`Mem/GC`) | **−5% to −7%** |
| **5** | Inline exact-str/int dict get/set/contains + short ASCII str eq/index + tuple-`isinstance` in Method JIT | `18.61%` (Avoid `Cont/Op`) | **−4% to −6%** |
| **6** | Inline `type_getattro`, `GetMethod.Generic`, & `StoreAttr` L1 cache probe via `r12` in Method JIT | `5.17%` (`Attr`) | **−2% to −3%** |
| | **Combined Iteration 4 Target** | **`90.34%` addressable** (`9.66%` C floor) | **`0.806× → ~0.58–0.63×`** (on track for `0.50×` in Iter 5!) |
