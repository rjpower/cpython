# Iteration 7 (`8887ec8c485`) Post-Landing Benchmark & Perf/Asm Evaluation

**Candidate Binary:** `tj95-release` @ `8887ec8c485` (`pyjit-golden-20261208-iter7-twotier-pea2-regalloc-pic-trace`)  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), archived Iter 6 (`a1598f9c803` in `pyjit/results/iter6_16app_eval/`), Iter 5 (`8bec85b9eb5`), Iter 4 (`282245fc07b`), Iter 3 (`8181b7b66f6`), Iter 2 (`737b5c82e7d`), Iter 1 (`7ccbe7f3868`), and Stage 6 (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`).  
**Methodology:** Quiet CPU 15 inside `bench.slice` (`bench-run.sh` wrapping outer driver so all children inherit `bench.slice` without stripping `PYTHON_TRACE`/`PYTHONPATH`, gated on `<15%` host CPU via `/proc/stat`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact Stage 6 / Iter 1–6 schedules (`Core 8`: 3 rounds, `Other 8`: 2 rounds, `29 Kernels`: 2 rounds × 5 runs, per-benchmark `timeout=90`); non-multiplexed 2-pass `perf stat` across 10 canonical apps + `networkx_k_core` + `hexiom` (`TRACE=on`/`off`) + `-X method_dump=summary` Tier-1/Tier-2/PEA counts; `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) using the exact Stage 6 / Iter 1–6 calibrated symbol bucketizer; live JIT-M x86-64 disassembly (64B `_PyInterpreterFrame`); `-X method_dump=cfg/inline` inlining & PEA census; `perf annotate -M intel` on top 25 non-irreducible C hotspots + `networkx_k_core`/`tomli_loads`/`docutils`/`sqlalchemy_declarative`/`sympy_expand` hotspots + live JIT-M windows.  
**Artifacts:** `apps_16.json`, `kernels_29.json`, `perf_stat.json`, `perf_buckets.json`, `cont_decomposition.json`, `jitm_patterns.json`, `inlining_census.json`, `hot_annotates.txt`, `annotated_asm.md`.

---

## Executive Headline

1. **16-App Real-World Suite Breaks Below `0.75×` to `0.747×` (`1.34×` Faster Than CPython; Core 8 Drops −1.5% to `0.676×` / `1.48×` Faster; `networkx_k_core` Plunges −10.7%!) — Held Back by Two Fixable Regressions:**
   - **ALL 16 apps (`TRACE=on`):** **`0.7469×`** across the 14 baseline-comparable apps (**−0.49% base-norm / −0.20% raw vs Iter 6 `0.7505×`**, **−17.55% cumulative vs Stage 6 `0.906×`**); **`0.7587×`** vs `golden87` across all 16 apps (**−0.61% G87-norm vs Iter 6**). `TRACE=off` is **`0.7448×`** (`on/off = 1.003×`).
   - **8 Core apps:** **`0.6759×`** (**`1.48×` faster than CPython**, **−1.51% base-norm vs Iter 6 `0.686×`**; `TRACE=off` **`0.6743×`**!). New all-time bests: **`tomli_loads` `0.430×` (`2.33×` faster, −4.3% instructions!)**, **`mako` `0.533×` (`1.88×` faster)**, **`django_template` `0.703×` (−3.9% base-norm)**, **`html5lib` `0.734×` (−2.7% base-norm)**, **`sympy_expand` `0.939×` (−1.4%)**, **`hexiom` `TRACE=off` −3.72% (`3.94 → 3.80 ms`)** — offset by **`sqlalchemy_declarative` +8.7% (`114.5 → 124.5 ms`)** and **`hexiom` `TRACE=on` +2.8% (`on/off = 1.122×`)**.
   - **Other 8 apps:** **`0.8253×`** vs baseline (**`0.7788×`** vs `golden87`, **−1.44% raw / −1.78% G87-norm vs Iter 6**). Massive wins: **`networkx_k_core` plunged −10.68% raw / −12.17% G87-norm (`0.962× → 0.845×`, −5.7% insns!)**, **`bpe_tokeniser` plunged −4.75% (`0.902× → 0.860×`)**, **`chameleon` −2.56% (`0.847× → 0.827×`)**, **`docutils` −2.04% (`0.998× → 0.984×`, `TRACE=off` `0.967×`!)** — offset by **`sqlglot_optimize` +5.6% (`0.751× → 0.790×`)** and **`argparse_many_optionals` +5.4% (`1.080× → 1.164×`)**.
2. **29 Canonical Kernels Regressed `+1.86%` to `0.483×` SOLELY Due to a Single Mode-1 Partial-Inlining Bug on `deepcopy*` (`+53.7%` / `+15.9%` / `+10.4%`); All Other 26 Kernels Improved `−0.55%` Base-Norm / `−1.01%` Raw!**
   - **All 29 Kernels (`TRACE=on`):** **`0.4826×`** (`+1.86%` base-norm vs Iter 6 `0.4738×`; 28 excl. `unpack_sequence` **`0.5710×`**, `+2.05%`).
   - **26 Kernels (excl. 3 `deepcopy*`):** **`0.4502×`** (**−0.55% base-norm / −1.01% raw vs Iter 6 `0.4527×`**, `25 excl. unpack+deepcopy` **`0.5421×`**, **−0.44% base-norm / −0.95% raw**). Standouts: **`chaos` −6.5% (`0.466× → 0.436×`)**, **`richards` −6.4% (`0.257× → 0.241×` = `4.15×` faster!)**, `go` −3.8%, `xml_etree_process` −3.6%, `json_loads` −3.5%, `unpack_sequence` −3.3%, `fannkuch` −3.0%, `comprehensions` −3.0%, `xml_etree_generate` −2.2%.
   - **Root Cause Found (`deepcopy_memo` +53.7%, `deepcopy` +15.9%, `deepcopy_reduce` +10.4%):** Track 7B's Mode-1 builtin-call partial inliner inlined `copy.deepcopy`'s 9-word memo-hit fast path (`id(x)` + `memo.get(d, _nil)`) into `_deepcopy_list`/`_deepcopy_tuple`/`_deepcopy_dict`. On every memo miss (the common case!), it calls `_PyMethodJit_MaterializeInlined` → **`materialize_one_frame` (`20.82%` of total cycles!)** and bails out to the **`ir_tail_*` interpreter (`~25%+` of cycles)** for the remaining 86 words of `deepcopy`!
3. **Full Trajectory (`Stage 6 → Iteration 7`, Geomean vs Upstream CPython, Lower is Faster):**

| Suite | `S6` (`b4b7656`) | `I1` (`7ccbe7f`) | `I2` (`737b5c8`) | `I3` (`8181b7b`) | `I4` (`282245f`) | `I5` (`8bec85b`) | `I6` (`a1598f9`) | **`I7` (`8887ec8`)** | Cumul. vs `S6` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Core 8 Apps (7 base)** | 0.818× | 0.785× | 0.764× | 0.743× | 0.714× | 0.689× | 0.686× | **0.676×** | **−17.4%** |
| **Other 8 Apps (7 base)** | 1.003× | 0.952× | 0.911× | 0.875× | 0.844× | 0.841× | 0.821× | **0.825×** | **−17.7%** |
| **ALL 16 Apps (14 base)** | 0.906× | 0.864× | 0.834× | 0.806× | 0.776× | 0.761× | 0.7505× | **0.7469×** | **−17.5%** |
| **29 Canonical Kernels** | 0.525× | 0.511× | 0.516× | 0.495× | 0.480× | 0.480× | 0.474× | **0.483×** *(0.450× excl. dc)* | **−8.0%** |
| **28 Kernels (excl. `unpack`)** | 0.623× | 0.606× | 0.613× | 0.586× | 0.568× | 0.568× | 0.560× | **0.571×** *(0.542× excl. dc)* | **−8.3%** |

4. **Per-Track Iteration 7 Verification (Tracks 7A–7D Directly in Hardware & `perf`):**
   - **Track 7A (Two-Tier Method JIT + `tpl_liveness` / `mj_dom_build` Diet `e2945f46892`, `2e8e9d7fb8a`):**
     - *Wins verified:* `Compile` 10-app mean plunged **`−1.89 pp` (`9.86% → 7.97%`)**, led by `mj_compute_tpl_liveness` → `_PyMethodJit_ComputeTplLiveness` **−79% (`0.63% → 0.13%`)**, `mj_dom_build` **−49% (`0.67% → 0.34%`)**, `_PyCfg_LowerCode` **−40% (`0.42% → 0.25%`)**, and `_PyRegCfg_Compact` **−41% (`0.39% → 0.23%`)**; L1i MPKI fell on **10 of 13 runs** (`django −8.4%`, `argparse −8.6%`, `hexiom −10.2%`, `networkx −5.6%`, `docutils −3.4%`).
     - *Defects exposed:* `67%` (`586/873`) of Tier-1 methods double-compile to Tier-2 (`argparse` compiles surged `46→159` = `+5.4%` wall; `sqlglot` compiles `171→256`, `Compile 14.2%→15.8%`, `+5.6%` wall), while **`tier2_promote=2048` leaves ~80 warm methods stuck at Tier-1** on `sqlalchemy_declarative` (`180` T1 / `100` T2 vs `382` T2 in Iter 6 → `ir_tail_*` jumped **`7.59% → 9.64%`**, `Calls 17.3% → 19.0%`, wall **`+8.7%`**!).
   - **Track 7B (Mode-1 Inlining + PEA Phase 2 + Carry v2 / Loop Pinning + 2-Way Attr PIC + `r12` Freelist/`mi_heap` Pop `2e8e9d7fb8a`, `1a3b8d89ca2`, `8887ec8c485`):**
     - *Wins verified:* Carry v2 + loop pinning + PIC pushed **`chaos` −6.5%**, **`richards` −6.4%**, **`bpe_tokeniser` −4.8%**, **`hexiom` `TRACE=off` −3.7%** (`IPC 1.773 → 1.894`, `br 2.43% → 2.08%`), **`django` −3.9%**, **`html5lib` −2.7%**, **`docutils` −2.0%**; 2-way PIC cut `_PyObject_GenericGetAttrValue` **−26%** (`0.62% → 0.46%`, `1.79% → 1.13%` on `docutils`), `_PyType_LookupValueAndVersion` **−34%** (`0.56% → 0.37%`), `generic_getattr_value` **−23%**; `r12` alloc fast path cut `_PyObject_MiMalloc` **−12%** (`0.66% → 0.58%`) and `sqlglot`'s `mi_heap_malloc` **−44%** (`2.13% → 1.19%`); `JIT-M` `obj_heap_mem` fell `−2.91 pp` and `rc_own_dup_close` fell `−3.47 pp`.
     - *Gaps exposed:* (1) Mode-1 partial-body inlining caused the `deepcopy*` `+54%`/`+16%`/`+10%` `materialize_one_frame` storm; (2) **PEA Phase 2 sunk only `12` sites across all 8 census apps** (`10` `docutils`, `2` `dulwich`, **`0` on the other 6 apps**, leaving `tuple_dealloc` at `#1` non-irred C symbol `1.13%`!); (3) `live memory_in_use` grew `+13%` to `+50%` on `sqlglot`/`dulwich`/`tomli`/`pprint`/`argparse` from inline PIC + `r12` alloc codegen.
   - **Track 7C (Container Fast Paths + Devirtualized GC + `PyUnicode_New` Split + Inline `tp_descr_set` `937afaa9a83`):**
     - *Clean sweep!* **`networkx_k_core` plunged −10.68% raw / −12.17% G87-norm (`0.962× → 0.845×`, −5.7% instructions!)**: `PyValue_FromObjectBorrow` dropped **`3.91% → 0.00%` (−100%)**, `_PyGC_VisitDecref` dropped **`3.62% → 0.00%` on `networkx` (`0.56% → 0.20%` 10-app, −64%)**, `list_remove` dropped **`7.00% → 5.26%` (−25%)** with its `76.7%` RFO stall completely eliminated! Across 10 apps, `PyUnicode_New.part.0` plunged **`−62%` (`0.53% → 0.20%`, +`0.08%` `unicode_new_slow`)**, `tuple_dealloc` trimmed `1.22% → 1.13%`, `generic_getattr_value_slow` trimmed `0.39% → 0.34%`.
   - **Track 7D (Trace-JIT Inline String Ops + Mean-Trip Gate `e831486acca`):**
     - *Inline strings = total victory:* **`_PyRop_EqualStrings` (`0.34% → 0.00%`, `3.44% → 0.00%` on `tomli`)** and **`_PyRop_UnicodeAsciiChar` (`0.26% → 0.00%`, `2.59% → 0.00%` on `tomli`)** dropped to **literal `0.00%`**, slashing `tomli_loads` instructions **`−4.3%` (`31.16G → 29.83G`)**, `L1d MPKI` **`−7.4%`**, `dTLB MPKI` **`−30.4%`**, and pushing `tomli_loads` to **`0.430×` (`2.33×` faster)**! `comprehensions` `on/off` improved `1.112× → 1.077×` and `logging_silent` `on/off` improved `1.202× → 1.127×`.
     - *Gap exposed on `hexiom`:* `sides_compiled` fell `22 → 13` and trace `compile_ms` fell `−36%` (`5.45 → 3.50 ms`), yet **`hexiom` `on/off` widened `1.051× → 1.122×`** because `constraint_pass:142` (`88.8%` exit/iter) and `constraint_pass:79` (`75.1%` exit/iter) exit through **linked side exits (`1.26M`)** excluded from `window_exits` mean-trip accounting!
5. **Exact Distance to `0.50×` (`2.00×` Speed):** From **`0.7469×`** to **`0.500×`** requires a **`−33.1%`** wall-time cut. With the irreducible C-kernel floor at **`9.08%`** (`9.59%` incl. `unicode_join_values_ascii_fast`), **`~90.4%–90.9%`** remains addressable — eliminating **`~36.4%`** of remaining addressable overhead reaches `0.50×`.

---

## 1. Full 16-App Real-World Wall-Time Suite (Quiet CPU 15, Interleaved Rounds)

*(Core 8: median of 3 interleaved rounds; Other 8: median of 2 interleaved rounds — exact Stage 6 / Iter 1–6 methodology.)*

| App | Base (ms) | Gold87 (ms) | I7-off (ms) | I7-on (ms) | **I7 / Base** | I6 / Base | S6 / Base | **I7 / G87** | **I7 / I6 (raw)** | **I7 / I6 (base-norm)** | **I7 / S6 (base-norm)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 113.72 | 124.15 | 124.48 | N/A | N/A | N/A | 1.095×† | **+8.7%**† | N/A | N/A | 1.003× |
| `dulwich_log` | 67.56 | 65.10 | 58.51 | 58.13 | **0.860×** | 0.861× | 1.015× | **0.893×** | **−1.1%** | −0.1% | **0.848×** | **0.993×** |
| `django_template` | 47.80 | 49.37 | 33.60 | 33.59 | **0.703×** | 0.732× | 0.930× | **0.680×** | **−0.6%** | **−3.9%** | **0.756×** | 1.000× |
| `mako` | 14.15 | 12.35 | 8.16 | 7.54 | **0.533×** | 0.545× | 0.637× | **0.611×** | +1.7% | **−2.3%** | **0.837×** | **0.924×** |
| `html5lib` | 67.50 | 65.08 | 49.78 | 49.56 | **0.734×** | 0.755× | 0.867× | **0.761×** | **−1.3%** | **−2.7%** | **0.847×** | **0.995×** |
| `tomli_loads` | 2274.24 | 2043.59 | 985.21 | 976.92 | **0.430×** | 0.436× | 0.605× | **0.478×** | −0.3% | **−1.5%** | **0.710×** | **0.992×** |
| `sympy_expand` | 453.36 | 502.89 | 425.09 | 425.51 | **0.939×** | 0.952× | 1.058× | **0.846×** | **−1.1%** | **−1.4%** | **0.887×** | 1.001× |
| `hexiom` | 6.30 | 5.98 | **3.80** | 4.26 | **0.676×** | 0.666× | 0.734× | **0.712×** | +2.8%‡ | +1.4%‡ | **0.921×** | **1.122×**‡ |
| **GEOMEAN (Core 8)** | | | | | **0.676× (7)** | 0.686× (7) | 0.818× (7) | **0.739× (8)** | +1.1% (8) | **−1.5% (7)** | **0.826× (7)** | 1.002× (8) |
| `chameleon` | 12.12 | 14.03 | 10.18 | 10.03 | **0.827×** | 0.847× | 1.077× | **0.715×** | **−2.6%** | **−2.3%** | **0.768×** | **0.985×** |
| `docutils` | 2397.20 | 2746.33 | **2318.54** | 2358.35 | **0.984×** | 0.998× | 1.129× | **0.859×** | **−2.0%** | **−1.4%** | **0.871×** | 1.017× |
| `sqlglot_optimize` | 64.32 | 68.56 | 50.27 | 50.83 | **0.790×** | 0.751× | 0.942× | **0.741×** | **+5.6%**† | **+5.2%**† | **0.839×** | 1.011× |
| `pyflate` | 392.68 | 326.26 | 220.46 | 216.83 | **0.552×** | 0.553× | 0.802× | **0.665×** | **−0.8%** | −0.1% | **0.689×** | **0.984×** |
| `pprint_pformat` | 2050.86 | 2281.81 | 1502.32 | 1504.78 | **0.734×** | 0.735× | 0.925× | **0.659×** | **−0.7%** | −0.1% | **0.793×** | 1.002× |
| `argparse_many_optionals` | 0.68 | 0.77 | 0.77 | 0.79 | 1.164×† | 1.080× | 1.155× | 1.029×† | **+5.4%**† | **+7.8%**† | 1.008× | 1.023× |
| `bpe_tokeniser` | 4883.83 | 5379.14 | 4188.83 | 4199.24 | **0.860×** | 0.902× | 1.042× | **0.781×** | **−4.8%** | **−4.7%** | **0.825×** | 1.002× |
| `networkx_k_core` | N/A* | 2449.39 | 2071.93 | 2069.60 | N/A | N/A | N/A | **0.845×** | **−10.7%** | N/A | N/A | **0.999×** |
| **GEOMEAN (Other 8)** | | | | | **0.825× (7)** | 0.821× (7) | 1.003× (7) | **0.779× (8)** | **−1.4% (8)** | +0.6% (7) | **0.823× (7)** | 1.003× (8) |
| **GEOMEAN (ALL 16)** | | | | | **0.7469× (14)** | **0.7505× (14)** | **0.906× (14)** | **0.7587× (16)** | **−0.2% (16)** | **−0.5% (14)** | **0.8245× (14)** | **1.003× (16)** |

*\*`baseline-default` lacks `_sqlite3` / `_bz2` (all 16/16 run on `golden87` & `tj95-release`; 14/16 beat `golden87`, 13/14 beat `baseline`). †Two-tier regressions: `sqlalchemy` leaves ~80 warm methods stuck at Tier-1 (`ir_tail_* 7.59%→9.64%`); `sqlglot` & `argparse` pay Tier-1→Tier-2 double-compilation (`171→256` & `46→159` compiles). ‡`hexiom` `TRACE=off` improved **−3.72%** (`3.94→3.80 ms`), while `TRACE=on` regressed due to `1.26M` linked side exits bypassing the mean-trip gate.*

---

## 2. 29 Canonical Kernels (Quiet CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | **I7 / Base** | I6 / Base | I5 / Base | S6 / Base | **I7 / G87** | **I7 / I6 (base-norm)** | **I7 / S6 (base-norm)** | I7-off / Base | I7 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.483× (2.07×)** | 0.474× | 0.480× | 0.525× | **0.552×** | +1.9% *(deepcopy bug)* | **0.920× (−8.0%)** | 0.670× | 0.720× |
| **28 Kernels (excl. `unpack_sequence`)** | **0.571× (1.75×)** | 0.560× | 0.568× | 0.623× | **0.656×** | +2.1% *(deepcopy bug)* | **0.917× (−8.3%)** | 0.618× | 0.924× |
| **26 Kernels (excl. 3 `deepcopy*`)** | **0.450× (2.22×)** | 0.453× | — | — | — | **0.994× (−0.6% bn / −1.0% raw)** | — | — | — |

<details>
<summary>Per-kernel ratios vs baseline, golden87, and Iter 6 (all 29 kernels, sorted by I7/I6 base-norm)</summary>

| Kernel | I7 / Base | I6 / Base | I7 / I6 (bn) | I7 / I6 (raw) | I7 / G87 | I7-off / Base | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `chaos` | **0.436×** | 0.466× | **−6.5%** | **−6.9%** | 0.584× | 0.444× | 0.982× |
| `richards` | **0.241×** | 0.257× | **−6.4%** | **−6.5%** | 0.416× | 0.242× | 0.995× |
| `go` | **0.678×** | 0.705× | **−3.8%** | −0.7% | 0.800× | 0.688× | 0.985× |
| `xml_etree_process` | **0.669×** | 0.694× | **−3.6%** | **−3.7%** | 0.770× | 0.650× | 1.030× |
| `json_loads` | **0.833×** | 0.863× | **−3.5%** | **−2.3%** | 0.970× | 0.832× | 1.001× |
| `unpack_sequence` | **0.004×** | 0.004× | **−3.3%** | **−2.5%** | 0.004× | 6.465× | 0.001× |
| `fannkuch` | **0.688×** | 0.709× | **−3.0%** | **−2.2%** | 0.738× | 0.673× | 1.022× |
| `comprehensions` | **0.737×** | 0.760× | **−3.0%** | **−3.0%** | 0.686× | 0.684× | 1.077× |
| `xml_etree_generate` | **0.642×** | 0.656× | **−2.2%** | **−3.6%** | 0.754× | 0.626× | 1.025× |
| `nbody` | **0.143×** | 0.144× | **−1.2%** | +0.7% | 0.233× | 0.263× | 0.543× |
| `xml_etree_iterparse` | **0.786×** | 0.793× | −0.8% | −0.5% | 0.865× | 0.778× | 1.010× |
| `unpickle` | **0.889×** | 0.895× | −0.6% | +0.4% | 0.954× | 0.892× | 0.998× |
| `raytrace` | **0.347×** | 0.349× | −0.6% | −0.3% | 0.445× | 0.345× | 1.005× |
| `pickle` | 1.005× | 1.007× | −0.1% | −0.2% | 1.005× | 0.994× | 1.012× |
| `logging_simple` | **0.740×** | 0.740× | −0.0% | **−3.0%** | 0.742× | 0.728× | 1.016× |
| `logging_silent` | **0.439×** | 0.438× | +0.3% | **−1.5%** | 0.475× | 0.390× | 1.127× |
| `spectral_norm` | **0.056×** | 0.055× | +0.6% | −0.2% | 0.106× | 0.194× | 0.288× |
| `json_dumps` | 0.904× | 0.896× | +0.9% | +1.3% | 0.903× | 0.869× | 1.040× |
| `float` | **0.274×** | 0.271× | +1.2% | +0.4% | 0.438× | 0.402× | 0.682× |
| `deltablue` | **0.531×** | 0.523× | +1.5% | −0.7% | 0.539× | 0.768× | 0.692× |
| `regex_compile` | 0.743× | 0.726× | +2.3% | +1.1% | 0.780× | 0.757× | 0.981× |
| `xml_etree_parse` | 0.870× | 0.844× | +3.1% | +1.7% | 0.974× | 0.870× | 1.001× |
| `coroutines` | 0.761× | 0.737× | +3.1% | +2.1% | 0.762× | 0.755× | 1.008× |
| `generators` | 0.648× | 0.628× | +3.2% | +2.7% | 0.787× | 0.650× | 0.996× |
| `nqueens` | 0.817× | 0.787× | +3.8% | +4.9% | 0.781× | 0.790× | 1.035× |
| `logging_format` | 0.807× | 0.765× | +5.6%* | **−2.5%** | 0.816× | 0.764× | 1.057× |
| `deepcopy_reduce` | 0.801× | 0.725× | **+10.4%**† | **+10.2%**† | 0.821× | 0.814× | 0.983× |
| `deepcopy` | 0.919× | 0.793× | **+15.9%**† | **+16.6%**† | 0.892× | 0.895× | 1.027× |
| `deepcopy_memo` | 0.928× | 0.604× | **+53.7%**† | **+54.6%**† | 0.929× | 0.934× | 0.994× |

*\*`logging_format` raw improved **−2.5%** (`I7/G87` improved `0.822× → 0.816×`); `baseline` shifted faster in this session. †All three `deepcopy*` regressions are caused by Mode-1 partial-body inlining of `copy.deepcopy`'s 9-word memo check triggering `materialize_one_frame` (`20.82%`) + `ir_tail_*` fallback (`~25%+`) on every memo miss!*

</details>

---

## 3. Post-Iter-7 Hardware Counters (`perf stat`, Quiet CPU 15), Tier-1/Tier-2 Counts, THP & JIT Code Size

*(Non-multiplexed 2-pass `perf stat` + `-X method_dump=summary` Tier-1/Tier-2/PEA counts + `smaps` THP.)*

| App | IPC (`I6 → I7`) | L1i MPKI (`I6 → I7`) | L1d MPKI (`I6 → I7`) | iTLB MPKI (`I6 → I7`) | dTLB MPKI (`I6 → I7`) | BrMiss% (`I6 → I7`) | Insns (`I6 → I7`) | T1 / T2 / Promo (PEA) | Live Mem / Cumul Hot (KB) | THP Huge |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.584 → 1.582` | `4.98 →` **`4.81`** | `22.47 → 23.08` | `0.260 →` **`0.229`** | `0.282 → 0.288` | `1.64 → 1.66%` | `54.21 →` **`53.23G`** (−1.8%) | `339 / 465 / 288 (11)` | `4118 / 4941` | **14336 KB** |
| `sqlglot_optimize` | `1.683 →` **`1.690`** | `4.05 → 4.05` | `20.06 →` **`19.79`** | `0.080 →` **`0.064`** | `0.233 →` **`0.210`** | `2.15 → 2.15%` | `3.31 →` **`3.28G`** (−0.9%) | `93 / 69 / 53 (1)` | `1471 / 1486` | **4096 KB** |
| `argparse_many_optionals` | `1.336 →` **`1.371`** | `5.09 →` **`4.65`** | `26.49 →` **`25.24`** | `0.344 →` **`0.224`** | `0.343 →` **`0.330`** | `3.64 →` **`3.61%`** | `1.34 → 1.39G` (+3.9%) | `59 / 34 / 30 (0)` | `1017 / 980` | **4096 KB** |
| `pprint_pformat` | `2.044 →` **`2.051`** | `7.13 →` **`7.12`** | `6.38 →` **`5.84`** (−8.3%) | `0.037 →` **`0.001`** | `0.088 → 0.093` | `0.28 →` **`0.26%`** | `84.63 → 84.86G` | `12 / 15 / 9 (0)` | `358 / 420` | **4096 KB** |
| `django_template` | `1.546 →` **`1.560`** | `4.77 →` **`4.37`** (−8.4%) | `26.16 →` **`25.35`** | `0.104 → 0.106` | `0.312 →` **`0.308`** | `2.35 →` **`2.33%`** | `3.39 →` **`3.33G`** (−1.5%) | `62 / 37 / 29 (0)` | `849 / 924` | **4096 KB** |
| `dulwich_log` | `1.213 → 1.211` | `6.54 →` **`6.38`** | `30.59 →` **`30.44`** | `0.415 → 0.503` | `0.396 → 0.416` | `3.10 → 3.29%` | `2.22 → 2.28G` (+2.9%) | `61 / 57 / 53 (2)` | `720 / 691` | **4096 KB** |
| `sqlalchemy_declarative` | `1.280 →` **`1.302`** | `5.72 → 5.72` | `25.96 →` **`25.40`** | `0.218 → 0.239` | `0.573 → 0.610` | `3.67 → 3.71%` | `5.39 → 5.44G` (+0.9%) | **`180 / 100 / 86 (0)`** | `2998 / 3035` | **6144 KB** |
| `sympy_expand` | `1.595 →` **`1.597`** | `6.13 →` **`6.03`** | `21.65 → 22.01` | `0.175 →` **`0.111`** | `0.234 →` **`0.223`** | `1.48 → 1.51%` | `18.68 →` **`18.47G`** (−1.1%) | `124 / 109 / 85 (0)` | `1755 / 1619` | **4096 KB** |
| `tomli_loads` | `2.342 → 2.250` | `4.62 → 4.83` | `13.50 →` **`12.51`** (**−7.4%**) | `0.009 → 0.009` | `0.125 →` **`0.087`** (**−30%**) | `0.37 → 0.40%` | `31.16 →` **`29.83G`** (**−4.3%**) | `28 / 33 / 25 (0)` | `623 / 575` | **4096 KB** |
| `mako` | `2.146 →` **`2.180`** | `1.20 →` **`1.14`** | `11.00 → 11.41` | `0.046 →` **`0.044`** | `0.120 → 0.138` | `1.34 →` **`1.32%`** | `2.76 →` **`2.75G`** | `18 / 18 / 11 (0)` | `672 / 685` | **4096 KB** |
| *`networkx_k_core`* | `0.913 →` **`0.927`** | `4.27 →` **`4.03`** | `19.32 → 20.50` | `0.013 → 0.041` | `2.112 → 2.265` | `0.84 → 0.85%` | `46.24 →` **`43.58G`** (**−5.7%**) | `61 / 43 / 32 (0)` | `898 / 840` | **4096 KB** |
| *`hexiom` (`TRACE=on`)* | `1.739 →` **`1.752`** | `2.36 →` **`2.12`** | `16.05 →` **`14.38`** (−10.4%) | `0.060 → 0.070` | `0.180 →` **`0.168`** | `2.55 →` **`2.52%`** | `1.25 →` **`1.16G`** (−7.2%*) | `20 / 19 / 13 (0)` | `569 / 637` | **4096 KB** |
| *`hexiom` (`TRACE=off`)* | `1.773 →` **`1.894`** (**+6.8%**) | `2.09 →` **`1.85`** | `13.92 →` **`13.45`** | `0.064 →` **`0.053`** | `0.164 →` **`0.158`** | `2.43 →` **`2.08%`** | `1.17 → 1.33G`* | `20 / 19 / 13 (0)` | `499 / 594` | **4096 KB** |

*\*`hexiom` calibrated different inner-loop counts across `min_time=0.1` boundaries (`on` vs `off`); wall time (`3.80 ms` off, `4.26 ms` on) is the ground truth. Note: `jit_stats().hot_bytes` is a cumulative allocated counter across both Tier-1 and promoted Tier-2 compiles, whereas `Live Mem` (`memory_in_use`) reflects actual live JIT memory after Tier-1 reclamation.*

**Key Hardware Takeaways:**
- **Broad IPC & Front-End Recovery:** **IPC rose on 10 of 13 runs** (reversing Iter 6's `9/10` IPC dip!), **L1i MPKI fell on 10 of 13 runs**, and **L1d MPKI fell on 9 of 13 runs** (`hexiom −10.4%`, `pprint −8.3%`, `tomli −7.4%`, `argparse −4.7%`, `django −3.1%`, `sqlalchemy −2.2%`).
- **Instruction-Count Plunges on Targeted Apps:** `networkx_k_core` **`−5.7%`**, `tomli_loads` **`−4.3%`**, `docutils` **`−1.8%`**, `django` **`−1.5%`**, `sympy` **`−1.1%`**.
- **Two-Tier Promotion & Code-Size Signal:** Live JIT `memory_in_use` stayed flat on huge apps (`sqlalchemy 2962→2998 KB`, `docutils 4081→4118 KB`, `django 843→849 KB`) thanks to Tier-1 reclamation, **but grew `+13%` to `+50%` on mid-size apps** (`sqlglot 1307→1471 KB`, `dulwich 596→720 KB`, `tomli 458→623 KB`, `argparse 680→1017 KB`) due to inline 2-way PIC + `r12` alloc pops + retained Tier-1 units.

---

## 4. Inlining, Tier-1/Tier-2 & PEA Phase 2 Census (`-X method_dump=cfg/inline`, 8 Apps)

*(Calls deduplicated to the latest compiled tier per unique method so Tier-1→Tier-2 promotions do not double-count; Tier-2-only inlining % also shown.)*

| Group / App | T1 / T2 / Promo (Uniq) | Inlined / Dedup Py Calls (`I6 → I7`) | Inlined % (`I6 → I7` / T2-only) | Multi-Ret (`I6→I7`) | Poly (`I6→I7`) | **PEA Sunk** (`methods`) | Rem. `Call.Exact` / `BoundExact` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `django_template` | `61 / 37 / 29 (62)` | `91/414 → 76/291` | `21.98% →` **`26.12%`** *(22.8%)* | `23 → 21` | `1 → 1` | `0 (0)` | — |
| `sqlalchemy_declarative` | `148 / 83 / 69 (149)` | `131/740 → 112/512` | `17.70% →` **`21.88%`** *(21.3%)* | `30 → 29` | `5 → 3` | `0 (0)` | — |
| `dulwich_log` | `61 / 57 / 53 (62)` | `51/226 → 49/188` | `22.57% →` **`26.06%`** *(25.1%)* | `14 → 14` | `0 → 0` | **`2 (1)`** | — |
| `sqlglot_optimize` | `82 / 63 / 48 (83)` | `67/361 → 52/248` | `18.56% →` **`20.97%`** *(21.7%)* | `14 → 13` | `0 → 0` | `0 (0)` | — |
| `docutils` | `339 / 423 / 273 (370)` | `283/2006 → 245/1098` | `14.11% →` **`22.31%`** *(14.9%)* | `46 → 43` | `7 → 5` | **`10 (10)`** | — |
| `sympy_expand` | `120 / 106 / 83 (122)` | `64/510 → 56/333` | `12.55% →` **`16.82%`** *(16.1%)* | `15 → 14` | `2 → 2` | `0 (0)` | — |
| `pprint_pformat` | `12 / 14 / 9 (13)` | `18/97 → 17/76` | `18.56% →` **`22.37%`** *(20.0%)* | `5 → 5` | `0 → 0` | `0 (0)` | — |
| `argparse_many_optionals` | `50 / 25 / 22 (51)` | `28/180 → 24/166` | `15.56% → 14.46%` *(21.4%)* | `7 → 7` | `0 → 0` | `0 (0)` | — |
| **Stage 6 6-App Total** | `811 / 769 / 555` | `687/4257 → 590/2670` | `16.14% →` **`22.10%`** *(18.0%)* | `142 → 134` | `15 → 11` | **`12 (11)`** | `792 / 138` *(T2: 976/323)* |
| **All 8-App Total** | **`873 / 808 / 586`** | `733/4534 → 631/2912` | `16.17% →` **`21.67%`** *(18.1%)* | `154 → 146` | `15 → 11` | **`12 (11)`** | **`878 / 164`** *(T2: 1039/349)* |

- **Two major insights:**
  1. **Tier-2 inlining density rose `16.17% → 18.12%` (+1.95 pp)**, yet total inlined sites dropped `733 → 631` because `~287` warm methods stayed at Tier-1 (where inlining is disabled) — explaining the `ir_tail_*` rise on `sqlalchemy` (`7.59%→9.64%`) and `sqlglot` (`4.64%→5.07%`).
  2. **PEA Phase 2 barely fired (`12` sites total across 8 apps, `0` in 6 of 8 apps!)** — almost all hot temporary tuples/instances/lists either escape across a non-inlined `Call.Exact` boundary (`878` `Call.Exact` + `164` `Call.BoundExact` = `1,042` direct monomorphic calls!) or fail PEA's strict single-region escape rules.

---

## 5. Post-Iter-7 `perf record -F 997 -e cycles:u` Cycle Buckets & Top 25 Non-Irreducible C Symbols

### 5.1 Per-App Cycle Profile (Iter 7, `TRACE=on`) & Evolution (Stage 6 → Iter 4 → Iter 5 → Iter 6 → Iter 7)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | **`ir_tail_*` (`I6 → I7`)** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | 12.1% | 0.7% | 12.8% | **7.2%** | 19.0%† | 24.6% | **12.4%** | **10.9%** | 13.0% | `7.59% →` **9.64%**† (+2.05) |
| `mako`* | 21.1%* | 0.0%* | **21.1%** | **0.3%** | 5.3% | 45.5% | **10.3%** | **6.0%** | 11.4% | `0.67% → 1.73%` (+1.06) |
| `django_template` | **16.2%** | 1.7% | 17.9% | 4.5% | 16.3% | **17.1%** | 13.9% | **10.2%** | 20.0% | `3.37% → 4.01%` (+0.64) |
| `dulwich_log` | 17.0% | 0.8% | 17.9% | **2.9%** | **12.0%** | 29.1% | **12.8%** | **7.7%** | 17.9% | `4.24% → 4.52%` (+0.28) |
| `tomli_loads`* | **41.3%*** | 0.1%* | **41.4%** | 2.7% | **6.3%** | **25.1%** | **12.9%** | **2.4%** | 9.0% | `0.34% → 0.45%` (+0.11) |
| `sympy_expand` | **17.9%** | 1.2% | **19.0%** | 11.7% | 16.7% | 23.8% | **12.0%** | 5.2% | 12.3% | `3.00% → 3.23%` (+0.23) |
| `docutils` | **17.0%** | 0.8% | **17.7%** | **9.7%** | 14.3% | **28.8%** | **12.7%** | 5.4% | 12.7%‡ | `6.12% → 6.34%` (+0.22) |
| `sqlglot_optimize` | **19.0%** | 0.7% | **19.6%** | 5.4% | 13.7% | **18.1%** | **11.6%** | 15.8%† | 15.9% | `4.64% → 5.07%` (+0.43) |
| `argparse_many_optionals` | **16.8%** | 0.8% | **17.6%** | 5.1% | **14.9%** | 18.5% | 10.4% | **15.5%** | **17.9%** | `15.27% →` **`8.28%`** (−6.99) |
| `pprint_pformat` | **27.2%** | 0.0% | **27.2%** | 5.3% | 16.8% | **31.5%** | **11.5%** | 0.7% | 7.4% | `7.90% →` **`7.58%`** (−0.32) |
| **Iter 7 10-APP MEAN** | **20.56%** | **0.67%** | **21.23%** | **5.47%** | **13.52%** | **26.22%** | **12.04%**‡ | **7.97%** | **13.76%**‡ | **5.08%** |
| *Iter 6 10-APP MEAN* | *17.57%* | *1.53%* | *19.10%* | *5.46%* | *13.69%* | *25.75%* | *13.00%* | *9.86%* | *13.28%* | *5.31%* |
| *Iter 5 10-APP MEAN* | *16.02%* | *2.58%* | *18.60%* | *5.43%* | *14.21%* | *26.47%* | *13.36%* | *8.35%* | *13.79%* | *5.80%* |
| *Iter 4 10-APP MEAN* | *16.62%* | *3.25%* | *19.87%* | *5.72%* | *14.04%* | *28.49%* | *14.69%* | *6.13%* | *11.17%* | *5.00%* |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (I7 − I6, 10-app)** | **+2.99 pp** | −0.86 pp | **+2.13 pp** | +0.01 pp | **−0.17 pp** | +0.47 pp | **−0.96 pp**‡ | **−1.89 pp** | +0.48 pp‡ | **−0.23 pp** |
| **Iter 7 9-APP MEAN (excl. `argparse`)** | **20.97%** | **0.66%** | **21.63%** | **5.51%** | 13.37% | **27.08%** | **12.22%**‡ | **7.14%** | 13.30%‡ | **4.73%**† |
| *Iter 6 9-APP MEAN (excl. `argparse`)* | *19.39%* | *1.70%* | *21.08%* | *5.66%* | *13.10%* | *27.09%* | *13.41%* | *7.47%* | *12.34%* | *4.21%* |
| **Delta (I7 − I6, 9-app)** | **+1.58 pp** | −1.04 pp | **+0.54 pp** | **−0.15 pp** | +0.27 pp† | −0.02 pp | **−1.19 pp**‡ | **−0.33 pp** | +0.97 pp‡ | +0.52 pp† |
| *Extra: `networkx_k_core`* | *17.6%* | *1.3%* | *19.0%* | *3.9%* | *2.7%* | *53.6%* | *6.4%*‡ | *1.0%* | *14.1%*‡ | *0.78% → 0.88%* |
| *Extra: `hexiom` (`TRACE=on`)* | *20.1%* | *5.1%* | *25.3%* | *0.6%* | *18.1%* | *17.3%* | *6.5%* | *16.8%* | *15.4%* | *7.15% → 7.04%* |
| *Extra: `hexiom` (`TRACE=off`)* | *23.6%* | *0.0%* | *23.6%* | *2.0%* | *16.4%* | *17.2%* | *5.7%* | *19.8%* | *15.3%* | *6.05% → 6.35%* |

*\*`tomli_loads` (`parse_basic_str:10`: `43.8M` trace iters) and `mako` (`2.51M` iters/tree) executed the exact same active trace trees; `JIT-T → JIT-M` reflects `perf.map` attribution while `JIT Tot` rose cleanly (`38.0%→41.4%` on `tomli`, `20.6%→21.1%` on `mako`). †9-app `ir_tail_*` rose `+0.52 pp` (`4.21%→4.73%`) due to warm methods stuck at Tier-1 (especially `sqlalchemy 7.59%→9.64%`). ‡Frozen-bucketizer shift: Track 7C devirtualized GC traversal from `_PyGC_VisitDecref` (`Mem/GC`, `0.56%→0.20%` 10-app, `3.62%→0.00%` `networkx`) directly into `deduce_unreachable_vec` (`Other`, `0.28%→0.69%` 10-app, `2.57%→9.88%` `networkx`).*

- **`Cont/Op` Decomposition (10-App Mean):** Irreducible C-kernel floor = **`9.08%`** (`8.62%` in I6; **`9.59%`** incl. `unicode_join_values_ascii_fast` `0.51%`); Avoidable `Cont/Op` = **`17.14%`** (`17.12%` in I6: `dict_hash_lookup` `5.53%` [+0.36], `list_tuple_deque` `3.08%`, `str_vm_ops` **`2.92%`** [**−0.42 pp** via Track 7D!], `vm_op_dispatch` `2.79%`, `type_isinstance` **`0.98%`** [−0.12 pp], `set_hash_lookup` `0.88%` [+0.14], `other_cont_vm` `0.76%`, `int_float_ops` `0.19%`).

### 5.2 Top 25 Non-Irreducible C Symbols (10-App Mean `% cycles:u`)

*(Excluding irreducible C kernels: `replace` `1.27%`, `unicode_replace` `0.89%`, `sre_ucs1_match` `0.81%`, `_PyLong_ValueRepr` `0.34%`, `inflate` `0.25%`.)*

| Rank | Symbol | Bucket | **Iter 7** | Iter 6 | Delta (I7−I6) | Apps ≥0.1% | Peak App & Notes |
| ---: | --- | --- | ---: | ---: | ---: | ---: | --- |
| 1 | **`tuple_dealloc`** | `Mem/GC` | **1.13%** | 1.22% | −0.10 pp | 9 | **`2.12%` `tomli_loads`** (#1 non-irred; un-sunk tuple returns + `16.2%` `endbr64`) |
| 2 | **`mi_heap_malloc`** | `Mem/GC` | **1.01%** | 1.04% | −0.03 pp | 10 | `1.89%` `django` (`44.4%` on `add [rax+0x20], 1`; `sqlglot` cut `2.13→1.19%`!) |
| 3 | **`mi_free_ex`** | `Mem/GC` | **0.98%** | 1.01% | −0.02 pp | 10 | `1.42%` `dulwich` (`26.3%` on `cmp byte [rdi+0xe], 0`) |
| 4 | **`deduce_unreachable_vec.constprop.0`** | `Other` (GC) | **0.69%** | 0.28% | +0.41 pp | 9 | `2.33%` `docutils`, `9.88%` `networkx` (absorbed `_PyGC_VisitDecref` `0.56→0.20%`!) |
| 5 | **`list_dealloc`** | `Mem/GC` | **0.65%** | 0.51% | +0.13 pp | 9 | `1.24%` `django` (**`50.9%` on `endbr64` indirect `tp_dealloc` stall!**) |
| 6 | **`_PyEval_VectorValue`** | `Calls` | **0.59%** | 0.58% | +0.01 pp | 8 | `1.87%` `sympy` (C-to-Python vectorcall bridge) |
| 7 | **`_PyObject_MiMalloc`** | `Mem/GC` | **0.58%** | 0.66% | **−0.08 pp** | 8 | `1.84%` `mako` (down **−12%** via Track 7B `r12` inline pop!) |
| 8 | **`dict_get_value_status`** | `Cont/Op` | **0.55%** | 0.43% | +0.12 pp | 10 | `1.19%` `sympy` (`18.5%` `dk_kind` check + `11.5%` key compare) |
| 9 | **`unicode_join_values_ascii_fast`** | `Cont/Op` | **0.51%** | 0.55% | −0.04 pp | 4 | **`3.45%` `mako`** (down from `3.87%` in I6, `5.70%` in I5!) |
| 10 | **`_Py_type_getattro_impl`** | `Attr` | **0.51%** | 0.47% | +0.04 pp | 6 | **`2.01%` `pprint_pformat`**, `1.43%` `sympy` (no inline `type` attr PIC!) |
| 11 | **`call_bind_simple`** | `Calls` | **0.50%** | 0.46% | +0.04 pp | 9 | `0.96%` `argparse` (out-of-line Python call binder) |
| 12 | **`_PyIR_Assemble`** | `Compile` | **0.50%** | 0.58% | **−0.07 pp** | 9 | `1.04%` `django` (down via Tier-1, still pays double-compiles) |
| 13 | **`_Py_dict_lookup`** | `Cont/Op` | **0.49%** | 0.62% | **−0.13 pp** | 9 | `1.04%` `sympy` (down **−21%**) |
| 14 | **`_PyObject_GenericGetAttrValue`** | `Attr` | **0.46%** | 0.62% | **−0.17 pp** | 8 | `1.13%` `docutils` (down **−26%** via Track 7B 2-way PIC; `docutils 1.79→1.13%`!) |
| 15 | **`_PyAttr_FrameClaimable`** | `Attr` | **0.45%** | 0.34% | +0.11 pp | 8 | `0.91%` `sympy`, `0.87%` `docutils` |
| 16 | **`_PyTraceAlloc_Allocate`** | `Compile` | **0.44%** | 0.33% | +0.11 pp | 8 | `1.09%` `argparse`, `0.95%` `sqlglot` (up from Tier-1→Tier-2 double compiles!) |
| 17 | **`_PyRop_CallNative`** | `Calls` | **0.43%** | 0.46% | −0.03 pp | 9 | `1.00%` `sqlalchemy` |
| 18 | **`_Py_Dealloc`** | `Mem/GC` | **0.43%** | 0.30% | +0.12 pp | 9 | `0.64%` `argparse` (**`100%` checking global tracemalloc pointer!**) |
| 19 | **`deque_append`** | `Cont/Op` | **0.42%** | 0.36% | +0.05 pp | 2 | **`3.98%` `mako`** (paired with `dequeiter_next_value` `3.71%` = **`7.69%` of `mako`**!) |
| 20 | **`_PyRop_RetireFixed`** | `Calls` | **0.42%** | 0.38% | +0.04 pp | 6 | **`2.01%` `pprint_pformat`** (SIMD null-scan over all frame slots) |
| 21 | **`ir_tail_Return_Empty`** | `Calls` | **0.41%** | 0.51% | **−0.09 pp** | 8 | `1.26%` `argparse`, `0.81%` `sqlalchemy` (up `+0.26` on `sqlalchemy`!) |
| 22 | **`ir_tail_Call_Exact`** | `Calls` | **0.40%** | 0.34% | +0.06 pp | 7 | `1.58%` `pprint_pformat` |
| 23 | **`compact_op`** | `Other` (Comp) | **0.40%** | 0.39% | +0.01 pp | 8 | `1.24%` `django` |
| 24 | **`_PyMethodJit_EmitMethod`** | `Compile` | **0.39%** | 0.41% | −0.02 pp | 9 | `1.32%` `argparse` |
| 25 | **`insertdict`** | `Cont/Op` | **0.39%** | 0.35% | +0.03 pp | 8 | `1.24%` `sympy`, `6.58%` `networkx` |

*Notable Iteration 7 Eliminations (outside Top 25): `_PyRop_EqualStrings` **`0.34% → 0.00%` (−100%, `3.44% → 0.00%` on `tomli`!)**, `_PyRop_UnicodeAsciiChar` **`0.26% → 0.00%` (−100%, `2.59% → 0.00%` on `tomli`!)**, `PyValue_FromObjectBorrow` **`3.91% → 0.00%` on `networkx` (−100%!)**, `mj_compute_tpl_liveness` → `_PyMethodJit_ComputeTplLiveness` **`0.63% → 0.13%` (−79%)**, `_PyGC_VisitDecref` **`0.56% → 0.20%` (−64%, `3.62% → 0.00%` on `networkx`!)**, `PyUnicode_New.part.0` **`0.53% → 0.20%` (−62%, +`0.08%` `unicode_new_slow`)**, `mj_dom_build` **`0.67% → 0.34%` (−49%)**, `_PyRegCfg_Compact` **`0.39% → 0.23%` (−41%)**, `_PyCfg_LowerCode` **`0.42% → 0.25%` (−40%)**, `_PyType_LookupValueAndVersion` **`0.56% → 0.37%` (−34%)**, `generic_getattr_value` **`0.43% → 0.33%` (−23%)**.*

---

## 6. Top 5 Evidence-Backed Iteration 8 Levers (Path from `0.747×` → `0.50×`)

See [`annotated_asm.md`](annotated_asm.md) for full x86-64 disassembly of every hotspot below.

| Rank | Iteration 8 Lever | Assembly / Profile Evidence | Target Share | Est. 16-App / 29-K Impact |
| ---: | --- | --- | ---: | ---: |
| **1** | **Iter 8-Clean Regression Fix Trio: (a) Gate Mode-1 Partial-Body Inlining, (b) Tune Two-Tier Promotion & Tier-1 Hot Dispatch, (c) Count Linked Side Exits in Mean-Trip Gate** | **(a)** Mode-1 partial inlining of `copy.deepcopy`'s 9-word memo check burns **`20.82%` `materialize_one_frame` + `~25%` `ir_tail_*`** on `deepcopy_memo` (`+53.7%`), `deepcopy` (`+15.9%`), `deepcopy_reduce` (`+10.4%`)! **(b)** `tier2_promote=2048` strands ~80 warm methods at Tier-1 on `sqlalchemy` (`ir_tail_* 7.59→9.64%`, **`+8.7%` wall**) while double-compiling `67%` of Tier-1 units (`sqlglot +5.6%`, `argparse +5.4%`): enable `inline_hot_dispatch` in Tier-1, lower `tier2_promote` (`2048→512`) + raise `tier1_warmup` (`1024→2048` on tiny apps or promote directly for small high-call methods). **(c)** `hexiom`'s `constraint_pass:142` (`88.8%` exit/iter) and `:79` (`75.1%` exit/iter) bypass the mean-trip gate via `1.26M` linked side exits (`on/off=1.122×` vs `3.80 ms` off!). | **Immediate bug/tuning recovery** | **−2.5% to −3.5% 16-app; −3.5% to −4.5% 29-kernel (`~0.46×`!)** |
| **2** | **Direct Native JIT-to-JIT C-Stack `call rel32` / `ret` ABI + 2-Reg `(rax, rdx)` Tuple-Return Unpacking** | Still **`78.3%` of Python calls (`2,281/2,912`, incl. `878` `Call.Exact` + `164` `Call.BoundExact`)** cross the indirect continuation-table ABI (`Calls` `13.52%` + `JIT-M` dispatch `1.44%`: `django::wrapper` `23.8%` on `jmp [r11+rax]; endbr64`, `pprint::format` `7.1%`, `_PyRop_RetireFixed` `2.01%` `pprint`, `_PyEval_VectorValue` `0.59%`, `call_bind_simple` `0.50%`), AND **`tuple_dealloc` remains `#1` non-irred C symbol (`1.13%`, `2.12%` `tomli`, `1.66%` `sqlalchemy`, `1.50%` `sympy`)** because PEA Phase 2 only fired `12` times across 8 apps (tuples returned across non-inlined calls escape PEA!). | **`16.09%`** | **−6% to −9%** |
| **3** | **Exact-Type Direct Dealloc & Inline Freelist Push + Tracemalloc-Free `_Py_Dealloc` + Interprocedural/Return PEA** | **`tuple_dealloc` (`1.13%`, `16.2%` `endbr64`) + `mi_heap_malloc` (`1.01%`) + `mi_free_ex` (`0.98%`) + `list_dealloc` (`0.65%`, `50.9%` `endbr64`!) + `_PyObject_MiMalloc` (`0.58%`) + `_Py_Dealloc` (`0.43%`, `100%` checking global tracemalloc ptr!) = `4.78%`!** Bypassing `_Py_Dealloc` with direct typed dealloc calls (`tuple_dealloc`/`list_dealloc`/`unicode_dealloc`) when JIT type facts are known + inline exact-type freelist push for 0-ref small tuples/lists + extending `r12` inline alloc to `PyList`/`PyTuple`/`PyDict` C helpers slashes both indirect-branch `endbr64` stalls and allocator overhead. | **`~5.8%`** (`Mem/GC` hot slice) | **−2.5% to −4%** |
| **4** | **Inline `type` Attr PIC (`_Py_type_getattro_impl`) + Inline `_PyAttr_FrameClaimable` + 4-Way Compact Out-of-Line Attr PIC Stub** | `Attr` held flat at **`5.47%`** (`11.7%` `sympy`, `9.7%` `docutils`, `7.2%` `sqlalchemy`) because Track 7B's 2-way PIC did NOT cover **`_Py_type_getattro_impl` (`0.51%`, #10, `2.01%` `pprint`, `1.43%` `sympy`)** or **`_PyAttr_FrameClaimable` (`0.45%`, #15, UP `+0.11 pp`)**, while inline 2-way PIC codegen inflated live JIT code size `+13%–36%`! Moving megamorphic fallback to a shared compact stub while adding inline `type` attr PIC & claimable fast paths shrinks code size AND cuts `Attr` below `3.5%`. | **`~6.5%`** (`Attr` + JIT-M PIC guards) | **−2% to −3.5%** |
| **5** | **Inline `dict.get`/Subscript Probe-0 & `deque.append`/Iter + Inline `_PySet_Contains` & `isinstance` (`tomli` / `mako` / `sympy` / `networkx`)** | Avoidable `Cont/Op` remains **`17.14%`** (`dict_hash_lookup` **`5.53%`**, UP `+0.36 pp`: `dict_get_value_status` `0.55%`, `_Py_dict_lookup` `0.49%`, `insertdict` `0.39%`, `_PyDict_TryGetFastBorrow` **`18.04%`** of `networkx` with `40.6%` on entry load!). On `mako`, **`deque_append` (`3.98%`) + `dequeiter_next_value` (`3.71%`) = `7.69%`**; on `tomli_loads`, **`_PySet_Contains` (`2.03%`) + `_PyRop_Bind_builtins_isinstance` (`1.60%`, UP `+1.32 pp`!)** are now the #2 and #3 C hotspots after Track 7D annihilated string helpers! | **`~8.5%`** (avoidable `dict`/`set`/`deque`/`isinstance`) | **−2.5% to −4%** |

**Combined Iteration 8 Projection:** **`0.747× → ~0.58–0.62×`** (with Core 8 approaching **`~0.53–0.56×`** and 29 Kernels dropping to **`~0.44–0.45×`** immediately after Lever 1 + 2!).
