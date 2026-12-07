# Iteration 2 (`737b5c82e7d`) Post-Landing Benchmark & Perf Analysis

**Candidate Binary:** `tj95-release` @ `737b5c82e7d` (`pyjit-golden-20261207-iter2-thp-trace-inline-gen`)  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), archived Iter 1 (`7ccbe7f3868` in `pyjit/results/iter1_16app_eval/`), and archived Stage 6 (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`)  
**Methodology:** CPU 15 (`bench-run.sh` + `taskset -c 15`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact Stage 6 / Iter 1 flags (`Core 8`: 3 rounds, `Other 8`: 2 rounds, `29 Kernels`: 2 rounds × 5 runs); `perf stat` across 10 apps; `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) across 10 diverse real-world apps using the exact Stage 6/Iter 1 symbol bucketizer; live JIT-M x86-64 disassembly across 9 apps; `-X method_dump=cfg` 5-kind inlining census across 6–8 apps; `perf annotate -M intel` on top post-Iter-2 hotspots.  
**Artifacts:** `pyjit/results/iter2_16app_eval/{iter2_16apps_wall.json,iter2_29kernels.json,iter2_perf_stat.json,iter2_10apps_perf.json,iter2_cont_decomposition.json,iter2_jitm_patterns.json,iter2_inlining_census.json,iter2_hot_annotates.txt}`

---

## Executive Headline

1. **Broad 16-app real-world speedup (`0.906× → 0.864× → 0.834×` vs upstream CPython; `0.895× → 0.864× → 0.831×` vs `golden87`):**
   - **ALL 16 apps (`TRACE=on`):** **`0.834×`** (**`1.20×` faster than CPython**) across the 14 baseline-comparable apps (**−3.7% raw / −3.5% base-norm / −3.8% G87-norm vs Iter 1**; **−6.9% raw / −7.9% base-norm / −7.1% G87-norm cumulative vs Stage 6**). Beats `golden87` on **15/16 apps** (all except `sqlalchemy_declarative` `1.044×`, improved from `1.059×`).
   - **8 Core apps:** `0.818× → 0.785× →` **`0.764×`** (**`1.31×` faster than CPython**; **−3.0% raw / −2.7% base-norm vs Iter 1**, **−5.9% raw / −6.6% base-norm vs Stage 6**). **`tomli_loads` broke the 2× barrier at `0.491×`** (`2.04×` faster than CPython, **−12.3% vs Iter 1**!), **`sympy_expand` flipped faster than CPython (`0.993×`**, −4.6%), `django_template` hit **`0.842×`** (−3.2%), `html5lib` hit **`0.810×`** (−2.4%).
   - **Other 8 apps:** `1.003× → 0.952× →` **`0.911×`** (**`1.10×` faster than CPython**; **−4.4% raw / −4.3% base-norm vs Iter 1**, **−7.9% raw / −9.2% base-norm vs Stage 6**). Standouts: `chameleon` **`0.904×`** (−8.6% vs I1), `sqlglot_optimize` **`0.800×`** (−7.9%; `TRACE=off` **`0.783×`**), `pprint_pformat` **`0.816×`** (−6.2%), `pyflate` **`0.740×`** (−6.1%), and **`bpe_tokeniser` reached CPython parity (`1.000×`**, −3.3%).
   - Only **2 of 14** upstream-comparable apps remain slower than upstream CPython (down from 6/14 in Stage 6 and 4/14 in Iter 1): `argparse_many_optionals` (`1.110×`) and `docutils` (`1.074×`, −2.2% raw vs I1).
   - **Trace JIT `on / off` across 16 apps:** **`0.996×`** (`TRACE=off` alone is **`0.837×`** vs CPython across all 14 comparable apps — Method JIT + runtime drove almost the entire −3.7% Iter 2 gain!).
2. **29 Canonical Kernels (`0.525× → 0.511× → 0.516×` overall; `0.623× → 0.606× → 0.612×` excl. `unpack_sequence`):**
   - **Important split:** Method JIT (`TRACE=off`) improved **`−3.5%`** across the 29 kernels (`0.719× → 0.691×` overall; `0.664× → 0.638×` excl. `unpack_sequence`), with big wins on `nqueens` (−11.5%), `logging_silent` (−12.0%), `deepcopy` (−8.8%), `xml_etree_process` (−6.2%), `pickle` (−5.8%), `generators` (−5.7%), `float` (−5.4%), `regex_compile` (−4.8%).
   - However, **4 Trace-JIT-heavy kernels regressed under `TRACE=on`**: `nbody` (`+38.1%`, `0.144× → 0.200×`), `deltablue` (`+34.6%`, `on/off=1.355×`), `deepcopy_memo` (`+22.5%`, `on/off=1.317×`), and `richards` (`+12.3%`, `on/off=1.237×`) — pulling the 29-kernel `TRACE=on` geomean `+1.1%` base-norm vs Iter 1 (still **−1.6% faster than Stage 6**). Root cause confirmed via `trace_summary`: T3 thrash unlinking (`unlinks={'exits': 1..2}`) + `declined` root gate unlinked hot inner loops (`nbody`: 60,077 `exits_to_copy`; `richards`/`deltablue`: 1.12M–2.32M `exits_linked`).
3. **Iteration 2's Big Engineering Wins — Verified in Hardware & `perf`:**
   - **2 MiB THP RX promotion (`e0589160849`) worked:** `docutils` has **4,096 KB (82% of JIT RX RSS)** on real 2 MiB hugepages (`VmFlags: hg`, VMAs halved `51 → 24`). **iTLB MPKI plunged −23% to −58%** on 6/8 apps (`django` −58%, `docutils` −51%, `sqlalchemy` −34%, `dulwich` −25%, `sympy` −23% — beating Stage 6 on 5/8 apps!) and **L1i MPKI improved on ALL 10/10 apps**.
   - **Method-JIT inlining jumped 10.7× (`0.9% → 9.2%` of ALL Python calls across 6 apps; `21.7%` on `sqlglot_optimize`!)**, slashing `_PyRop_RetireFixed` **−71.4%** (`0.84% → 0.24%`) and `Calls` **−1.16 pp** (`15.29% → 14.14%`).
   - **Native generator lowering (`f5cbb354cb0`) wiped out generator `ir_tail_*` by −93%** (`0.68% → 0.05%`: `Out_ForIter_Gen_entry` `0.32% → 0.02%`, `Out_Yield_Ordinary_entry` `0.15% → 0.00%`, `gen_return` `0.21% → 0.03%`).
   - **128-bit ASCII set bitmap & exact-str hash (`2cabd94c78b`)** slashed `set_lookkey` **−71.2%** (`0.73% → 0.21%`) and `_PyValue_Hash` **−37.8%** (`0.45% → 0.28%`), cutting `tomli_loads` instructions by **−30.9%**.
   - **`ob_flags` HAVE_GC cache (`a270fdc85a1`)** cut `_Py_Dealloc` **−60%** (`0.89% → 0.36%`), **BUT exposed a 4.3× regression in `_Py_NewReference` (`0.19% → 0.82%`, +0.63 pp, 10/10 apps!)** that nearly cancelled the `_Py_Dealloc` win — an instant Iter 3 fix!
4. **Distance to `0.50×` (`2.00×` speed):** We are now at **`0.834×` (`1.20×`)** with an irreducible C-kernel floor of only **`9.94%`** (`90.1%` addressable). To cut the remaining **−40% wall time** (`0.834× → 0.50×`), Iteration 3 must hit the **6 assembly-proven cross-app levers** in Section 5.

---

## 1. Full 16-App Real-World Wall-Time Suite (CPU 15, Interleaved Rounds)

*(Core 8: median of 3 interleaved rounds; Other 8: median of 2 interleaved rounds — exact Stage 6 / Iter 1 flags.)*

| App | Base (ms) | Gold87 (ms) | I2-off (ms) | I2-on (ms) | **I2 / Base** | I1 / Base | S6 / Base | **I2 / G87** | **I2 / I1 (raw)** | **I2 / S6 (raw)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 113.59 | 119.25 | 118.62 | N/A | N/A | N/A | 1.044× | **0.982×** | **0.971×** | 0.995× |
| `dulwich_log` | 64.48 | 65.49 | 62.99 | 63.28 | **0.981×** | 0.982× | 1.015× | 0.966× | 1.003× | **0.966×** | 1.005× |
| `django_template` | 46.17 | 49.30 | 38.88 | 38.86 | **0.842×** | 0.860× | 0.930× | 0.788× | **0.968×** | **0.898×** | 0.999× |
| `mako` | 13.79 | 12.49 | 9.12 | 9.05 | **0.657×** | 0.636× | 0.637× | 0.725× | 1.014× | 1.037× | 0.992× |
| `html5lib` | 67.69 | 64.47 | 55.93 | 54.84 | **0.810×** | 0.827× | 0.867× | 0.851× | **0.976×** | **0.945×** | 0.980× |
| `tomli_loads` | 2270.40 | 2053.14 | 1212.00 | 1114.55 | **0.491×** | 0.550× | 0.605× | 0.543× | **0.877×** | **0.814×** | 0.920× |
| `sympy_expand` | 459.73 | 502.31 | 451.22 | 456.60 | **0.993×** | 1.044× | 1.058× | 0.909× | **0.954×** | **0.939×** | 1.012× |
| `hexiom` | 6.35 | 6.24 | 4.24 | 4.49 | **0.707×** | 0.717× | 0.734× | 0.719× | **0.995×** | **0.976×** | 1.058× |
| **GEOMEAN (Core 8)** | | | | | **0.764× (7)** | 0.785× (7) | 0.818× (7) | **0.804× (8)** | **0.970× (8)** | **0.941× (8)** | **0.994× (8)** |
| `chameleon` | 11.81 | 13.37 | 10.60 | 10.68 | **0.904×** | 0.966× | 1.077× | 0.799× | **0.914×** | **0.831×** | 1.007× |
| `docutils` | 2401.27 | 2766.39 | 2584.60 | 2578.32 | **1.074×** | 1.061× | 1.129× | 0.932× | **0.978×** | **0.949×** | 0.998× |
| `sqlglot_optimize` | 64.95 | 69.23 | 50.88 | 51.97 | **0.800×** | 0.878× | 0.942× | 0.751× | **0.921×** | **0.856×** | 1.021× |
| `pyflate` | 398.74 | 331.36 | 300.31 | 295.09 | **0.740×** | 0.793× | 0.802× | 0.891× | **0.939×** | **0.929×** | 0.983× |
| `pprint_pformat` | 2060.58 | 2287.92 | 1703.39 | 1681.67 | **0.816×** | 0.862× | 0.925× | 0.735× | **0.938×** | **0.884×** | 0.987× |
| `argparse_many_optionals` | 0.69 | 0.77 | 0.76 | 0.76 | **1.110×** | 1.114× | 1.155× | 0.991× | **0.998×** | **0.959×** | 0.998× |
| `bpe_tokeniser` | 4851.92 | 5387.07 | 4900.15 | 4850.25 | **1.000×** | 1.035× | 1.042× | 0.900× | **0.967×** | **0.961×** | 0.990× |
| `networkx_k_core` | N/A* | 2503.35 | 2291.54 | 2289.19 | N/A | N/A | N/A | 0.914× | **0.999×** | 1.016× | 0.999× |
| **GEOMEAN (Other 8)** | | | | | **0.911× (7)** | 0.952× (7) | 1.003× (7) | **0.860× (8)** | **0.956× (8)** | **0.921× (8)** | **0.998× (8)** |
| **GEOMEAN (ALL 16)** | | | | | **0.834× (14)** | **0.864× (14)** | **0.906× (14)** | **0.831× (16)** | **0.963× (16)** | **0.931× (16)** | **0.996× (16)** |

*\*`baseline-default` was built without `_sqlite3` / `_lzma`. Normalized deltas:*
- **Iter 2 / Iter 1:** Core 8 = `0.973×` (base-norm) / `0.973×` (G87-norm); Other 8 = `0.957×` / `0.951×`; **ALL 16 = `0.965×` (−3.5% base-norm, 14 apps) / `0.962×` (−3.8% G87-norm, 16 apps)**.
- **Iter 2 / Stage 6 (cumulative):** Core 8 = `0.934×` / `0.942×`; Other 8 = `0.908×` / `0.915×`; **ALL 16 = `0.921×` (−7.9% base-norm, 14 apps) / `0.929×` (−7.1% G87-norm, 16 apps)**.
- **`TRACE=off` vs `baseline`:** Core 8 = `0.768×`, Other 8 = `0.913×`, **ALL 14 = `0.837×`** (`−3.7%` raw vs I1-off).

---

## 2. 29 Canonical Kernels (CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | **I2 / Base** | I1 / Base | S6 / Base | **I2 / G87** | **I2 / I1 (base-norm)** | **I2 / S6 (base-norm)** | I2-off / Base | I2-off / I1-off | I2 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.516× (1.94×)** | 0.511× | 0.525× | **0.588×** | 1.011× (+1.1%) | **0.984× (−1.6%)** | **0.691×** | **0.966× (−3.5%)** | 0.747× |
| **28 Kernels (excl. `unpack_sequence`)** | **0.612× (1.63×)** | 0.606× | 0.623× | **0.702×** | 1.011× (+1.1%) | **0.984× (−1.6%)** | **0.638×** | **0.965× (−3.6%)** | 0.961× |

- **Top Kernel Wins vs Iter 1 (base-normalized):** `logging_silent` **−12.0%** (`0.524× → 0.461×`), `nqueens` **−11.5%** (`1.002× → 0.887×`), `deepcopy` **−8.8%** (`0.871× → 0.795×`), `xml_etree_process` **−6.2%** (`0.746× → 0.700×`), `pickle` **−5.8%** (`1.056× → 0.995×`), `generators` **−5.7%** (`0.666× → 0.628×`), `float` **−5.4%** (`0.281× → 0.266×`), `regex_compile` **−4.8%** (`0.826× → 0.786×`), `raytrace` **−4.0%** (`0.436× → 0.419×`), `chaos` **−3.7%** (`0.548× → 0.528×`), `xml_etree_generate` **−3.1%**, `xml_etree_iterparse` **−3.1%**.
- **4 Trace-JIT Regressions vs Iter 1 (sole cause of the +1.1% kernel geomean dip):**
  - `nbody`: `0.144× → 0.200×` (**+38.1%**; `trace_summary`: `roots=2, active=1, unlinked=1, aborts={'declined': 1, 'thrash': 1}, exits_to_copy=60,077`).
  - `deltablue`: `0.525× → 0.707×` (**+34.6%**; `on/off=1.355×` — `TRACE=off` is `0.521×`! `trace_summary`: `unlinked=2, aborts={'declined': 8, 'thrash': 2}, exits_linked=2,324,745`).
  - `deepcopy_memo`: `0.660× → 0.809×` (**+22.5%**; `on/off=1.317×` — `TRACE=off` is `0.614×`! `trace_summary`: `unlinked=2, aborts={'declined': 2, 'thrash': 2}, exits_to_copy=24,484`).
  - `richards`: `0.296× → 0.332×` (**+12.3%**; `on/off=1.237×` — `TRACE=off` improved `17.19ms → 16.17ms` (`0.269×`)! `trace_summary`: `unlinked=1, sides=13, exits_linked=1,123,075`).
  - *(Also explains `mako` `+1.4%` (`roots=5, aborts={'length': 1, 'declined': 3}`, dropping `JIT-T` `20.5% → 11.5%`) and `hexiom` `on/off=1.058×`.)*

---

## 3. Post-Iter-2 Hardware Counters (`perf stat`, CPU 15, `TRACE=on`), THP & JIT Code Size

| App | IPC (`S6 → I1 → I2`) | L1i MPKI (`S6 → I1 → I2`) | **iTLB MPKI (`S6 → I1 → I2`)** | BrMiss% | Insns vs I1 | JIT Code (`I1 → I2` KB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.58 → 1.57 → 1.57` | `5.62 → 5.53 → 5.32` | `0.153 → 0.267 →` **`0.130`** (**−51%**) | 1.58% | −0.1% | `4273 → 4192` |
| `sqlglot_optimize` | `1.83 → 1.82 → 1.82` | `5.27 → 5.37 → 4.79` | `0.045 → 0.043 →` **`0.042`** | 1.45% | +2.7%* | `1747 → 1764` |
| `argparse_many_optionals` | `1.31 → 1.32 → 1.31` | `6.58 → 6.44 → 6.38` | `0.455 → 0.459 → 0.500` | 3.01% | −2.2% | `825 → 833` |
| `pprint_pformat` | `1.96 → 1.91 → 1.93` | `8.01 → 9.25 → 9.08` | `0.015 → 0.063 → 0.229` | 0.28% | −2.0% | `307 → 375` |
| `django_template` | `1.76 → 1.76 → 1.77` | `6.34 → 6.70 → 5.94` | `0.040 → 0.108 →` **`0.045`** (**−58%**) | 1.01% | −0.1% | `922 → 979` |
| `dulwich_log` | `1.17 → 1.19 → 1.16` | `7.97 → 7.52 → 7.47` | `0.888 → 1.049 →` **`0.785`** (**−25%**) | 3.03% | +0.4% | `499 → 561` |
| `sqlalchemy_declarative` | `1.23 → 1.24 → 1.25` | `7.93 → 8.22 → 7.52` | `0.410 → 0.477 →` **`0.314`** (**−34%**) | 3.33% | −0.8% | `2781 → 2816` |
| `sympy_expand` | `1.61 → 1.59 → 1.63` | `6.57 → 7.33 → 6.45` | `0.163 → 0.181 →` **`0.139`** (**−23%**) | 1.38% | −0.6% | `1720 → 1826` |
| `tomli_loads` | `— → 2.32 → 2.41` | `— → 4.98 → 4.24` | `— → 0.005 → 0.009` | 0.35% | **−30.9%** | `390 → 464` |
| `mako` | `— → 2.74 → 2.75` | `— → 1.74 → 0.47` | `— → 0.012 → 0.016` | 0.41% | **−5.9%** | `679 → 803` |

*\*`sqlglot_optimize` got −7.9% faster, bumping dynamic `loops` in `ho/run.py` calibration; `loops=1` apps (`docutils`, `pprint`, `sympy`, `tomli`, `dulwich`) are directly comparable.*

**THP Verification (`/proc/<pid>/smaps` on `docutils`):** Host THP is `[madvise]`, and `e0589160849` promoted **4,096 KB (2 × 2 MiB hugepages = 82% of JIT RX RSS)** with `VmFlags: hg`, halving anonymous RX VMAs (`51 → 24`). Remaining gap: small apps (`pprint` 375 KB, `argparse` 833 KB) fall below the 2 MiB active-chunk threshold (`pprint` iTLB MPKI rose `0.063 → 0.229`), and `docutils` still has 22 small (`8–100 KB`) non-THP RX VMAs (cold/trace chunks).

---

## 4. Post-Iter-2 `perf record -F 997 -e cycles:u` 10-App Bucket & Symbol Evolution

### 4.1 Per-App Cycle Profile (Iter 2, `TRACE=on`) & Evolution (Stage 6 → Iter 1 → Iter 2)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | `ir_tail_*` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | 15.8% | 0.9% | 16.7% | 10.6% | 17.9% | 23.3% | 15.5% | 7.1% | 9.7% | 8.79% |
| `mako` | 12.6% | 11.5% | 24.1% | 0.2% | 4.3% | 50.7% | 9.7% | 6.0% | 5.0% | 0.66% |
| `django_template` | 26.1% | 0.1% | 26.2% | 5.1% | 18.1% | 18.7% | 17.3% | 4.3% | 10.2% | **0.99%** |
| `dulwich_log` | 23.5% | 0.3% | 23.8% | 3.4% | 11.3% | 31.3% | 17.4% | 3.2% | 8.8% | 5.38% |
| `tomli_loads` | 27.2% | 4.2% | 31.4% | 2.2% | 8.1% | 36.4% | 12.9% | 2.4% | 6.4% | **0.40%** |
| `sympy_expand` | 17.5% | 0.9% | 18.5% | 11.6% | 16.7% | 22.5% | 15.0% | 5.2% | 10.1% | 3.03% |
| `docutils` | 11.7% | 0.8% | 12.5% | 12.8% | 15.9% | 30.1% | 19.4% | 4.2% | 6.5% | 9.06% |
| `sqlglot_optimize` | 19.8% | 1.9% | 21.7% | 7.5% | 15.3% | 17.3% | 19.7% | 7.8% | 10.9% | **4.81%** |
| `argparse_many_optionals` | 18.7% | 0.5% | 19.2% | 6.9% | 18.0% | 25.6% | 13.9% | 6.5% | 10.5% | 9.29% |
| `pprint_pformat` | 26.5% | 0.0% | 26.5% | 7.2% | 15.7% | 26.1% | 15.2% | 0.8% | 8.9% | 7.16% |
| **Iter 2 10-APP MEAN** | **19.94%** | **2.11%** | **22.05%** | **6.76%** | **14.14%** | **28.20%** | **15.61%** | **4.75%** | **8.71%** | **4.96%** |
| *Iter 1 10-APP MEAN* | *18.57%* | *3.13%* | *21.69%* | *6.88%* | *15.29%* | *28.52%* | *15.47%* | *4.01%* | *8.32%* | *4.82%* |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (Iter 2 − Iter 1)** | **+1.38 pp** | **−1.02 pp** | +0.36 pp | −0.12 pp | **−1.16 pp** | −0.33 pp | +0.14 pp | **+0.74 pp** | +0.38 pp | +0.13 pp |

*(Irreducible C-kernel floor = **9.94%**; Avoidable `Cont/Op` = **17.38%**; Total addressable runtime = **90.06%**.)*

### 4.2 Targeted Symbol Evolution (10-App Mean `% cycles:u`)

| Symbol | Stage 6 | Iter 1 | **Iter 2** | **Delta (I2−I1)** | Verdict |
| --- | ---: | ---: | ---: | ---: | --- |
| `ir_tail_Out_Yield_Ordinary_entry` | 0.14% | 0.15% | **0.00%** | **−0.15 pp (−100%)** | Eliminated by native generator lowering |
| `ir_tail_Out_ForIter_Gen_entry` | 0.25% | 0.32% | **0.02%** | **−0.30 pp (−94%)** | Eliminated by native generator lowering |
| `ir_tail_gen_return` | 0.16% | 0.21% | **0.03%** | **−0.18 pp (−86%)** | Eliminated by native generator lowering |
| `_PyRop_RetireFixed` | 0.86% | 0.84% | **0.24%** | **−0.60 pp (−71%)** | Dead-slot pruning + inlining worked! |
| `set_lookkey` | 0.71% | 0.73% | **0.21%** | **−0.52 pp (−71%)** | 128-bit ASCII bitmap hit (shifted to `_PySet_Contains` `0.59%`) |
| `_Py_Dealloc` | 0.82% | 0.89% | **0.36%** | **−0.54 pp (−60%)** | `ob_flags` HAVE_GC bit works... |
| **`_Py_NewReference`** | *~0.19%* | **0.19%** | **0.82%** | **+0.63 pp (+332%)** | **NEW REGRESSION!** `ob_flags` HAVE_GC check de-inlined & misses `[type+0xa9]` |
| `generic_getattr_value_slow` | 0.00% | 0.84% | **0.39%** | **−0.44 pp (−53%)** | Cached descriptors/dicts moved to fast path |
| `generic_getattr_value` | 1.88% | 1.12% | **1.70%** | +0.58 pp | Now **#1 non-JIT symbol** across 10 apps (`3.71%` `docutils`) |
| `_PyValue_Hash` | 0.51% | 0.45% | **0.28%** | **−0.17 pp (−38%)** | Exact-str fast path works |
| `py_dealloc_gc` | 0.00% | 0.58% | **0.50%** | −0.08 pp (−14%) | Shallow depth check still reads/writes global `gc_dealloc_state` |
| `_PyRop_Bind_builtins_isinstance` | 0.41% | 0.54% | **0.60%** | +0.07 pp | Still out-of-line C call (`2.60%` `sqlglot_optimize`) |
| `unicodekeys_lookup_unicode` | 1.12% | 1.17% | **1.24%** | +0.07 pp | #3 non-JIT symbol (`2.71%` `tomli`, `1.89%` `argparse`) |
| `ir_tail_*` (all) | 4.76% | 4.82% | **4.96%** | +0.13 pp | `django` −2.23 pp, `sqlglot` −1.89 pp, `tomli` −1.00 pp; offset by `argparse` (`3.68% → 9.29%`, uncompiled cold methods) & `docutils` (`9.06%`) |

---

## 5. Deep Assembly Audit & Top 6 Remaining Bottlenecks for Iteration 3

### Inside `JIT-M` (`19.94%` of 10-App Cycles — Live x86-64 Disassembly, 8-App Mean vs Stage 6)

| Micro-Category Inside `JIT-M` | Stage 6 | **Iter 2** | Delta | % of Total Cycles |
| --- | ---: | ---: | ---: | ---: |
| Register ALU / moves / tag shifts | 20.25% | **23.20%** | +2.95 pp | 3.84% |
| Guards / branches / tag checks | 25.98% | **21.07%** | **−4.91 pp** | 3.56% |
| **Frame-slot loads/stores (`[r13+>=0x58]`)** | 17.68% | **16.28%** | −1.40 pp | **2.73%** |
| **Inline RC (`own.Dup` / `own.Close`)** | 8.39% | **13.14%** | **+4.75 pp** | **2.20%** |
| Object/type/dict heap memory loads | 8.84% | **8.08%** | −0.76 pp | 1.34% |
| Dynamic `_PyFb*` / constant-base loads | 6.50% | **7.51%** | +1.01 pp | 1.26% |
| **Stack spills / `tpl_slot` (`[rsp+off]`)** | 7.07% | **5.07%** | **−2.00 pp** | **0.81%** |
| Call dispatch / `tstate` | 2.21% | **2.94%** | +0.73 pp | 0.48% |
| Frame header writes (`[r13+<0x58]`, incl. `instr_ptr`) | 1.28% | **1.46%** | +0.18 pp | 0.25% |
| C-helper `call` instructions | 1.80% | **1.25%** | −0.55 pp | 0.21% |

- **Zero-store duplicates (`zdup`) are now `0` across all 9 apps!**
- **NEW `JIT-M` hotspot — Inline RC jumped `8.39% → 13.14%` (`2.20%` of total cycles; up to `16.4%` in `sympy`, `15.7%` in `sqlglot`, `15.1%` in `sqlalchemy`):** Live disassembly (`django::ForNode.render`, `FilterExpression.resolve`, `sqlalchemy::_instance`) shows every local load/store and inline retire still emits `test [rip+owned_mask], reg; jne; inc/dec DWORD [reg]` even for borrowed/non-escaping locals and constants!
- **Frame-slot `[r13]` + stack spills `[rsp]` remain `21.35%` of `JIT-M` (`3.54%` of total cycles)** because Method JIT still spills locals back to `[r13+off]` at every block/word boundary rather than keeping hot locals in callee-saved registers across basic blocks.
- **`instr_ptr` stores (`mov [r13+0x30], imm`) still occur `118–682` times per app** in just the top 40 functions (`sqlalchemy` 682, `sympy` 582, `docutils` 420, `argparse` 394).

### Ranked Top 6 Iteration 3 Speedup Levers (Path from `0.834×` → `0.50×`)

#### #1. Method-JIT Tier-2: Cross-Block Register Allocation + Borrowed-RC Elision + Cold `instr_ptr` Side Table (`19.94%` `JIT-M`, Est. **−6% to −9%** wall time)
- **What's left:** `[r13]`/`[rsp]` round-trips (**`21.35%`** of `JIT-M` = `3.54%` total) + unelided inline `own.Dup`/`own.Close` (**`13.14%`** of `JIT-M` = `2.20%` total) + dynamic `_PyFb*` loads (**`7.51%`** = `1.26%` total) + `118–682` `instr_ptr` stores per app.
- **Assembly smoking gun:** `django::ForNode.render` spends **6.7%** on back-to-back `test [rip+owned_mask], rax; inc [rax]; mov [r13+0x148], rax; dec [rbx]` pairs; `dulwich::parse_commit` spends **11.4%** on `movabs rax, <const>; inc [rax]; mov [r13+0xe0], rax` + `mov [r13+0x30], r11` before `_PyRop_BuildList`!
- **Iter 3 Action:** Promote hot Python locals to callee-saved registers across basic blocks (eliminating `[r13]` reloads/stores and `own.Dup`/`own.Close` on borrowed reads), skip RC on immortal/constant/borrowed SSA values, bake `_PyFb*` fields with version deopt, and replace eager `[r13+0x30]` stores with a cold PC→word side table.

#### #2. Expand Method-JIT Inlining from `9.2%` → `35–45%+` of Python Calls & Shrink `ir_tail_*` (`14.14%` `Calls` + `4.96%` `ir_tail_*`, Est. **−5% to −8%** wall time)
- **6-App Inlining Census (`Stage 6 → Iter 2`):** Total inlining jumped **10.7×** (`23 / 2,644 = 0.9%` → **`247 / 2,679 = 9.2%`** of ALL Python calls; `167/1076` `Call.Exact`, `53/341` `Call.BoundExact`, `12/43` `Call.Init`, `9/53` `Call.PolyExact`, `6/214` `Call.PyGeneral`). Yet **90.8% of Python calls are STILL NOT inlined!**
- **Why 90.8% are still refused (from `Python/method_inline.c`):**
  1. **Keyword args (`Call.PyGeneral` `6/214 = 2.8%`, `CallKw.Plan` `80` sites):** `bp->keywords == 0 && bp->kwonly_mask == 0` and `co_kwonlyargcount != 0` reject every `f(x, k=v)` call!
  2. **Closures & `*args`/`**kwargs`:** `co_ncellvars != 0 || co_nfreevars != 0` and `CO_VARARGS | CO_VARKEYWORDS` block ORM/AST/template helpers (`sqlalchemy`, `django`, `sympy`, `docutils`).
  3. **Tight size/caller caps:** `MJ_INLINE_MAX_WORDS=96`, `MJ_INLINE_CALLER_BUDGET=200`, `MJ_INLINE_MAX_CALLER_BLKS=512` saturate large callers (`docutils`, `sqlalchemy`, `django`) after just 2–3 inlines.
  4. **Uninlined call kinds (`35.5%` of PyCalls):** `Call.Generic` (`425` sites), `Call.BoundMethod2` (`170` sites), `Call.Bound1` (`73` sites).
- **What's left in `ir_tail_*` (`4.96%`):** Generator `ir_tail_*` is GONE (`0.68% → 0.05%`), leaving `ir_tail_Call_Exact` (`0.41%`), `ir_tail_start_frame` (`0.38%` — **`48.4%`** probing the JIT dispatch bitmap `bt [rsi+r9*8], rax`!), `ir_tail_Return_Empty` (`0.38%`), `ir_tail_ForIter_Generic` (`0.20%`, `1.17%` `pprint`), and warm-up / cold-function dispatch (`argparse` `ir_tail_*` `9.29%`, `docutils` `9.06%`, `sqlalchemy` `8.79%`, where methods execute hundreds of times below the `warmup=1024` compilation threshold — lowering `warmup` for small hot methods or adding a fast template tier slashes `ir_tail_*` directly!).
- **Non-inlined call path:** `_PyEval_VectorValue` (`0.61%`), `call_bind_simple` (`0.57%`), `_PyRop_CallNative` (`0.45%`), `call_bind_general` (`0.41%`), `_PyThreadState_PushFrameUnchecked` (`0.30%`, `72%` SIMD zeroing) all shrink directly as inlining rises.

#### #3. Fix `_Py_NewReference` Regression & Slash Alloc/Dealloc/GC Overhead (`15.61%` `Mem/GC`, Est. **−4% to −6%** wall time)
- **Top Symbols:** `mi_free_ex` (`1.39%`, 10/10), `mi_heap_malloc` (`1.07%`, 9/10), `tuple_dealloc` (`1.06%`, 9/10), `_PyObject_MiMalloc` (`1.00%`, 10/10), **`_Py_NewReference` (`0.82%`, 10/10 — up +4.3×!)**, `list_dealloc` (`0.57%`, 9/10), `py_dealloc_gc` (`0.50%`, 9/10), `_PyRop_TupleAlloc` (`0.50%`, 8/10), `gc_collect_main` (`0.46%`, 7/10, `2.90%` `docutils`), `_PyRop_TupleTrack` (`0.41%`, 8/10), `tuple_alloc` (`0.41%`, 9/10), `_PyMem_MiMalloc` (`0.39%`, 10/10), `_Py_Dealloc` (`0.36%`, 10/10).
- **Assembly Smoking Guns:**
  - **`_Py_NewReference` (`0.82%`, +0.63 pp regression):** `47.4%` on `mov QWORD [rdi], 1` + **`35.5%` on `test BYTE [rax+0xa9], 0x40`** (`TPFLAGS_HAVE_GC` load!) + `9.0%` checking `_PyRuntime+0x2a68`. **Immediate fix:** inline `ob_refcnt=1` + compile-time-known `OB_FLAG_HAVE_GC` directly in `_PyObject_GC_New` / `_PyObject_Init` (eliminating the out-of-line call AND the `tp_flags` cache miss — recovers `~0.7%` across 10/10 apps immediately!).
  - **`_Py_Dealloc` (`0.36%`) & `py_dealloc_gc` (`0.50%`):** `59.0%` of `_Py_Dealloc` is checking unused hook `_PyRuntime+0x2a68`; `72%` of `py_dealloc_gc` is incrementing/decrementing global `gc_dealloc_state` around `call [rsi+0x30]` even for shallow leaf containers!
  - **Tuples remain #1 alloc/dealloc object type (`tuple_dealloc` `1.06%` + `_PyRop_TupleAlloc` `0.50%` + `_PyRop_TupleTrack` `0.41%` + `tuple_alloc` `0.41%` = `2.38%`!):** `_PyRop_TupleTrack` still spends `64.4%` checking every element's `ob_flags` in a C call (`1.60%` `pprint`), and `tuple_dealloc` spends `17.8%` on `endbr64` + `16.7%` TLS freelist check + `18%` GC unlinking. Skip `_PyRop_TupleTrack` in JIT for known-atomic elements, inline small-tuple freelist pop/push, and sink temporary arg/unpack tuples once inlining expands.
  - **`_PyObject_MiMalloc` (`1.00%`) + `mi_heap_malloc` (`1.07%`) + `mi_free_ex` (`1.39%`) = `3.46%`:** `_PyObject_MiMalloc` spends `40.8%` on TLS/thread-id guards before `mi_heap_malloc` (`84.9%` free-list pop); `mi_free_ex` spends `39.0%` on page-flag check (`cmp BYTE [rdi+0xe], 0`) + `40.5%` segment/page arithmetic. Thread-local small-object bump/freelist fast path or inline `tstate->mimalloc_heap` skips the TLS lookup.

#### #4. Inline Hot Container & Builtin Fast Paths in Method JIT (`17.38%` Avoidable `Cont/Op`, Est. **−4% to −6%** wall time)
- **Avoidable `Cont/Op` Subcategories (10-app mean):** Dict hash lookup/insert **`5.98%`** (up from `5.69%`), VM op dispatch **`3.65%`**, other container VM **`3.15%`**, list/tuple/deque **`1.63%`**, str VM ops **`1.42%`**, set lookup **`1.15%`**, type/`isinstance` **`0.30%`** (plus `_PyRop_Bind_builtins_isinstance` **`0.60%`** in `Calls`).
- **Assembly Smoking Guns:**
  - **Dict lookup (`unicodekeys_lookup_unicode` `1.24%` + `_Py_dict_lookup` `0.50%` + `insertdict` `0.48%` + `dict_lookup_general` `0.43%` = `2.65%` top 4 symbols alone, `5.98%` total):** `_Py_dict_lookup` spends **`66.0%`** checking `dk_kind` before calling `unicodekeys_lookup_unicode` (`22.8%` key ptr eq + `18.1%` `dk_indices` byte probe + `12.6%` `ob_hash` eq). **Iter 3 Action:** Inline exact-`str` (and exact-`int`) `Subscript.Dict` / `Contains.Dict` 1–2 probe fast path directly in Method JIT (bypassing both `_Py_dict_lookup` and `unicodekeys_lookup_unicode` on hits!).
  - **`_PyRop_Bind_builtins_isinstance` (`0.60%` 10-app mean, `2.60%` `sqlglot_optimize`):** Still an out-of-line C call! **Iter 3 Action:** Inline O(1) `primary_supers` check for `isinstance(x, C)` AND unrolled 2–4 tuple `isinstance(x, (A, B))` directly in Method JIT.
  - **`_PySet_Contains` (`0.59%` 10-app mean, `5.29%` `tomli_loads`!):** `perf annotate` caught GCC spilling the 128-bit `ascii_bitmap` to stack (`movaps [rbp-0x40], xmm0; mov rax, [rbp+rax*8-0x40]`), causing a **`36.1%` store-to-load stall** inside the C call! **Iter 3 Action:** Fix the C bit-test to direct branchless `bt` (no stack spill) AND inline constant-frozenset ASCII bitmap check directly in Method JIT (4 instructions — cuts another ~4% off `tomli_loads`!).

#### #5. Inline Megamorphic Attribute L1 Cache Probe in Method JIT (`6.76%` `Attr` — `12.8%` `docutils`, `11.6%` `sympy`, `10.6%` `sqlalchemy`, Est. **−2.5% to −3.5%** wall time)
- **What's left:** `98004028978` halved `generic_getattr_value_slow` (`0.84% → 0.39%`), shifting hits into `generic_getattr_value` (**`1.70%`**, now the **#1 non-JIT symbol across all 10 apps**, `3.71%` `docutils`), plus `_Py_type_getattro_impl` (`0.63%`, `2.85%` `pprint_pformat`) and `_PyType_LookupValueAndVersion` (`0.41%`, `0.97%` `sympy`).
- **Assembly Smoking Gun:** `generic_getattr_value` spends **`30.2%`** on L1 Way-0 tag compare (`cmp r14d, [rsi]; jne`), `10.0%` entry-kind switch, and `6.4%` epilogue — paying full C-call + stack-frame overhead for every polymorphic attribute read!
- **Iter 3 Action:** Inline a compact 2-way (or 1-way L1 + shape-cached) megamorphic attr/method lookup directly in Method JIT (covering `INLINE_SLOT`, `DESCR_METHOD`, `DESCR_GETSET`, and class-attr hits), and inline `_Py_type_getattro_impl` class-attribute reads for `type` receivers (`pprint_pformat` `2.85%`).

#### #6. Fix Trace-JIT T3 Thrash/Decline Regressions & Small-App THP Threshold (`29 Kernels` + `mako` + `hexiom` + `pprint`/`argparse` iTLB, Est. **−1.5% to −2.5%** on 29 kernels & targeted apps)
- **Trace JIT:** Diagnose & fix why T3 thrash unlinking + `declined` root gate unlinked hot loops in `nbody` (`+38.1%`), `deltablue` (`+34.6%`), `deepcopy_memo` (`+22.5%`), `richards` (`+12.3%`), `hexiom` (`on/off=1.058×`), and `mako` (`declined=3`, `JIT-T` halved `20.5% → 11.5%`). Fixing these 4 kernels alone immediately drops the 29-kernel geomean from `0.516×` to **`~0.485×` (`>2.06×` faster than CPython!)**.
- **THP completeness:** Lower the 2 MiB THP promotion threshold (or back the primary hot+cold pools with a single 2 MiB THP-advised arena from the first compilation) so `<1 MB` apps (`pprint_pformat` iTLB `0.229`, `argparse` `0.500`) and `docutils`'s 22 small non-THP RX VMAs also live on 2 MiB hugepages.

---

### Summary Amdahl Projection for Iteration 3

| Lever | Target Share (10-App Mean) | Est. Real-World Wall-Time Impact |
| --- | ---: | ---: |
| 1. Method-JIT Tier-2 (cross-block regalloc + borrowed RC + cold `instr_ptr`) | `19.94%` (`JIT-M`) | **−6% to −9%** |
| 2. Expand Inlining (`9.2% → 40%+`: kwargs, closures, budgets) + lower `ir_tail_*` | `14.14%` (`Calls`) + `4.96%` (`ir_tail`) | **−5% to −8%** |
| 3. Fix `_Py_NewReference` regression + inline tuple alloc/track + `py_dealloc_gc` | `15.61%` (`Mem/GC`) | **−4% to −6%** |
| 4. Inline exact-str dict probe, `isinstance` primary-supers, & ASCII set bitmap | `17.38%` (Avoid `Cont/Op`) | **−4% to −6%** |
| 5. Inline L1 megamorphic `generic_getattr` & `type_getattro` in Method JIT | `6.76%` (`Attr`) | **−2.5% to −3.5%** |
| 6. Fix Trace T3/decline regressions (`nbody`/`deltablue`/`richards`/`mako`) + small-app THP | Kernels + `iTLB` | **−1% to −2%** apps (**−5% to −6%** kernels!) |
| **Combined Iteration 3 Target** | **`90.1%` addressable** | **`0.834× → ~0.64–0.68×`** (halfway from `0.834×` to `0.50×`!) |
