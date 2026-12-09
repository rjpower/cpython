# Iteration 6 (`a1598f9c803`) Post-Landing Benchmark & Perf/Asm Evaluation

**Candidate Binary:** `tj95-release` @ `a1598f9c803` (`pyjit-golden-20261208-iter6-opt3-builtins-weakref64-dict-reentry`)  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), archived Iter 5 (`8bec85b9eb5` in `pyjit/results/iter5_16app_eval/`), Iter 4 (`282245fc07b`), Iter 3 (`8181b7b66f6`), Iter 2 (`737b5c82e7d`), Iter 1 (`7ccbe7f3868`), and Stage 6 (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`).  
**Methodology:** Quiet CPU 15 inside `bench.slice` (`bench-run.sh` wrapping outer driver so all children inherit `bench.slice` without stripping `PYTHON_TRACE`/`PYTHONPATH`, gated on `<15%` host CPU via `/proc/stat`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact Stage 6 / Iter 1–5 schedules (`Core 8`: 3 rounds, `Other 8`: 2 rounds, `29 Kernels`: 2 rounds × 5 runs, per-benchmark `timeout=90`); non-multiplexed 2-pass `perf stat` across 10 canonical apps + `networkx_k_core` + `hexiom` (`TRACE=on`/`off`); `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) using the exact Stage 6 / Iter 1–5 calibrated symbol bucketizer; live JIT-M x86-64 disassembly (64B `_PyInterpreterFrame`: header `<0x40`, `instr_ptr` at `0x20`, `return_pc` at `0x30`, `slots[0]` at `0x40`); `-X method_dump=cfg/inline` inlining census; `perf annotate -M intel` on top 25 non-irreducible C hotspots + top `networkx_k_core` hotspots + live JIT-M windows.  
**Artifacts:** `apps_16.json`, `kernels_29.json`, `perf_stat.json`, `perf_buckets.json`, `cont_decomposition.json`, `jitm_patterns.json`, `inlining_census.json`, `hot_annotates.txt`, `annotated_asm.md`.

---

## Executive Headline

1. **16-App Real-World Suite Hits `0.750×` (`1.33×` Faster Than CPython — −1.4% Base-Norm / −1.3% Raw vs Iter 5, −17.1% Cumulative vs Stage 6) — `docutils` Crosses `<1.00×` to Beat CPython:**
   - **ALL 16 apps (`TRACE=on`):** **`0.7505×`** across the 14 baseline-comparable apps (**−1.26% raw / −1.38% base-norm vs Iter 5 `0.761×`**; **−17.14% base-norm cumulative vs Stage 6 `0.906×`**); **`0.7634×`** vs `golden87` across all 16 apps.* `TRACE=off` is **`0.7501×`** (`on/off = 1.003×`, **−1.70% raw vs I5-off**).
   - **8 Core apps:** `0.818× → 0.785× → 0.764× → 0.743× → 0.714× → 0.689× →` **`0.686×`** (**`1.46×` faster than CPython**, **`0.735×`** vs `golden87`; **−0.66% raw / −0.34% base-norm vs Iter 5**). Standouts: **`mako` plunged −6.0% raw (`0.579× → 0.545×`, `1.83×` faster!)**, **`tomli_loads` −3.5% raw (`0.450× → 0.436×`, `2.29×` faster!)**, **`hexiom` −2.9% raw (`0.681× → 0.666×`, `on/off` cut in half `1.109× → 1.051×`!)**.
   - **Other 8 apps:** `1.003× → 0.952× → 0.911× → 0.875× → 0.844× → 0.841× →` **`0.821×`** (**−2.41% base-norm / −1.85% raw vs Iter 5**, **`0.793×`** vs `golden87`, `TRACE=off` **`0.815×`** **−2.66% raw vs I5-off**!). Standouts: **`chameleon` plunged −11.4% raw (`0.950× → 0.847×`!)**, **`sqlglot_optimize` plunged −6.7% raw (`0.805× → 0.751×`, completely curing Iter 5's `+4.2%` regression AND beating Iter 4 `0.772×`!)**, **`docutils` −1.3% (`1.011× → 0.998×` on / `0.987×` off — beats CPython for the first time!)**, **`pprint_pformat` −1.1% raw (`0.735×`)**.
2. **29 Canonical Kernels Drop Another −1.2% to `0.474×` (`2.11×` Faster Than CPython; 28 Excl. Unpack `0.560×` = `1.79×` Faster!):**
   - **All 29 Kernels (`TRACE=on`):** **`0.4738×`** (**−1.22% base-norm / −0.92% G87-norm vs Iter 5 `0.480×`**, **−9.70% vs Stage 6**); **`TRACE=off` = `0.6573×`** (**−1.40% raw vs I5-off**).
   - **28 Kernels (excl. `unpack_sequence`):** **`0.5596×`** (**−1.40% base-norm / −1.00% G87-norm vs Iter 5 `0.568×`**, **`0.640×`** vs `golden87`); **`TRACE=off` = `0.6055×`** (**−1.50% raw vs I5-off**).
   - Standouts: **`chaos` plunged −18.0% base-norm (`0.568× → 0.466×`, curing Iter 5's `+17.1%` bug and beating Iter 4 `0.485×`!)**, **`deepcopy_memo` −6.0% (`0.642× → 0.604×`, curing Iter 5's `+7.6%` bug!)**, `coroutines` −5.5%, `generators` −4.8%, `logging_simple` −4.1%, `regex_compile` −3.6%, `logging_silent` −3.1%, `deltablue` −2.7%, **`raytrace` −1.5% (`0.355× → 0.349×`)**.
3. **All Five Iteration 6 Tracks Verified Directly in Hardware & `perf`:**
   - **Track 6-Clean (`942ccea1925`):** Completely cured all 3 Iter 5 regressions: `sqlglot_optimize` **`−6.7%`** (`ir_tail_*` **`12.08% → 4.64%`**, `Calls` **`19.7% → 12.7%`**), `chaos` **`−18.0%`**, `deepcopy_memo` **`−6.0%`**.
   - **Track 6A (Opt v3 + Multi-Return/Poly Inlining `8f56d9c8c4a`..`10b2416b4eb`):** Inlined sites surged **`+28.1%`** across 8 apps (`572 → 733`, including **`154` multi-return inlines** and `15` poly inlines); inside `JIT-M`, `guard_branch_alu` plunged **`−3.91 pp` (`31.68% → 27.77%`)**, `frame_slot_rw` plunged **`−3.31 pp` (`15.24% → 11.93%`)**, and `ForIter` index retagging disappeared in `networkx::core_number`. *However*, `Compile` **rose `+1.50 pp` (`8.35% → 9.86%`, 9-app `6.26% → 7.47%`)** because more methods & larger inlined CFGs ran full dominance/liveness passes (`mj_dom_build` `0.48% → 0.67%`!).
   - **Track 6B (2 MB Hot-Only Code Budget + UCS4 `GetItem.Str` + Baked Calls/Intrinsics `17a0d4a2b80`..`6e9c3190731`):** `ir_tail_*` plunged **`−1.49 pp`** across the 9 steady-state apps (`5.70% → 4.21%`: `docutils` **`9.60% → 6.12%`**, `sqlalchemy` **`10.80% → 7.59%`**, `sqlglot` **`12.08% → 4.64%`**), compiled codes jumped on `docutils` (`236 → 390`, `6144 KB` THP!) and `sqlalchemy` (`234 → 382`), and `_PyRop_UnicodeAsciiChar` fell **`−38%`** on `tomli_loads` (`4.21% → 2.59%`), driving `tomli_loads` to **`0.436×`**.
   - **Track 6C (`weakref64` 80B→64B Instances + Streamlined `MiMalloc`/`GetAttr` `09003d17d35`..`52b1994f046`):** **L1d MPKI dropped on 10 of 13 runs** (`tomli` **−12.3%**, `django` **−6.2%**, `docutils` **−5.7%**, `networkx` **−4.9%**, `dulwich` **−2.9%**, `sympy` **−2.5%**, `sqlalchemy` **−1.8%**); `_PyObject_GenericGetAttrValue` fell **−35%** (`0.95% → 0.62%`), `_PyObject_MiMalloc` fell **−18%** (`0.80% → 0.66%`), `raytrace` dropped `−1.5%`, `docutils` broke `<1.00×`.
   - **Track 6D (Width-Specialized Dict Probe-1+ + Inline `<=16B` Join + List Fast Paths + Trace Reentry/Thrash Gate `ca19198bad3`..`a1598f9c803`):** `unicodekeys_lookup_unicode` fell **−89%** (`0.70% → 0.08%`), `dict_lookup_general` **−54%** (`0.54% → 0.25%`), `_PyDict_GetValue` **−90%** (`0.30% → 0.03%`); `unicode_join_values_ascii_fast` fell **−32%** on `mako` (`5.70% → 3.87%`, driving `mako` **−6.0%** to `0.545×`!); `networkx_k_core` `TRACE=off` improved **−1.7%** (`2276 → 2238 ms`, dict C helpers down `−3.37 pp`); `hexiom` `on/off` cut in half (`1.109× → 1.051×`).
4. **Key Remaining Drag Exposed by Iter 6 Profile (Immediate Iter 7 Targets):**
   - **Out-of-Line Python Calls + Returned-Tuple Churn (`16.4%` combined):** `83.8%` of Python calls (`3,801 / 4,534`, incl. `1,757` monomorphic `Call.Exact` + `Call.BoundExact`) still cross the continuation-table ABI (`Calls` `13.69%`, `JIT-M` call dispatch/header `1.47%`), and **`tuple_dealloc` rose to `#1` non-irreducible C symbol (`1.22%`, `2.25%` of `tomli_loads`)** from un-sunk tuple returns.
   - **Compile-Time Inflation (`Compile` `9.86%` 10-app / `7.47%` 9-app, UP `+1.50 pp`):** `mj_dom_build` (`0.67%`, #7 overall!), `mj_compute_tpl_liveness` (`0.63%`), `_PyIR_Assemble` (`0.58%`), `_PyCfg_LowerCode` (`0.42%`), `_PyMethodJit_EmitMethod` (`0.41%`), `_PyRegCfg_Compact` (`0.39%`), and `compact_op` (`0.39%`) now consume `8–14%` of `dulwich`/`django`/`sqlalchemy`/`sqlglot` and `31.4%` of `argparse` — explaining the slight `+1–2.8%` compile-bound drag on `dulwich`, `html5lib`, `django`, `sympy`, and `sqlalchemy`.
   - **Remaining `hexiom` Short-Trip Trace Overhead (`on/off = 1.051×`) & `networkx` `list_remove` (`7.00%`) / `PyValue_FromObjectBorrow` (`3.91%`):** `hexiom`'s two hottest active trace trees still exit on `75%–89%` of iterations (`1.13–1.33` mean trips/entry); `list_remove` burns `76.7%` of its cycles on `INCREF`/`DECREF` RFO misses before checking pointer equality; `PyValue_FromObjectBorrow` burns `98.8%` on `ob_type` cache misses for known-`PyUnicode` dict keys.
5. **Exact Distance to `0.50×` (`2.00×` Speed):** From **`0.7505×`** to **`0.500×`** requires a **`−33.4%`** wall-time cut. With the irreducible C-kernel floor at **`8.62%`** (`9.17%` incl. `unicode_join_values_ascii_fast`), **`~90.8%–91.4%`** remains addressable — eliminating **`~36.5%`** of remaining addressable overhead reaches `0.50×`.

*\*Note on `golden87-release` control drift: across this evaluation session, `baseline-default` medians matched Iter 5 within `±0.8%` on 12/14 apps, whereas `golden87-release` ran `−2.9%` to `−4.4%` faster on 9/16 apps (`sqlalchemy −3.2%`, `dulwich −3.0%`, `django −3.7%`, `html5lib −3.6%`, `sympy −3.3%`, `sqlglot −4.4%`, `pprint −3.5%`, `argparse −3.9%`). Consequently, `I6/Base` (`0.761× → 0.7505×`, `−1.38%`) and `I6/I5 raw` (`−1.26%`) reflect the true Iter 6 delta, while `I6/G87` (`0.755× → 0.763×`) absorbs the G87 session shift.*

---

## 1. Full 16-App Real-World Wall-Time Suite (Quiet CPU 15, Interleaved Rounds)

*(Core 8: median of 3 interleaved rounds; Other 8: median of 2 interleaved rounds — exact Stage 6 / Iter 1–5 methodology.)*

| App | Base (ms) | Gold87 (ms) | I6-off (ms) | I6-on (ms) | **I6 / Base** | I5 / Base | S6 / Base | **I6 / G87** | **I6 / I5 (raw)** | **I6 / I5 (base-norm)** | **I6 / S6 (base-norm)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 112.28 | 114.05 | 114.51 | N/A | N/A | N/A | 1.020× | +0.5% | N/A | N/A | 1.004× |
| `dulwich_log` | 68.24 | 64.80 | 59.60 | 58.75 | **0.861×** | 0.840× | 1.015× | **0.907×** | +2.6% | +2.5% | **0.849×** | **0.986×** |
| `django_template` | 46.19 | 49.46 | 33.53 | 33.79 | **0.732×** | 0.719× | 0.930× | **0.683×** | +0.8% | +1.8% | **0.787×** | 1.008× |
| `mako` | 13.60 | 12.32 | 8.05 | 7.42 | **0.545×** | 0.579× | 0.637× | **0.602×** | **−6.0%** | **−5.8%** | **0.856×** | **0.921×** |
| `html5lib` | 66.56 | 64.13 | 49.87 | 50.23 | **0.755×** | 0.734× | 0.867× | **0.783×** | +2.2% | +2.8% | **0.871×** | 1.007× |
| `tomli_loads` | 2245.40 | 2067.44 | 986.37 | 979.55 | **0.436×** | 0.450× | 0.605× | **0.474×** | **−3.5%** | **−3.1%** | **0.721×** | **0.993×** |
| `sympy_expand` | 451.92 | 499.18 | 430.06 | 430.32 | **0.952×** | 0.934× | 1.058× | **0.862×** | +1.3% | +1.9% | **0.900×** | 1.001× |
| `hexiom` | 6.22 | 5.92 | 3.94 | 4.15 | **0.666×** | 0.681× | 0.734× | **0.700×** | **−2.9%** | **−2.2%** | **0.907×** | 1.051×† |
| **GEOMEAN (Core 8)** | | | | | **0.686× (7)** | 0.689× (7) | 0.818× (7) | **0.735× (8)** | **−0.7% (8)** | **−0.3% (7)** | **0.839× (7)** | **0.996× (8)** |
| `chameleon` | 12.15 | 13.99 | 10.05 | 10.29 | **0.847×** | 0.950× | 1.077× | **0.736×** | **−11.4%** | **−10.8%** | **0.787×** | 1.024× |
| `docutils` | 2413.50 | 2716.08 | 2381.51 | 2407.50 | **0.998×** | 1.011× | 1.129× | **0.886×** | **−1.1%** | **−1.3%** | **0.883×** | 1.011× |
| `sqlglot_optimize` | 64.08 | 67.73 | 47.19 | 48.13 | **0.751×** | 0.805× | 0.942× | **0.711×** | **−6.7%** | **−6.7%** | **0.797×** | 1.020× |
| `pyflate` | 395.36 | 325.46 | 222.89 | 218.49 | **0.553×** | 0.538× | 0.802× | **0.671×** | +1.4% | +2.8% | **0.689×** | **0.980×** |
| `pprint_pformat` | 2063.19 | 2320.83 | 1509.84 | 1515.86 | **0.735×** | 0.737× | 0.925× | **0.653×** | **−1.1%** | **−0.3%** | **0.794×** | 1.004× |
| `argparse_many_optionals` | 0.69 | 0.77 | 0.74 | 0.75 | **1.080×** | 1.082× | 1.155× | **0.973×** | +1.6% | **−0.2%** | **0.935×** | 1.016× |
| `bpe_tokeniser` | 4886.66 | 5360.93 | 4444.66 | 4408.66 | **0.902×** | 0.899× | 1.042× | **0.822×** | +1.4% | +0.4% | **0.866×** | **0.992×** |
| `networkx_k_core` | N/A* | 2408.61 | 2238.47 | 2317.14‡ | N/A | N/A | N/A | **0.962×** | +1.8%‡ | N/A | N/A | 1.035×‡ |
| **GEOMEAN (Other 8)** | | | | | **0.821× (7)** | 0.841× (7) | 1.003× (7) | **0.793× (8)** | **−1.8% (8)** | **−2.4% (7)** | **0.818× (7)** | 1.010× (8) |
| **GEOMEAN (ALL 16)** | | | | | **0.7505× (14)** | **0.761× (14)** | **0.906× (14)** | **0.763× (16)** | **−1.3% (16)** | **−1.4% (14)** | **0.829× (14)** | **1.003× (16)** |

*\*`baseline-default` lacks `_sqlite3` / `_bz2` (all 16/16 run on `golden87` & `tj95-release`, where **15/16 beat `golden87`**). †`hexiom` `on/off` halved from `1.109×` → `1.051×` (still `+5.1%` short-trip overhead). ‡`networkx_k_core` `TRACE=off` improved **−1.7%** (`2276.3 → 2238.5 ms`); `TRACE=on` had bimodal rounds (`2408.5 ms` r1, `2225.8 ms` r2; r2 is **−2.2%** vs Iter 5).*

- **Trajectory (`ALL 14 / Base`):** `0.906× (S6) → 0.864× (I1) → 0.834× (I2) → 0.806× (I3) → 0.776× (I4) → 0.761× (I5) →` **`0.7505× (I6)`** (**−17.14% cumulative**; **13 of 14 baseline-comparable apps now beat CPython**, with `docutils` crossing `0.998×` and only startup-bound `argparse_many_optionals` at `1.080×`!).
- **`TRACE=off` vs `baseline`:** Core 8 = `0.690×`, Other 8 = `0.815×`, **ALL 14 = `0.7501×`** (**−1.70% raw vs I5-off**).

---

## 2. 29 Canonical Kernels (Quiet CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | **I6 / Base** | I5 / Base | I4 / Base | S6 / Base | **I6 / G87** | **I6 / I5 (base-norm)** | **I6 / S6 (base-norm)** | I6-off / Base | I6 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.474× (2.11×)** | 0.480× | 0.480× | 0.525× | **0.539×** | **0.988× (−1.2%)** | **0.903× (−9.7%)** | **0.657×** | 0.721× |
| **28 Kernels (excl. `unpack_sequence`)** | **0.560× (1.79×)** | 0.568× | 0.568× | 0.623× | **0.640×** | **0.986× (−1.4%)** | **0.899× (−10.1%)** | **0.606×** | 0.924× |

<details>
<summary>Per-kernel ratios vs baseline, golden87, and Iter 5 (all 29 kernels, sorted by I6/I5 base-norm)</summary>

| Kernel | I6 / Base | I5 / Base | I6 / I5 (bn) | I6 / I5 (raw) | I6 / G87 | I6-off / Base | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `chaos` | **0.466×** | 0.568× | **−18.0%** | **−18.9%** | 0.608× | 0.465× | 1.002× |
| `logging_format` | **0.765×** | 0.816× | **−6.3%** | +4.1%* | 0.822× | 0.751× | 1.018× |
| `deepcopy_memo` | **0.604×** | 0.642× | **−6.0%** | **−6.5%** | 0.575× | 0.592× | 1.020× |
| `coroutines` | **0.737×** | 0.780× | **−5.5%** | **−5.3%** | 0.743× | 0.744× | 0.991× |
| `generators` | **0.628×** | 0.659× | **−4.8%** | **−4.4%** | 0.763× | 0.664× | 0.945× |
| `logging_simple` | **0.740×** | 0.772× | **−4.1%** | **−1.1%** | 0.761× | 0.760× | 0.973× |
| `regex_compile` | **0.726×** | 0.753× | **−3.6%** | **−2.2%** | 0.763× | 0.723× | 1.003× |
| `logging_silent` | **0.438×** | 0.452× | **−3.1%** | −0.1% | 0.488× | 0.364× | 1.202× |
| `deltablue` | **0.523×** | 0.538× | **−2.7%** | **−3.1%** | 0.549× | 0.745× | 0.703× |
| `raytrace` | **0.349×** | 0.355× | **−1.5%** | **−1.5%** | 0.440× | 0.349× | 1.002× |
| `spectral_norm` | **0.055×** | 0.056× | **−1.2%** | −0.5% | 0.106× | 0.191× | 0.290× |
| `float` | **0.271×** | 0.273× | **−0.9%** | **−2.4%** | 0.437× | 0.408× | 0.663× |
| `deepcopy_reduce` | **0.725×** | 0.731× | **−0.8%** | −0.6% | 0.750× | 0.705× | 1.029× |
| `nqueens` | **0.787×** | 0.791× | **−0.5%** | −0.4% | 0.748× | 0.810× | 0.973× |
| `nbody` | **0.144×** | 0.145× | **−0.2%** | +0.3% | 0.234× | 0.269× | 0.537× |
| `xml_etree_parse` | **0.844×** | 0.845× | **−0.1%** | +2.8% | 0.966× | 0.845× | 0.999× |
| `pickle` | 1.007× | 1.006× | +0.1% | −0.3% | 0.984× | 0.990× | 1.017× |
| `xml_etree_process` | 0.694× | 0.690× | +0.5% | +0.0% | 0.786× | 0.680× | 1.021× |
| `xml_etree_generate` | 0.656× | 0.652× | +0.8% | +1.1% | 0.777× | 0.645× | 1.017× |
| `comprehensions` | 0.760× | 0.753× | +0.9% | +0.0% | 0.702× | 0.683× | 1.112× |
| `unpickle` | 0.895× | 0.887× | +0.9% | +0.2% | 0.943× | 0.902× | 0.993× |
| `deepcopy` | 0.793× | 0.785× | +1.0% | +1.1% | 0.768× | 0.730× | 1.085× |
| `go` | 0.705× | 0.696× | +1.3% | +0.6% | 0.786× | 0.708× | 0.996× |
| `json_dumps` | 0.896× | 0.875× | +2.3% | +1.5% | 0.869× | 0.854× | 1.049× |
| `fannkuch` | 0.709× | 0.689× | +2.9% | +1.9% | 0.763× | 0.712× | 0.995× |
| `json_loads` | 0.863× | 0.837× | +3.2% | +4.0% | 0.973× | 0.863× | 1.001× |
| `unpack_sequence` | **0.004×** | 0.004× | +3.9% | +1.0% | 0.004× | 6.553× | 0.001× |
| `xml_etree_iterparse` | 0.793× | 0.763× | +3.9% | +4.1% | 0.854× | 0.793× | 0.999× |
| `richards` | **0.257×** | 0.245× | +4.9%* | +0.5% | **0.430×** | 0.256× | 1.007× |

*\*`richards` raw was `+0.5%` (`I6/G87` improved `0.431× → 0.430×`; `baseline` ran `−4.2%` faster in this session); `logging_format` `baseline` ran `+11.1%` slower.*

</details>

- **16 of 29 kernels improved** (`28/29 < 1.0×` vs CPython, **`29/29 < 1.0×` vs `golden87`**). Track 6-Clean + Track 6A/6C completely eliminated Iter 5's `chaos` (`−18.0%`) and `deepcopy_memo` (`−6.0%`) regressions and pushed `coroutines` (`−5.5%`), `generators` (`−4.8%`), `deltablue` (`−2.7%`), and `raytrace` (`−1.5%`) to new bests. Watch items: `json_loads` (`+4.0%` raw) and `xml_etree_iterparse` (`+4.1%` raw), plus trace `on/off` on `logging_silent` (`1.202×`), `comprehensions` (`1.112×`), and `deepcopy` (`1.085×`).

---

## 3. Post-Iter-6 Hardware Counters (`perf stat`, Quiet CPU 15), THP & JIT Code Size

*(Non-multiplexed 2-pass `perf stat`: Pass 1 = 6 front-end/branch events; Pass 2 = `L1-dcache-load-misses:u` + `dTLB-load-misses:u`.)*

| App | IPC (`I5 → I6`) | L1i MPKI (`I5 → I6`) | **L1d MPKI (`I5 → I6`)** | iTLB MPKI (`I5 → I6`) | dTLB MPKI (`I5 → I6`) | BrMiss% (`I5 → I6`) | Insns (`I5 → I6`) | Hot / Tot Code (KB) | Codes (`I5→I6`) | THP Huge |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.619 → 1.584` (−2.2%) | `5.07 →` **`4.98`** | `23.84 →` **`22.47`** (**−5.7%**) | `0.134 → 0.260` | `0.297 →` **`0.282`** | `1.62 → 1.64%` | `53.93 → 54.21G` | `4115 / 7380` | `236 →` **`390`** | **6144 KB** |
| `sqlglot_optimize` | `1.735 → 1.683` (−3.0%) | `4.38 →` **`4.05`** (−8%) | `19.85 → 20.06` (+1.0%) | `0.056 → 0.080` | `0.220 → 0.233` | `2.01 → 2.15%` | `3.37 →` **`3.31G`** (−1.7%) | `1048 / 1844` | `131 → 136` | **4096 KB** |
| `argparse_many_optionals` | `1.357 → 1.336` (−1.5%) | `5.00 → 5.09` | `26.93 →` **`26.49`** (**−1.6%**) | `0.315 → 0.344` | `0.369 →` **`0.343`** | `3.50 → 3.64%` | `1.31 → 1.34G` (+2.5%) | `464 / 814` | `33 → 42` | **4096 KB** |
| `pprint_pformat` | `2.053 → 2.044` (−0.4%) | `7.12 → 7.13` | `5.72 → 6.38` (+11.4%) | `0.002 → 0.037` | `0.096 →` **`0.088`** | `0.26 → 0.28%` | `86.39 →` **`84.63G`** (**−2.0%**) | `243 / 429` | `15 → 15` | **4096 KB** |
| `django_template` | `1.633 → 1.546` (−5.3%) | `5.03 →` **`4.77`** (−5%) | `27.88 →` **`26.16`** (**−6.2%**) | `0.177 →` **`0.104`** | `0.256 → 0.312` | `1.82 → 2.35%` | `4.18 →` **`3.39G`** (−18.9%*) | `739 / 1314` | `65 → 65` | **4096 KB** |
| `dulwich_log` | `1.245 → 1.213` (−2.6%) | `6.32 → 6.54` | `31.50 →` **`30.59`** (**−2.9%**) | `0.554 →` **`0.415`** | `0.401 →` **`0.396`** | `3.03 → 3.10%` | `2.21 → 2.22G` | `421 / 712` | `63 → 63` | **4096 KB** |
| `sqlalchemy_declarative` | `1.306 → 1.280` (−2.0%) | `5.88 →` **`5.72`** (−3%) | `26.43 →` **`25.96`** (**−1.8%**) | `0.230 →` **`0.218`** | `0.577 →` **`0.573`** | `3.64 → 3.67%` | `5.29 → 5.39G` (+1.8%) | `2095 / 3691` | `234 →` **`382`** | **4096 KB** |
| `sympy_expand` | `1.620 → 1.595` (−1.5%) | `6.14 →` **`6.13`** | `22.20 →` **`21.65`** (**−2.5%**) | `0.102 → 0.175` | `0.236 →` **`0.234`** | `1.45 → 1.48%` | `18.63 → 18.68G` | `1306 / 2333` | `133 → 133` | **4096 KB** |
| `tomli_loads` | `2.342 →` **`2.342`** (+0.0%) | `4.19 → 4.62` | `15.40 →` **`13.50`** (**−12.3%**) | `0.026 →` **`0.009`** | `0.107 → 0.125` | `0.37 → 0.37%` | `31.87 →` **`31.16G`** (**−2.2%**) | `355 / 613` | `32 → 32` | **4096 KB** |
| `mako` | `2.158 → 2.146` (−0.6%) | `1.16 → 1.20` | `10.71 → 11.00` (+2.7%) | `0.038 → 0.046` | `0.123 →` **`0.120`** | `1.28 → 1.34%` | `2.78 →` **`2.76G`** (−0.8%) | `568 / 978` | `31 → 32` | **4096 KB** |
| *`networkx_k_core`* | `0.914 → 0.913` (−0.1%) | `3.96 → 4.27` | `20.31 →` **`19.32`** (**−4.9%**) | `0.024 →` **`0.013`** | `2.006 → 2.112` | `0.82 → 0.84%` | `46.85 →` **`46.24G`** (**−1.3%**) | `708 / 1330` | `71 → 71` | **4096 KB** |
| *`hexiom` (`TRACE=on`)* | `1.736 →` **`1.739`** (+0.2%) | `2.24 → 2.36` | `16.25 →` **`16.05`** (**−1.2%**) | `0.054 → 0.060` | `0.200 →` **`0.180`** | `2.44 → 2.55%` | `1.25 → 1.25G` | `418 / 716` | `27 → 27` | **4096 KB** |
| *`hexiom` (`TRACE=off`)* | `1.825 → 1.773` (−2.8%) | `2.02 → 2.09` | `14.22 →` **`13.92`** (**−2.1%**) | `0.060 → 0.064` | `0.159 → 0.164` | `2.44 →` **`2.43%`** | `1.18 →` **`1.17G`** (−1.1%) | `418 / 716` | `27 → 27` | **4096 KB** |

*\*`django_template` calibrated fewer inner loops in `perf stat` (`min_time=0.1` boundary), reducing `instructions:u` by 18.9% and amplifying startup compile share in its IPC/branch counters.*

**Key Hardware Takeaways:**
- **Track 6C `weakref64` (`80B → 64B` 4-attr instances) delivered broad L1d cache wins:** **L1d MPKI fell on 10 of 13 runs** (`tomli −12.3%`, `django −6.2%`, `docutils −5.7%`, `networkx −4.9%`, `dulwich −2.9%`, `sympy −2.5%`, `sqlalchemy −1.8%`) and dTLB MPKI fell on 8 of 13 runs.
- **Track 6B 2 MB Hot-Only Code Budget unlocked huge coverage on big apps while keeping THP intact:** `docutils` expanded `236 → 390` compiled codes (`hot 2696 → 4115 KB`, `tot 4755 → 7380 KB`, **6,144 KB = 3 × 2 MiB THP**), `sqlalchemy_declarative` expanded `234 → 382` codes (`hot 1646 → 2095 KB`, `4,096 KB` THP), and `L1i MPKI` STILL fell on both (`docutils 5.07 → 4.98`, `sqlalchemy 5.88 → 5.72`, `sqlglot 4.38 → 4.05`, `django 5.03 → 4.77`).
- **IPC edged down `−0.4%` to `−3.0%` on 9/10 apps** alongside a slight `+0.02` to `+0.14 pp` branch-miss uptick: higher compile share (`+1.50 pp`) and inline `frame.Allocate`/resume dispatch (`call_dispatch_tstate` `+3.36 pp` inside `JIT-M`) shifted more indirect/branchy dispatch work into the profile.

---

## 4. Inlining Census (`-X method_dump=cfg/inline`, 8 Apps)

| Group / App | Compiles (`I5 → I6`) | Inlined / Total Py Calls (`I5 → I6`) | Inlined % (`I5 → I6`) | Multi-Ret Inlines (New!) | Poly Inlines (`I5→I6`) | Remaining `Call.Exact` | Remaining `Call.BoundExact` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `django_template` | `64 → 64` | `75/398 →` **`91/414`** | `18.84% →` **`21.98%`** | **23** | `1` | — | — |
| `sqlalchemy_declarative` | `166 → 167` | `113/720 →` **`131/740`** | `15.69% →` **`17.70%`** | **30** | `5` | — | — |
| `dulwich_log` | `65 → 65` | `43/218 →` **`51/226`** | `19.72% →` **`22.57%`** | **14** | `0` | — | — |
| `sqlglot_optimize` | `100 → 108` | `62/334 →` **`67/361`** | `18.56% → 18.56%` | **14** | `0` | — | — |
| `docutils` | `332 →` **`554`** | `178/1299 →` **`283/2006`** | `13.70% →` **`14.11%`** | **46** | `7` | — | — |
| `sympy_expand` | `153 → 153` | `57/503 →` **`64/510`** | `11.33% →` **`12.55%`** | **15** | `2` | — | — |
| `pprint_pformat` | `17 → 17` | `17/96 →` **`18/97`** | `17.71% →` **`18.56%`** | **5** | `0` | — | — |
| `argparse_many_optionals` | `53 → 54` | `27/177 →` **`28/180`** | `15.25% →` **`15.56%`** | **7** | `0` | — | — |
| **Stage 6 6-App Total** | | `528/3472 →` **`687/4257`** (**+30.1%**) | `15.21% →` **`16.14%`** | **142** | `12 → 15` | `990 → 1298` | `336 → 336` |
| **All 8-App Total** | | `572/3745 →` **`733/4534`** (**+28.1%**) | `15.27% →` **`16.17%`** | **154** | `12 → 15` | `1085 → 1395` | `362 → 362` |

- **Track 6A multi-return inlining fired `154` times across all 8 apps** (`446` depth-1, `287` depth-2), lifting fixed-compile-count apps by `+1.2` to `+3.1 pp` (`django 22.0%`, `dulwich 22.6%`, `sqlalchemy 17.7%`).
- **Yet `83.8%` of Python calls (`3,801 / 4,534`) STILL remain out-of-line**, dominated by **`Call.Exact` (`1,395`) + `Call.BoundExact` (`362`) = `1,757` direct monomorphic calls** (`38.8%` of all calls!), followed by `Call.Generic` (`488`), `Call.PyGeneral` (`267`), `Call.BoundMethod2` (`206`), `Call.BuiltinFast` (`130`), `Call.BuiltinClass` (`103`), and `CallKw.Plan` (`102`).

---

## 5. Post-Iter-6 `perf record -F 997 -e cycles:u` Cycle Buckets & Top 25 Non-Irreducible C Symbols

### 5.1 Per-App Cycle Profile (Iter 6, `TRACE=on`) & Evolution (Stage 6 → Iter 4 → Iter 5 → Iter 6)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | **`ir_tail_*` (`I5 → I6`)** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | 12.9% | 1.0% | **13.9%** | **8.0%** | **17.3%** | 23.8% | 13.7% | 11.7%† | 12.1% | `10.80% →` **`7.59%`** (**−3.21**) |
| `mako`* | 20.4%* | 0.2%* | **20.6%** | 0.7% | **4.2%** | **43.5%** | 12.2% | 7.3% | 11.5% | `1.22% →` **`0.67%`** (−0.55) |
| `django_template` | 14.6% | 3.6% | 18.2% | **3.8%** | 16.2% | **17.3%** | **13.2%** | 12.2%† | 18.9% | `3.55% →` **`3.37%`** (−0.18) |
| `dulwich_log` | 19.9% | 0.3% | 20.1% | 3.4% | 13.2% | **24.5%** | **14.3%** | 8.2%† | 16.4% | `3.44% → 4.24%` (+0.80) |
| `tomli_loads` | **32.5%** | 5.6% | **38.0%** | **2.6%** | 7.0% | **27.7%** | 13.8% | 2.7% | **8.1%** | `0.46% →` **`0.34%`** (−0.12) |
| `sympy_expand` | 14.9% | 3.0% | 17.9% | 11.7% | 16.7% | 23.8% | **12.4%** | 5.2% | **11.9%** | `2.71% → 3.00%` (+0.29) |
| `docutils` | **15.3%** | 1.2% | **16.5%** | 11.1% | **13.9%** | **29.2%** | **14.9%** | 5.2%† | 10.4% | `9.60% →` **`6.12%`** (**−3.48**) |
| `sqlglot_optimize` | **17.4%** | 0.4% | **17.8%** | **4.6%** | **12.7%** | 21.3% | **14.6%** | 14.2%† | 14.7% | `12.08% →` **`4.64%`** (**−7.44**) |
| `argparse_many_optionals`‡ | 1.3% | 0.0% | 1.3% | 3.6% | 19.0% | 13.6% | **9.3%** | 31.4%† | **21.8%** | `6.66% → 15.27%`‡ |
| `pprint_pformat` | 26.7% | 0.0% | 26.7% | **5.1%** | 16.7% | 32.6% | 11.6% | 0.6% | 7.0% | `7.48% → 7.90%` (+0.42) |
| **Iter 6 10-APP MEAN** | **17.57%** | **1.53%** | **19.10%** | **5.46%** | **13.69%** | **25.75%** | **13.00%** | **9.86%**† | **13.28%** | **5.31%** |
| *Iter 5 10-APP MEAN* | *16.02%* | *2.58%* | *18.59%* | *5.43%* | *14.21%* | *26.47%* | *13.36%* | *8.35%* | *13.79%* | *5.80%* |
| *Iter 4 10-APP MEAN* | *16.62%* | *3.25%* | *19.87%* | *5.72%* | *14.04%* | *28.49%* | *14.69%* | *6.13%* | *11.17%* | *5.00%* |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (I6 − I5, 10-app)** | **+1.56 pp** | −1.05 pp | **+0.51 pp** | +0.03 pp | **−0.52 pp** | **−0.73 pp** | **−0.36 pp** | **+1.50 pp**† | **−0.51 pp** | **−0.49 pp** |
| **Iter 6 9-APP MEAN (excl. `argparse`)** | **19.39%** | **1.70%** | **21.09%** | **5.66%** | **13.10%** | **27.09%** | **13.41%** | **7.47%**† | **12.34%** | **4.21%** |
| *Iter 5 9-APP MEAN (excl. `argparse`)* | *17.61%* | *2.82%* | *20.43%* | *5.84%* | *14.10%* | *27.98%* | *13.55%* | *6.26%* | *12.07%* | *5.70%* |
| **Delta (I6 − I5, 9-app)** | **+1.78 pp** | −1.12 pp | **+0.66 pp** | **−0.18 pp** | **−1.00 pp** | **−0.89 pp** | **−0.14 pp** | **+1.21 pp**† | +0.27 pp | **−1.49 pp** |
| *Extra: `networkx_k_core`* | *15.2%* | *2.5%* | *17.7%* | *3.6%* | *2.5%* | *54.1%* | *15.7%* | *0.9%* | *6.1%* | *0.84% → **0.78%*** |
| *Extra: `hexiom` (`TRACE=on`)* | *15.2%* | *4.1%* | *19.3%* | *1.0%* | *16.2%* | *16.8%* | *5.2%* | *19.4%* | *22.1%* | *4.08% → 7.15%* |
| *Extra: `hexiom` (`TRACE=off`)* | *23.8%* | *0.0%* | *23.8%* | *0.3%* | *15.9%* | *15.5%* | *6.3%* | *20.0%* | *18.3%* | *6.60% → 6.05%* |

*\*`mako` executed the exact same 5 active trace trees (`2.51M` iterations each, `on/off = 0.921×`); the `JIT-T → JIT-M` shift on `mako` is a `perf.map` symbol-attribution shift while `JIT Tot` rose cleanly `18.7% → 20.6%` as `Cont/Op` fell `−6.1 pp`. †`Compile` rose across 9/10 apps under Track 6B's 2 MB hot-only budget + Track 6A's multi-return inlining. ‡`argparse_many_optionals` is startup/compile-dominated (`261` samples).*

- **`Cont/Op` Decomposition (10-App Mean):** Irreducible C-kernel floor = **`8.62%`** (`8.97%` in I5; **`9.17%`** incl. `unicode_join_values_ascii_fast` `0.55%`); Avoidable `Cont/Op` = **`17.12%`** (`17.50%` in I5: `dict_hash_lookup` `5.18%`, `str_vm_ops` `3.34%` down `−0.17 pp`, `list_tuple_deque` `3.07%` down `−0.12 pp`, `vm_op_dispatch` `2.80%`, `type_isinstance` `1.11%`, `set_hash_lookup` `0.74%` down `−0.08 pp`, `other_cont_vm` `0.69%` down `−0.21 pp`, `int_float_ops` `0.21%`).

### 5.2 Top 25 Non-Irreducible C Symbols (10-App Mean `% cycles:u`)

*(Excluding irreducible C kernels: `replace` `1.16%`, `unicode_replace` `0.91%`, `sre_ucs1_match` `0.72%`, `_PyLong_ValueRepr` `0.36%`.)*

| Rank | Symbol | Bucket | **Iter 6** | Iter 5 | Delta (I6−I5) | Apps ≥0.1% | Peak App & Notes |
| ---: | --- | --- | ---: | ---: | ---: | ---: | --- |
| 1 | **`tuple_dealloc`** | `Mem/GC` | **1.22%** | 1.02% | +0.20 pp | 10 | **`2.25%` `tomli_loads`** (#1 non-irred C symbol; un-sunk tuple returns) |
| 2 | **`mi_heap_malloc`** | `Mem/GC` | **1.04%** | 0.87% | +0.17 pp | 9 | `2.13%` `sqlglot` (`64.8%` on freelist pop `add [rax+0x20], 1`) |
| 3 | **`mi_free_ex`** | `Mem/GC` | **1.01%** | 0.92% | +0.09 pp | 10 | `1.40%` `mako` (`47.4%` on `cmp byte [rdi+0xe], 0`) |
| 4 | **`mj_dom_build`** | `Compile` | **0.67%** | 0.48% | **+0.19 pp** | 9 | **`2.12%` `argparse`** (#1 compile hotspot; 5 KB stack + 7 zone allocs!) |
| 5 | **`_PyObject_MiMalloc`** | `Mem/GC` | **0.66%** | 0.80% | **−0.14 pp** | 8 | `1.92%` `dulwich` (down **−18%** via Track 6C TLS cleanup!) |
| 6 | **`mj_compute_tpl_liveness`** | `Compile` | **0.63%** | 0.62% | +0.00 pp | 8 | **`2.74%` `argparse`** (`46.6%` in backward block scan) |
| 7 | **`_Py_dict_lookup`** | `Cont/Op` | **0.62%** | 0.44% | +0.18 pp | 9 | `1.40%` `sympy` (absorbed traffic from `dict_lookup_general` `0.54→0.25%`) |
| 8 | **`_PyObject_GenericGetAttrValue`** | `Attr` | **0.62%** | 0.95% | **−0.33 pp** | 7 | `1.79%` `docutils` (down **−35%** via Track 6C!) |
| 9 | **`_PyEval_VectorValue`** | `Calls` | **0.58%** | 0.54% | +0.04 pp | 8 | `1.31%` `sympy` (C-to-Python vectorcall bridge) |
| 10 | **`_PyIR_Assemble`** | `Compile` | **0.58%** | 0.54% | +0.04 pp | 8 | `1.82%` `argparse` (more compiled methods under 2 MB hot-only) |
| 11 | **`_PyGC_VisitDecref`** | `Mem/GC` | **0.56%** | 0.43% | +0.14 pp | 9 | `1.70%` `argparse`, `3.62%` `networkx` |
| 12 | **`_PyType_LookupValueAndVersion`** | `Attr` | **0.56%** | 0.39% | +0.17 pp | 9 | `1.31%` `sympy` (`38.3%` L1 probe + `40.6%` `INCREF`) |
| 13 | **`unicode_join_values_ascii_fast`** | `Cont/Op` | **0.55%** | 0.75% | **−0.20 pp** | 5 | **`3.87%` `mako`** (down **−32%** on `mako` via Track 6D `<=16B` inline copy!) |
| 14 | **`PyUnicode_New.part.0`** | `Mem/GC` | **0.53%** | 0.52% | +0.01 pp | 7 | `2.52%` `mako` (`11.1%` still checking tracemalloc global!) |
| 15 | **`list_dealloc`** | `Mem/GC` | **0.51%** | 0.53% | −0.01 pp | 9 | `0.95%` `docutils` (`34.5%` in element decref loop) |
| 16 | **`ir_tail_Return_Empty`** | `Calls` | **0.51%** | 0.66% | **−0.15 pp** | 8 | `2.41%` `argparse` (down **−23%** via 2 MB hot-only budget!) |
| 17 | **`_Py_type_getattro_impl`** | `Attr` | **0.47%** | 0.49% | −0.03 pp | 5 | `1.96%` `pprint_pformat` (`22.6%` L1 probe after Bloom check) |
| 18 | **`call_bind_simple`** | `Calls` | **0.46%** | 0.39% | +0.07 pp | 8 | `1.67%` `django_template` (out-of-line Python call binder) |
| 19 | **`_PyRop_CallNative`** | `Calls` | **0.46%** | 0.41% | +0.05 pp | 9 | `1.19%` `sqlalchemy` (C/method call wrapper) |
| 20 | **`dict_get_value_status`** | `Cont/Op` | **0.43%** | NEW | NEW | 9 | `1.16%` `sympy` (replaced `_PyDict_GetValue` `0.30→0.03%` + `unicodekeys_lookup_unicode` `0.70→0.08%`) |
| 21 | **`generic_getattr_value`** | `Attr` | **0.43%** | 0.39% | +0.04 pp | 6 | `1.43%` `sympy` (`50.5%` on L1 cache tag load) |
| 22 | **`_PyCfg_LowerCode`** | `Compile` | **0.42%** | 0.37% | +0.05 pp | 7 | `1.91%` `argparse` |
| 23 | **`_PyMethodJit_EmitMethod`** | `Compile` | **0.41%** | 0.38% | +0.03 pp | 9 | `1.17%` `argparse` |
| 24 | **`generic_getattr_value_slow`** | `Attr` | **0.39%** | 0.32% | +0.07 pp | 7 | `1.21%` `sympy` (`20.0%` descriptor check + `PyDescr_IsData` call) |
| 25 | **`compact_op`** | `Other` (Comp) | **0.39%** | 0.42% | −0.03 pp | 8 | `1.12%` `django` (paired with `_PyRegCfg_Compact` `0.39%`, UP `+0.14 pp`) |

*Notable Iteration 6 Eliminations (outside Top 25): `unicodekeys_lookup_unicode` **`0.70% → 0.08%` (−89%)**, `_PyDict_GetValue` **`0.30% → 0.03%` (−90%)**, `dict_lookup_general` **`0.54% → 0.25%` (−54%)**, `_PyRop_UnicodeAsciiChar` **`0.42% → 0.26%` (−38%, `4.21% → 2.59%` on `tomli_loads`)**, `ir_tail_Call_Exact` **`0.48% → 0.34%` (−30%)**, `call_bind_tuple` **`0.34% → 0.20%` (−41%)**, `_PyType_AllocNoTrack` **`0.25% → 0.14%` (−44%)**, `_PyMem_MiMalloc` **`0.35% → 0.24%` (−31%)**, `unicode_dealloc` **`0.42% → 0.36%` (−16%)**.*

---

## 6. Top 5 Evidence-Backed Iteration 7 Levers (Path from `0.750×` → `0.50×`)

See [`annotated_asm.md`](annotated_asm.md) for full x86-64 disassembly of every hotspot below.

| Rank | Iteration 7 Lever | Assembly / Profile Evidence | Target Share | Est. 16-App Wall Impact |
| ---: | --- | --- | ---: | ---: |
| **1** | **Direct Native JIT-to-JIT C-Stack `call`/`ret` ABI + 2-Reg Tuple-Return Unpacking** | Still **`83.8%` of Python calls (`3,801/4,534`, incl. `1,757` monomorphic `Call.Exact`/`BoundExact`)** cross the continuation-table ABI (`Calls` `13.69%` + `JIT-M` call dispatch/header `1.47%`; `PrettyPrinter.format` `11.1%`, `dulwich::_parse_message` `8.2%`, `hexiom::constraint_pass` `6.7%`, `call_bind_simple` `0.46%`, `_PyEval_VectorValue` `0.58%`, `_PyRop_RetireFixed` `0.38%`), AND **`tuple_dealloc` is `#1` non-irred C symbol (`1.22%`, `2.25%` `tomli` + `_PyRop_TupleTrack` `1.33%`)** because 2-tuple returns `(pos, val)` cannot be sunk across non-inlined calls. | **`16.38%`** | **−6% to −9%** |
| **2** | **Two-Tier Method JIT (Fast Baseline Tier-1 → Hot Optimizing Tier-2) + `mj_dom_build` / `mj_compute_tpl_liveness` Diet** | **`Compile` rose `+1.50 pp` to `9.86%` (9-app `7.47%`)**, burning `14.2%` `sqlglot`, `12.2%` `django`, `11.7%` `sqlalchemy`, `8.2%` `dulwich`, `31.4%` `argparse`, `19.4%` `hexiom`! `mj_dom_build` (`0.67%`, #4 non-irred!) STILL allocates a 5 KB stack frame (`sub rsp, 0x13f8`), zeroes `0x2e0` bytes, and executes 7 `_PyJitZone_Alloc` calls; paired with `mj_compute_tpl_liveness` (`0.63%`), `_PyIR_Assemble` (`0.58%`), `_PyCfg_LowerCode` (`0.42%`), `_PyMethodJit_EmitMethod` (`0.41%`), `_PyRegCfg_Compact` (`0.39%`), `compact_op` (`0.39%`). Skipping dom/liveness/multi-ret-inline on Tier-1 cold methods eliminates the compile drag! | **`~10.3%`** (`Compile` + `compact_op`) | **−4% to −6%** |
| **3** | **Inline Polymorphic Attr PIC (2–4 Way) + Inline `type` Attr Cache + `PyDescr_IsData` Bit Check** | `Attr` remains **`5.46%`** (`11.7%` `sympy`, `11.1%` `docutils`, `8.0%` `sqlalchemy`): `_PyObject_GenericGetAttrValue` (`0.62%`, `38.2%` L1 probe), `_PyType_LookupValueAndVersion` (`0.56%`, `38.3%` L1 probe + `40.6%` `INCREF`), `_Py_type_getattro_impl` (`0.47%`, `1.96%` `pprint`), `generic_getattr_value` (`0.43%`, `50.5%` L1 probe), `generic_getattr_value_slow` (`0.39%`, calls `PyDescr_IsData`), `generic_getattr_value_nonfast_entry` (`0.37%`). Inline 2–4 entry PIC in `JIT-M` (`docutils::RSTState.runtime_init` `11.3%`, `dulwich::_CommitTimeQueue._push` `14.4%`, `sqlglot::Generator.sql` `18.0%`) bypasses global TLS cache hashing. | **`~7.0%`** (`Attr` + JIT-M attr guards) | **−2.5% to −4%** |
| **4** | **Inline `r12`-Direct `mi_heap_malloc` / `mi_free_ex` Fast Path + `PyUnicode_New` Tracemalloc-Free Fast Path + Cross-Inline PEA** | Top C alloc/free functions (`mi_heap_malloc` `1.04%`, `mi_free_ex` `1.01%`, `_PyObject_MiMalloc` `0.66%`, `PyUnicode_New.part.0` `0.53%`, `list_dealloc` `0.51%`, `unicode_dealloc` `0.36%`) burn **`4.11%`** (plus `tuple_dealloc` `1.22%`): `mi_heap_malloc` spends `64.8%` on a single 6-insn freelist pop (`[rdi+size_class*8+0x100]`), `PyUnicode_New.part.0` still burns `11.1%` checking the global tracemalloc pointer, and `list_dealloc` burns `34.5%` in element decref. Inlining the 6-insn `r12->mi_heap` fast pop directly into JIT-M allocation sites cuts C call + TLS overhead completely. | **`~5.3%`** (`Mem/GC` hot slice) | **−2.5% to −4%** |
| **5** | **Container/String/List Fast Paths (`list_remove` Identity-First, `DICT_KEYS_UNICODE` Skip `PyValue_FromObjectBorrow`, Inline `EqualStrings` & `dict_get`) + Trace-JIT Mean-Trip-Count Gate** | **`list_remove` (`7.00%` `networkx`)** burns **`76.7%`** on `INCREF`/`DECREF` RFO misses before checking `item == target`! **`PyValue_FromObjectBorrow` (`3.91%` `networkx`)** burns **`98.8%`** on `ob_type` cache misses for known-`PyUnicode` dict keys! **`_PyRop_EqualStrings` (`3.44%` `tomli`) + `_PyRop_UnicodeAsciiChar` (`2.59%` `tomli`)** remain top `tomli` C symbols; **`hexiom` (`on/off=1.051×`)**, **`logging_silent` (`1.202×`)**, and **`comprehensions` (`1.112×`)** still suffer short-trip trace exits (`constraint_pass`: `75–89%` exit/iter = `1.13–1.33` iters/entry). | **`~8.5%`** (avoidable `dict`/`str`/`list` + trace thrash) | **−2.5% to −4%** |

**Combined Iteration 7 Projection:** **`0.750× → ~0.55–0.60×`** (with Core 8 approaching **`~0.50–0.54×`**!).
