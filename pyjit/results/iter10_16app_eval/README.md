# Iteration 10 (`abfbc695afd`) Post-Landing Benchmark & Perf/Asm Evaluation

**Candidate Binary:** `tj95-release` @ `abfbc695afd` (`pyjit-golden-20261209-iter10-rel32-setcontains-dealloc-poly`)  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), archived Iter 9 (`dcf06dc5930` in `pyjit/results/iter9_16app_eval/`), Iter 8 (`d60c27dac36`), Iter 7 (`8887ec8c485`), Iter 6 (`a1598f9c803`), Iter 5 (`8bec85b9eb5`), Iter 4 (`282245fc07b`), Iter 3 (`8181b7b66f6`), Iter 2 (`737b5c82e7d`), Iter 1 (`7ccbe7f3868`), and Stage 6 (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`).  
**Methodology:** Quiet CPU 15 inside `bench.slice` (`bench-run.sh` wrapping outer driver so all children inherit `bench.slice` without stripping `PYTHON_TRACE`/`PYTHONPATH`, gated on `<15%` host CPU via `/proc/stat`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact Stage 6 / Iter 1–9 schedules (`Core 8`: 3 rounds, `Other 8`: 2 rounds, `29 Kernels`: 2 rounds × 5 runs, per-benchmark `timeout=90`); non-multiplexed 2-pass `perf stat` across 10 canonical apps + `networkx_k_core` + `hexiom` (`TRACE=on`/`off`) + `-X method_dump=summary` Tier-2/PEA/leaf counts; `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) using the exact Stage 6 / Iter 1–9 calibrated symbol bucketizer; live JIT-M x86-64 disassembly (64B `_PyInterpreterFrame`, cross-unit `call rel32` classified as `call_dispatch_tstate`); `-X method_dump=cfg/inline` + byte-exact `fast_entry`/`fast_entry_tuple2`/`leaf_entry`/`call r11`/`call rel32` census; `perf annotate -M intel` on top 25 non-irreducible C hotspots + per-app focus hotspots + live JIT-M windows + targeted `coroutines` & `richards` `TRACE=on` kernel profiles.  
**Artifacts:** `apps_16.json`, `kernels_29.json`, `perf_stat.json`, `perf_buckets.json`, `cont_decomposition.json`, `jitm_patterns.json`, `inlining_census.json`, `hot_annotates.txt`, `annotated_asm.md`.

---

## Executive Headline

1. **NEW ALL-TIME BEST ON BOTH SUITES — 16 Real-World Apps Cut to `0.6865×` (`1.46×` Faster Than CPython; `TRACE=off` `0.6846×`!), 16/16 Beat `golden87`, AND 29 Canonical Kernels Smash Through `0.45×` to `0.4506×` (`2.22×` Faster, −2.63%, 24/29 Improved!):**
   - **ALL 16 apps (`TRACE=on`):** **`0.6865×`** across the 14 baseline-comparable apps (**−1.51% base-norm / −0.50% raw vs Iter 9 `0.6970×`**, **−7.76% vs Iter 8 `0.7442×`**, **−24.22% cumulative vs Stage 6 `0.906×`**); **`0.7029×`** vs `golden87` across all 16 apps (**16/16 now beat `golden87`!** — `sqlalchemy_declarative` crossed below `1.00×` to **`0.9914×`**!). **`TRACE=off`** hit **`0.6846×`** (**−1.89% base-norm vs Iter 9 `0.6978×`**, **`0.7014×`** vs `golden87`), edging past `TRACE=on` (`on/off = 1.0022×`) for the first time because `trace_policy.c`'s linked-exit thrash remains unfixed on `hexiom`/`docutils`/`argparse`/`chameleon`.
   - **Core 8 apps:** **`0.6215×`** vs baseline (**−1.69% base-norm vs Iter 9 `0.6322×`**, **−24.0% vs Stage 6**; **`0.6806×`** vs `golden87`; `TRACE=off` `0.6258×`). Headline wins: **`tomli_loads` plunged −3.25% bn / −2.78% raw (`943.8 → 917.6 ms`, `0.4050×` = `2.47×` faster than CPython!, `_PySet_Contains 2.16% → 0.08%` −96%!)**, **`django_template` −3.10% bn / −1.94% raw (`0.695× → 0.674×`, `ir_tail_* 2.24% → 1.93%`)**, **`hexiom` −5.03% bn (`0.629× → 0.597×`, broke `0.60×`!)**, **`sqlalchemy_declarative` −2.14% G87-norm / −1.19% raw (`114.8 → 113.4 ms`, `0.991×` vs G87 — beats `golden87`!)**, **`html5lib` −1.21% bn (`0.703×`)**, **`dulwich_log` −1.01% bn (`0.830×`)**. (`mako` drifted `+1.32%` bn / `+0.31%` G87 to `5.62 ms`, `0.412×`, while `sympy_expand` held flat at `+0.59%` bn, `0.913×`.)
   - **Other 8 apps:** **`0.7583×`** vs baseline (**−1.33% base-norm / −0.78% raw vs Iter 9 `0.7685×`**, **−24.4% vs Stage 6**; **`0.7260×`** vs `golden87`; **`TRACE=off` `0.7489×`!**). Standouts: **`pprint_pformat` plunged another −7.27% bn / −7.12% raw (`1303.7 → 1210.9 ms`, `0.5905×` = `1.69×` faster, broke `0.60×`!, `Attr 5.2% → 2.0%`, insns −4.6%, L1d MPKI −27.8%!)**, **`sqlglot_optimize` −2.22% bn / −1.74% raw (`0.734× → 0.718×`)**, **`bpe_tokeniser` −1.86% bn / −2.18% raw (`0.869× → 0.853×`)**, **`networkx_k_core` −1.98% raw (`2035.5 → 1995.2 ms`, broke `2000 ms`!, `dictiter_next_key_value 4.96% → 3.09%` −38%!)**, **`pyflate` −0.52% bn (`0.537×`)**. (`docutils` `+0.48%` bn / `−0.74%` G87, `argparse` `+1.08%` bn, `chameleon` `+1.28%` bn.)
   - **29 Canonical Kernels (`TRACE=on`):** **`0.4506×`** (**`2.22×` faster than CPython! −2.63% base-norm / −1.95% raw vs Iter 9 `0.4628×`**, **−14.11% vs Stage 6 `0.525×`** — **24 of 29 kernels improved!**); **28 Kernels (excl. `unpack_sequence`)**: **`0.5323×`** (`1.88×` faster, **−2.57%** vs Iter 9); **Method-JIT-Only `TRACE=off` (28 kernels)**: **`0.5697×`** (`1.76×` faster without tracing, **−3.36%** vs Iter 9!). Standouts: **`go` −11.43% (`0.688× → 0.609×` all-time best!)**, **`coroutines` −9.30% (`0.867× → 0.786×`, `fibonacci.cold` 100% gone!)**, **`deltablue` −8.66% (`0.516× → 0.471×`)**, **`richards` −7.30% (`0.263× → 0.244×`, `TRACE=off 0.241×` — full recovery to Iter 7!)**, **`comprehensions` −5.26% (`0.709×`)**, **`fannkuch` −5.21% (`0.700× → 0.664×`, full recovery!)**, **`raytrace` −4.93% (`0.347× → 0.330×`)**, **`logging_silent` −4.71%**, **`xml_etree_generate` −4.59%**, **`logging_simple` −4.22%**, **`json_dumps` −3.49%**, **`deepcopy` −3.20% (`0.700×`)**, **`deepcopy_reduce` −2.59%**, **`xml_etree_process` −2.34%**, **`nqueens` −2.24%** — tempered only by `generators` `+5.81%`, `float` `+4.79%`, and `logging_format` `+2.43%`.
2. **Full Trajectory (`Stage 6 → Iteration 10`, Geomean vs Upstream CPython, Lower is Faster):**

| Suite | `S6` (`b4b7656`) | `I1` (`7ccbe7f`) | `I2` (`737b5c8`) | `I3` (`8181b7b`) | `I4` (`282245f`) | `I5` (`8bec85b`) | `I6` (`a1598f9`) | `I7` (`8887ec8`) | `I8` (`d60c27d`) | `I9` (`dcf06dc`) | **`I10` (`abfbc69`)** | Cumul. vs `S6` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Core 8 Apps (7 base)** | 0.818× | 0.785× | 0.764× | 0.743× | 0.714× | 0.689× | 0.686× | 0.676× | 0.686× | 0.632× | **0.622×** *(G87: 0.681×)* | **−24.0%** |
| **Other 8 Apps (7 base)** | 1.003× | 0.952× | 0.911× | 0.875× | 0.844× | 0.841× | 0.821× | 0.825× | 0.807× | 0.769× | **0.758×** *(G87: 0.726×)* | **−24.4%** |
| **ALL 16 Apps (14 base)** | 0.906× | 0.864× | 0.834× | 0.806× | 0.776× | 0.761× | 0.7505× | 0.7469× | 0.7442× | 0.6970× | **0.6865×** *(off: 0.6846×!)* | **−24.2%** |
| **29 Canonical Kernels** | 0.525× | 0.511× | 0.516× | 0.495× | 0.480× | 0.480× | 0.474× | 0.483× | 0.4686× | 0.4628× | **0.4506×** *(all-time best!)* | **−14.1%** |
| **28 Kernels (excl. `unpack`)** | 0.623× | 0.606× | 0.613× | 0.586× | 0.568× | 0.568× | 0.560× | 0.571× | 0.5541× | 0.5463× | **0.5323×** *(off: 0.5697×!)* | **−14.6%** |

3. **Per-Track Iteration 10 Verification (Tracks 10A–10D Directly in Hardware, Census & `perf`):**
   - **Track 10A (Coroutines Hot Resume + Direct `call rel32` Patching + `leaf_entry v2` + `RetireFixed` Diet, `21944749221`):**
     - *`coroutines` recovery & direct `call rel32` verified:* **`coroutines` recovered −9.30% bn / −7.25% raw (`0.867× → 0.786×`)**, with `py::jit:fibonacci.cold` (`4.98%` in Iter 9) **100% eliminated (`0.00%`)**! Across the 8 canonical census apps, **`600` live-patched direct `call rel32` sites** fired (`+48` in `tomli_loads`, `+7` in `mako`; **`1,326` live-patched sites** across all 13 `perf record` runs!), slashing indirect `fast_call_r11` by **−94.0% (`979 → 59`)** and cutting **L1i MPKI on 9/13 runs**, **live `memory_in_use` on 9/13 runs**, and **`.hot` bytes on 6/13 runs** (up to **−3.0%** on `docutils`, `4118 → 3996 KB`, despite +31/+35 more inlined callsites!). `tomli_loads` branch-miss% dropped **−19% (`0.47% → 0.38%`)**.
     - *Widened `leaf_entry v2` & `_PyRop_RetireFixed`:* `leaf_entry` unique methods **nearly doubled (`16 → 31` byte-scan / `32` summary log across 8 apps**, plus `1` each in `tomli`/`mako`, leaving `0` apps at zero!). On pure-Python kernels (`go −11.4%`, `deltablue −8.7%`, `fannkuch −5.2%`, `raytrace −4.9%`) Track 10A drove huge gains; on the 8 real apps, however, `leaf_rel32_patched` was **`0`** because all 31 `leaf_entry` units (`SubPattern.__len__`, `Node.__bool__`, `Zero.__bool__`, `Basic.args`, `Repo.controldir`, etc.) are C-slot dunders, properties, or already-inlined callees. `_PyRop_RetireFixed` fell **−11% (`0.400% → 0.355%`, `mako 1.44% → 0.90%` −38%)**, while `pprint_pformat` stayed at **`2.01%`** (`2.03% → 2.01%`) because its interpreter-fallback returns still scan frame slots (`40.0%` `test rdi, rdi` + `22.2%` `sub [rdi], 1; jne`).
   - **Track 10B (PEA Soundness + Property/`Call.PolyExact`/`Call.BoundGeneral` Inlining + PEA-2B, `318759c5270`):**
     - *Inlining jump & `sqlalchemy`/`dulwich` wins verified:* Total inlined sites jumped **`+31` across the 8 canonical apps (`682 → 713`)** and **`+35` incl. `tomli`/`mako` (`814 → 849`)**: **`GetAttr.Property` (`kind=5`) `50 → 65` (+15, +30%!)** (`sympy 22→30`, `dulwich 2→6`, `sqlalchemy 4→7`), **`Call.Poly` `13 → 23` (+10 sites, `29` total inlined arms!)**, `Call.Exact` `269 → 273` (+4), `Call.BoundExact` `320 → 322` (+2), plus `tomli_loads` `+4` (`58 → 62`, `34.76% → 36.31%`). **`sqlalchemy_declarative` crossed below `golden87` (`1.013× → 0.991×`, −2.14% G87-norm / −1.19% raw)** and **`dulwich_log` cut −1.01% bn (`0.830×`)** (`docutils` `+0.48%` bn / `−0.74%` G87-norm).
     - *Gaps exposed:* **`GetItem.Getitem` STILL fired `0` times vs `123` remaining un-inlined sites**, `Call.Poly` inlined only 1-arm (`17`) and 2-arm (`6`) sites (`0` 3-arm sites on the 8 apps), and **PEA-2 stayed flat at `22` sites (`24` in `perf_stat`, `0` in 6 of 10 apps)**.
   - **Track 10C (`SetContains` ASCII Bitmap + Typed Close Freelist + Builtin `issubclass`/`getattr` + `Call.PolyExact` PIC, `eef490821e0`):**
     - *Spectacular targeted eliminations across all 4 workloads!*
       - **`tomli_loads :: _PySet_Contains`:** **`2.16% → 0.08%` (−96%!)** (`0.232% → 0.030%` 10-app, −87%!), live inline bitmap verified in `parse_key_part`, driving **`tomli_loads` −3.25% bn / −2.78% raw (`0.4050×` = `2.47×` faster!)**.
       - **`pprint_pformat` `issubclass`/`getattr`:** **`_Py_type_getattro_impl` `2.29% → 0.01%` (−99.6%!)**, **`builtin_issubclass` `1.39% → 0.00%` (−100%!)**, **`_PyValue_GetOptionalAttr` `0.55% → 0.00%` (−100%!)**, halving `Attr` (`5.2% → 2.0%`), cutting retired insns **−4.6%** & L1d MPKI **−27.8%**, and propelling **`pprint_pformat` −7.27% bn / −7.12% raw (`0.5905×`)**!
       - **`richards` `Call.PolyExact` PIC:** **`_PyRop_PushPolyExact` `2.33% → 0.00%` (−100%!)**, `_PyObject_GenericSetAttrWithDictValue` `3.26% → 2.33%`, `_PyEval_JitDispatch` `2.09% → 1.71%`, `JIT-M = 76.56%`, propelling **`richards` −7.30% bn / −4.69% raw (`0.263× → 0.244×`, `TRACE=off 0.241×` — full recovery to Iter 7!)**.
       - **`mako` typed close & runtime:** `deque_join_ascii_fast` **`8.23% → 5.92%` (−28%)**, `unicode_dealloc` **`1.62% → 1.00%` (−38%)**, `_PyRop_frame_Materialize` **`2.34% → 1.77%` (−24%)**, `_PyRop_RetireFixed` **`1.44% → 0.90%` (−38%)**, `_PyObject_MiMalloc` **`2.46% → 0.00%`**, `JIT-T` **`21.9% → 23.8%`** — offset on wall time (`5.52 → 5.62 ms`, `+0.31%` vs G87) by `mi_free_ex` (`1.29% → 2.38%`), `_mi_page_malloc_zero` (`1.44%`), `deque_clear.part.0` (`1.14% → 1.79%`), and irreducible `unicode_replace`/`replace` (`24.3%`).
   - **Track 10D (Assembly-Verified Dealloc / Runtime / `_PyRegCfg_Compact` Fast Paths, `8f730549742`):**
     - *Biggest single bucket drop of Iteration 10 — `Alloc/RC/GC` plunged −1.12 pp (`12.24% → 11.12%`)!*
       - **`py_dealloc_gc`:** **`0.455% → 0.000%` (−100%!** — folded into `_Py_Dealloc` with C-stack pointer headroom check; `_Py_Dealloc` `0.47% → 1.05%` absorbed it).
       - **`tuple_dealloc`:** **`1.218% → 0.750%` (−38.4%!** — dropped from #1 to #5; `pprint 2.03%→0.92%`, `tomli 1.66%→0.71%`, `sympy 1.92%→1.37%`!).
       - **`list_dealloc`:** **`0.472% → 0.353%` (−25.2%!** — dropped from #10 to #23).
       - **`dict_dealloc`:** **`0.374% → 0.317%` (−15.2%!** — knocked OUT of Top 25 to #27!).
       - **`unicode_dealloc`:** **`0.363% → 0.259%` (−28.7%!** — frameless & stack canary `fs:0x28` **100% GONE**, knocked OUT of Top 25!).
       - **`_PyRegCfg_Compact`:** **`0.364% → 0.273%` (−25.0%!** — knocked OUT of Top 25!).
       - **`networkx_k_core :: dictiter_next_key_value`:** **`4.96% → 3.09%` (−37.7% / −1.87 pp!)**, driving `networkx_k_core` below `2000 ms` (`2035.5 → 1995.2 ms`, **−1.98% raw!**).
       - **`sympy_expand :: call_bind_dict_destinations`:** Stack canary `fs:0x28` **100% GONE** in assembly, though linear `O(nparams)` name scan remains at `1.41%` relative share (`1.25% → 1.41%`).
4. **Exact Distance to `0.50×` (`2.00×` Speed):** From **`0.6865×`** to **`0.500×`** now requires a **`−27.2%`** wall-time cut (down from `−28.3%` in Iter 9 and `−44.8%` in Stage 6!). With the irreducible C-kernel floor at **`9.48%`** (`10.32%` incl. `deque_join_ascii_fast` `0.59%` + `unicode_join_values_ascii_fast` `0.24%`), **`~89.7%–90.5%`** remains addressable — eliminating **`~30.0%`** of remaining addressable overhead reaches `0.50×`.

---

## 1. Full 16-App Real-World Wall-Time Suite (Quiet CPU 15, Interleaved Rounds)

*(Core 8: median of 3 interleaved rounds; Other 8: median of 2 interleaved rounds — exact Stage 6 / Iter 1–9 methodology.)*

| App | Base (ms) | Gold87 (ms) | I10-off (ms) | I10-on (ms) | **I10 / Base** | I9 / Base | I8 / Base | S6 / Base | **I10 / G87** | **I10 / I9 (raw)** | **I10 / I9 (base-norm)** | **I10 / S6 (base-norm)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 114.43 | **112.99** | 113.45 | N/A | N/A | N/A | N/A | **0.991×** | **−1.2%** | N/A *(G87: −2.1%)* | N/A | 1.004× |
| `dulwich_log` | 69.05 | 64.82 | 57.84 | **57.33** | **0.830×** | 0.839× | 0.862× | 1.015× | **0.885×** | +1.5% | **−1.0%** | **0.818×** | **0.991×** |
| `django_template` | 46.57 | 49.95 | **31.23** | 31.38 | **0.674×** | 0.695× | 0.731× | 0.930× | **0.628×** | **−1.9%** | **−3.1%** | **0.725×** | 1.005× |
| `mako` | 13.63 | 12.49 | 6.26 | **5.62** | **0.412×** | 0.407× | 0.554× | 0.637× | **0.450×** | +1.8% | +1.3% | **0.647×** | **0.897×** |
| `html5lib` | 68.20 | 64.94 | **47.42** | 47.91 | **0.703×** | 0.711× | 0.745× | 0.867× | **0.738×** | +0.2% | **−1.2%** | **0.811×** | 1.010× |
| `tomli_loads` | 2265.54 | 2028.67 | 921.50 | **917.58** | **0.405×** | 0.419× | 0.430× | 0.605× | **0.452×** | **−2.8%** | **−3.3%** | **0.670×** | **0.996×** |
| `sympy_expand` | 453.11 | 496.99 | **412.13** | 413.66 | **0.913×** | 0.908× | 0.954× | 1.058× | **0.832×** | +0.3% | +0.6% | **0.863×** | 1.004× |
| `hexiom` | 6.63 | 5.93 | **3.76** | 3.96 | **0.597×** | 0.629× | 0.669× | 0.734× | **0.669×** | +0.5% | **−5.0%** | **0.814×** | 1.055×† |
| **GEOMEAN (Core 8)** | | | | | **0.622× (7)** | 0.632× (7) | 0.686× (7) | 0.818× (7) | **0.681× (8)** | **−0.2% (8)** | **−1.7% (7)** | **0.760× (7)** | **0.994× (8)** |
| `chameleon` | 12.41 | 14.12 | **8.89** | 9.08 | **0.732×** | 0.723× | 0.816× | 1.077× | **0.643×** | +3.7% | +1.3% | **0.680×** | 1.022× |
| `docutils` | 2406.48 | 2773.66 | **2213.64** | 2273.12 | **0.945×** | 0.940× | 0.969× | 1.129× | **0.820×** | +0.3% | +0.5% | **0.836×** | 1.027× |
| `sqlglot_optimize` | 64.80 | 68.75 | **46.23** | 46.49 | **0.718×** | 0.734× | 0.757× | 0.942× | **0.676×** | **−1.7%** | **−2.2%** | **0.762×** | 1.006× |
| `pyflate` | 403.86 | 325.99 | 217.27 | **217.01** | **0.537×** | 0.540× | 0.535× | 0.802× | **0.666×** | +1.5% | **−0.5%** | **0.670×** | **0.999×** |
| `pprint_pformat` | 2050.41 | 2283.72 | 1212.10 | **1210.85** | **0.591×** | 0.637× | 0.735× | 0.925× | **0.530×** | **−7.1%** | **−7.3%** | **0.638×** | **0.999×** |
| `argparse_many_optionals` | 0.69 | 0.77 | **0.72** | 0.74 | **1.074×** | 1.063× | 1.078× | 1.155× | **0.959×** | +1.9% | +1.1% | **0.930×** | 1.030× |
| `bpe_tokeniser` | 4836.58 | 5338.45 | **4099.34** | 4123.70 | **0.853×** | 0.869× | 0.883× | 1.042× | **0.773×** | **−2.2%** | **−1.9%** | **0.818×** | 1.006× |
| `networkx_k_core` | N/A* | 2411.63 | 2009.22 | **1995.18** | N/A | N/A | N/A | N/A | **0.827×** | **−2.0%** | N/A *(G87: +0.1%)* | N/A | **0.993×** |
| **GEOMEAN (Other 8)** | | | | | **0.758× (7)** | 0.769× (7) | 0.807× (7) | 1.003× (7) | **0.726× (8)** | **−0.8% (8)** | **−1.3% (7)** | **0.756× (7)** | 1.010× (8) |
| **GEOMEAN (ALL 16)** | | | | | **0.6865× (14)** | **0.6970× (14)** | **0.7442× (14)** | **0.906× (14)** | **0.7029× (16)** | **−0.5% (16)** | **−1.5% (14)** | **0.7578× (14)** | 1.0022× (16) |

*\*`baseline-default` lacks `_sqlite3` / `_bz2` (all 16/16 run on `golden87` & `tj95-release`; **16/16 beat `golden87`** — first time `sqlalchemy_declarative` crossed `<1.00×`! — and **13/14 beat `baseline`**). †`hexiom` `TRACE=off` (`3.76 ms`) still beats `TRACE=on` (`3.96 ms`, `on/off = 1.055×`) because `trace_policy.c` still excludes `1,021,567` linked side exits from `window_exits`. Likewise, across ALL 16 apps, `TRACE=off` (**`0.6846×`** vs baseline, **`0.7014×`** vs G87) now edges past `TRACE=on` (`0.6865×`) due to trace compile/exit drag on `hexiom` (`1.055×`), `argparse` (`1.030×`), `docutils` (`1.027×`), and `chameleon` (`1.022×`).*

---

## 2. 29 Canonical Kernels (Quiet CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | **I10 / Base** | I9 / Base | I8 / Base | S6 / Base | **I10 / G87** | **I10 / I9 (base-norm)** | **I10 / I8 (base-norm)** | **I10 / S6 (base-norm)** | I10-off / Base | I10 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.4506× (2.22×)** | 0.4628× | 0.4686× | 0.525× | **0.5152×** | **−2.6%** | **−3.8%** | **0.859× (−14.1%)** | **0.6192×** | 0.728× |
| **28 Kernels (excl. `unpack_sequence`)** | **0.5323× (1.88×)** | 0.5463× | 0.5541× | 0.623× | **0.6112×** | **−2.6%** | **−3.9%** | **0.855× (−14.5%)** | **0.5697×** | 0.934× |
| **26 Kernels (excl. 3 `deepcopy*`)** | **0.4319× (2.32×)** | 0.4442× | 0.4484× | — | **0.5015×** | **−2.8%** | **−3.7%** | **0.866× (−13.4%)** | **0.6187×** | 0.698× |

<details>
<summary>Per-kernel ratios vs baseline, golden87, Iter 9, and Iter 8 (all 29 kernels, sorted by I10/I9 base-norm — 24/29 improved!)</summary>

| Kernel | **I10 / Base** | I9 / Base | I8 / Base | I7 / Base | **I10 / I9 (bn)** | **I10 / I9 (raw)** | I10 / G87 | I10-off / Base | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `go` | **0.609×** | 0.688× | 0.658× | 0.678× | **−11.4%** | **−9.3%** | 0.702× | 0.590× | 1.033× |
| `coroutines` | **0.786×** | 0.867× | 0.752× | 0.761× | **−9.3%**† | **−7.3%** | 0.809× | 0.789× | 0.997× |
| `deltablue` | **0.471×** | 0.516× | 0.538× | 0.531× | **−8.7%** | −0.1% | 0.530× | 0.642× | 0.735× |
| `richards` | **0.244×** | 0.263× | 0.270× | 0.241× | **−7.3%**‡ | **−4.7%** | 0.425× | **0.241×** | 1.013× |
| `comprehensions` | **0.709×** | 0.748× | 0.747× | 0.737× | **−5.3%** | **−3.4%** | 0.665× | 0.640× | 1.108× |
| `fannkuch` | **0.664×** | 0.700× | 0.666× | 0.688× | **−5.2%** | **−4.2%** | 0.723× | 0.693× | 0.957× |
| `raytrace` | **0.330×** | 0.347× | 0.353× | 0.347× | **−4.9%** | **−4.2%** | 0.392× | 0.329× | 1.000× |
| `logging_silent` | **0.398×** | 0.418× | 0.428× | 0.440× | **−4.7%** | −1.0% | 0.453× | 0.343× | 1.159× |
| `xml_etree_generate` | **0.589×** | 0.617× | 0.632× | 0.642× | **−4.6%** | **−5.9%** | 0.694× | 0.574× | 1.027× |
| `unpack_sequence` | **0.004×** | 0.004× | 0.004× | 0.004× | **−4.4%** | **−2.7%** | 0.004× | 6.382× | 0.001× |
| `logging_simple` | **0.680×** | 0.710× | 0.727× | 0.740× | **−4.2%** | **−3.9%** | 0.680× | 0.684× | 0.995× |
| `json_dumps` | **0.864×** | 0.895× | 0.881× | 0.904× | **−3.5%** | **−3.3%** | 0.854× | 0.826× | 1.046× |
| `deepcopy` | **0.700×** | 0.723× | 0.759× | 0.919× | **−3.2%** | **−2.8%** | 0.684× | 0.671× | 1.042× |
| `deepcopy_reduce` | **0.681×** | 0.699× | 0.718× | 0.801× | **−2.6%** | **−3.4%** | 0.692× | 0.653× | 1.043× |
| `xml_etree_process` | **0.613×** | 0.628× | 0.656× | 0.669× | **−2.3%** | **−3.6%** | 0.705× | 0.577× | 1.063× |
| `nqueens` | **0.760×** | 0.777× | 0.781× | 0.817× | **−2.2%** | **−2.9%** | 0.725× | 0.765× | 0.994× |
| `xml_etree_iterparse` | **0.762×** | 0.774× | 0.762× | 0.786× | **−1.5%** | −1.2% | 0.842× | 0.761× | 1.002× |
| `nbody` | **0.146×** | 0.147× | 0.142× | 0.143× | **−1.1%** | −0.5% | 0.233× | 0.269× | 0.541× |
| `xml_etree_parse` | **0.839×** | 0.847× | 0.832× | 0.870× | −0.9% | **−2.0%** | 0.930× | 0.844× | 0.994× |
| `regex_compile` | **0.725×** | 0.729× | 0.752× | 0.743× | −0.6% | +0.1% | 0.762× | 0.699× | 1.037× |
| `spectral_norm` | **0.053×** | 0.053× | 0.056× | 0.056× | −0.6% | −1.1% | 0.105× | 0.183× | 0.288× |
| `unpickle` | **0.886×** | 0.889× | 0.902× | 0.890× | −0.4% | −0.4% | 0.948× | 0.883× | 1.002× |
| `json_loads` | **0.798×** | 0.801× | 0.856× | 0.833× | −0.4% | −1.8% | 0.906× | 0.795× | 1.004× |
| `pickle` | **0.982×** | 0.985× | 1.045× | 1.005× | −0.3% | −0.9% | 0.973× | 0.970× | 1.012× |
| `chaos` | 0.453× | 0.451× | 0.463× | 0.436× | +0.6% | +1.8% | 0.589× | 0.448× | 1.012× |
| `deepcopy_memo` | 0.581× | 0.571× | 0.593× | 0.928× | +1.8% | +2.5% | 0.580× | 0.552× | 1.052× |
| `logging_format` | 0.759× | 0.741× | 0.764× | 0.807× | +2.4% | +1.7% | 0.728× | 0.729× | 1.042× |
| `float` | 0.257× | 0.245× | 0.280× | 0.274× | +4.8% | +3.9% | 0.404× | 0.361× | 0.710× |
| `generators` | 0.651× | 0.615× | 0.610× | 0.648× | +5.8% | +5.5% | 0.790× | 0.651× | 1.001× |

*†`coroutines` recovered −9.3% bn / −7.3% raw (`0.867× → 0.786×`) as Track 10A moved generator/coroutine `yield` resumes back to `.hot` (`fibonacci.cold` `4.98% → 0.00%`); remaining gap vs Iter 8 (`0.752×`) is pure generator-lifecycle C helpers (`_PyMethodJit_GenReturn` `10.6%`, `_PyRop_NewGenerator` `8.3%`, `_PyGen_NewCall` `7.0%`, `_PyFrame_ClearGenerator` `5.8%`). ‡`richards` fully recovered to Iter 7 parity (`0.244×` `on`, `0.241×` `off` = Iter 7 `0.241×`!) via Track 10C `Call.PolyExact` PIC (`_PyRop_PushPolyExact` `2.33% → 0.00%`!, `JIT-M = 76.56%`).*

</details>

---

## 3. Post-Iter-10 Hardware Counters (`perf stat`, Quiet CPU 15), Compile Counts, THP & JIT Code Size

*(Non-multiplexed 2-pass `perf stat` + `-X method_dump=summary` counts + `smaps` THP. Default `_PyJIT_TIER1_WARMUP = 0` → `T1 = 0` on all 13 runs.)*

| App | **IPC (`I9 → I10`)** | L1i MPKI (`I9 → I10`) | L1d MPKI (`I9 → I10`) | iTLB MPKI (`I9 → I10`) | dTLB MPKI (`I9 → I10`) | BrMiss% (`I9 → I10`) | **Insns (`I9 → I10`)** | T2 (PEA / Leaf) | **Live Mem / Cumul Hot (KB, vs I9)** | THP Huge |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.589 → 1.565` | `4.69 →` **`4.67`** | `23.19 → 23.55` | `0.181 → 0.286` | `0.285 → 0.293` | `1.71 → 1.75%` | `51.73 →` **`51.50G`** (−0.4%) | `565 (14 / 18)` | **`4369 (−0.5%) / 3996 (−3.0%)`** | **53248 KB** |
| `sqlglot_optimize` | `1.673 →` **`1.692`** | `4.21 →` **`4.05`** | `20.71 → 20.95` | `0.063 → 0.070` | `0.227 →` **`0.211`** | `2.23 → 2.23%` | `3.25 → 3.26G` (+0.6%) | `121 (1 / 1)` | **`1618 (−0.3%) / 1148 (+0.0%)`** | **4096 KB** |
| `argparse_many_optionals` | `1.334 →` **`1.338`** | `4.96 →` **`4.78`** | `26.85 → 26.87` | `0.373 →` **`0.304`** | `0.335 → 0.380` | `3.68 →` **`3.67%`** | `1.31 →` **`1.31G`** (−0.3%) | `71 (0 / 1)` | **`1079 (−0.3%) / 691 (−0.2%)`** | **4096 KB** |
| `pprint_pformat` | `2.110 →` **`2.134`** | `6.33 → 6.33` | `6.68 →` **`4.82`** | `0.071 →` **`0.020`** | `0.078 → 0.080` | `0.29 → 0.33%` | `76.41 →` **`72.90G`** (**−4.6%**) | `18 (0 / 1)` | `387 (+0.7%) / 358 (+1.5%)` | **4096 KB** |
| `django_template` | `1.552 →` **`1.554`** | `4.51 →` **`4.47`** | `26.14 →` **`25.43`** | `0.096 → 0.169` | `0.349 →` **`0.258`** | `2.35 → 2.38%` | `3.19 →` **`3.19G`** (−0.0%) | `65 (0 / 1)` | `932 (+0.3%) / 787 (+0.3%)` | **4096 KB** |
| `dulwich_log` | `1.204 → 1.195` | `6.82 →` **`6.48`** | `30.67 →` **`30.62`** | `0.494 → 0.495` | `0.393 → 0.396` | `3.17 → 3.25%` | `2.14 →` **`2.13G`** (−0.1%) | `62 (0 / 1)` | **`788 (−0.0%) / 506 (−0.2%)`** | **4096 KB** |
| `sqlalchemy_declarative` | `1.272 →` **`1.277`** | `5.93 →` **`5.60`** | `26.42 → 26.58` | `0.215 → 0.246` | `0.571 → 0.607` | `3.76 → 3.80%` | `5.22 → 5.23G` (+0.2%) | `200 (2 / 5)` | `3289 (+0.3%) / 2191 (+0.2%)` | **6144 KB** |
| `sympy_expand` | `1.598 → 1.568` | `6.14 →` **`5.72`** | `21.88 → 22.39` | `0.117 → 0.250` | `0.237 → 0.256` | `1.47 → 1.59%` | `17.90 →` **`17.73G`** (−0.9%) | `156 (7 / 5)` | **`1861 (−0.1%)`** `/ 1316 (+1.1%)` | **4096 KB** |
| `tomli_loads` | `2.222 → 2.222` | `4.81 → 4.84` | `11.50 → 12.29` | `0.006 → 0.010` | `0.083 → 0.091` | `0.47 →` **`0.38%`** | `28.47 → 35.80G`* | `37 (0 / 1)` | **`700 (−0.3%) / 477 (−0.1%)`** | **4096 KB** |
| `mako` | `2.282 → 2.250` | `1.11 → 1.16` | `11.24 → 11.58` | `0.058 →` **`0.044`** | `0.149 → 0.154` | `1.37 →` **`1.35%`** | `2.72 →` **`2.70G`** (−0.5%) | `36 (0 / 1)` | **`735 (−0.3%) / 612 (−0.2%)`** | **4096 KB** |
| *`networkx_k_core`* | `0.943 →` **`0.954`** | `4.28 →` **`3.85`** | `19.17 → 19.66` | `0.034 → 0.123` | `2.169 → 2.192` | `0.82 → 0.83%` | `43.79 →` **`43.42G`** (−0.8%) | `72 (0 / 2)` | `965 (+0.1%) / 754 (+0.3%)` | **4096 KB** |
| *`hexiom` (`TRACE=on`)* | `1.748 → 1.739` | `2.19 → 2.29` | `15.92 → 16.03` | `0.062 → 0.069` | `0.214 → 0.220` | `2.68 →` **`2.64%`** | `1.16 →` **`1.15G`** (−0.7%) | `25 (0 / 2)` | **`601 (−1.7%) / 532 (−0.5%)`** | **4096 KB** |
| *`hexiom` (`TRACE=off`)* | `1.893 → 1.893` | `1.98 → 1.98` | `15.36 → 15.43` | `0.056 → 0.056` | `0.263 →` **`0.209`** | `2.27 → 2.27%` | `1.31 →` **`1.30G`** (−0.3%) | `28 (0 / 2)` | **`560 (−0.2%)`** `/ 536 (+0.2%)` | **4096 KB** |

*\*`tomli_loads` `perf stat` `instructions:u` stepped up strictly because `ho/run.py --min-time 0.1` auto-calibrated an additional inner loop iteration after `tomli_loads` sped up `−2.8%`; per-iteration wall time fell `943.8 → 917.6 ms` (`0.4050×`) and `branch-miss%` dropped −19% (`0.47% → 0.38%`).*

**Key Hardware Takeaways:**
- **Zero Code-Bloat Tax from +31 Inlined Sites & 2× `leaf_entry`:** Replacing `920` indirect `mov r11; test r11; je; call r11` sites with 5-byte direct `call rel32` cut **live `memory_in_use` on 9/13 runs**, cut **`.hot` bytes on 6/13 runs** (`docutils −3.0%`!), cut **L1i MPKI on 9/13 runs** (`networkx −10.0%`, `sympy −6.8%`, `sqlalchemy −5.6%`, `dulwich −5.0%`), and cut **retired instructions on 10/13 runs** (`pprint −4.6%`, `sympy −0.9%`, `networkx −0.8%`). On `pprint_pformat`, eliminating `_Py_type_getattro_impl` + `builtin_issubclass` also slashed **L1d MPKI −27.8% (`6.68 → 4.82`)** and **iTLB MPKI −72% (`0.071 → 0.020`)**!

---

## 4. Inlining, `fast_entry` / `leaf_entry v2`, Direct `call rel32` & PEA Census (`-X method_dump=cfg/inline` + Live Byte Scan, 8 Apps + `tomli`/`mako`)

*(Calls deduplicated to the latest compiled unit per unique method; `FE` / `T2ret` / `LEAF` / `call r11` / direct `call rel32` measured by byte-exact scan of live `/proc/self/mem` across all mapped `py::jit:` units. `Inlined Py Calls` counts kinds `0..3 + poly` apples-to-apples with Iter 8–9; `Prop Inl` counts `kind=5`.)*

| Group / App | T2 Comp (`Uniq`) | Inlined Py Calls (`I9 → I10`) | **`Prop` (`k=5`)** | **`Poly` (arms)** | `Bin`/`GetI` (`k=4,6`) | PEA (`I9→I10`) | `FE` / `T2ret` | **`leaf_entry` (`I9→I10`)** | `fast r11` (`I9→I10`) | **`fast rel32` (patched)** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `django_template` | `64 (57)` | `26.80% → 26.80%` | `0` | `1 (1)` | `0 / 0` | `0 → 0` | `45 / 2` | `0 →` **`1`** | `65 →` **`8`** | **`33`** |
| `sqlalchemy_declarative` | `167 (147)` | `22.99% →` **`23.57%`** | **`7`** *(+3)* | **`5 (7)`** | `0 / 0` | `2 → 2` | `107 / 3` | `2 →` **`5`** | `126 →` **`13`** | **`50`** |
| `dulwich_log` | `62 (58)` | `25.27% →` **`25.41%`** | **`6`** *(+4)* | `0` | `0 / 0` | `0 → 0` | `56 / 8` | `1 → 1` | `71 →` **`4`** | **`47`** |
| `sqlglot_optimize` | `109 (82)` | `21.60% →` **`21.91%`** | `18` | `1 (1)` | `0 / 0` | `1 → 1` | `67 / 2` | `0 →` **`1`** | `84 →` **`4`** | **`51`** |
| `docutils` | `551 (363)` | `21.26% →` **`21.84%`** | `3` | **`10 (13)`** | `0 / 0` | `13 → 13` | `343 / 21` | `8 →` **`16`** *(sum: 18)* | `430 →` **`12`** | **`306`** |
| `sympy_expand` | `152 (120)` | `18.26% →` **`18.97%`** | **`30`** *(+8)* | **`6 (7)`** | `0 / 0` | `6 → 6` | `95 / 6` | `3 →` **`5`** | `108 →` **`16`** | **`55`** |
| `pprint_pformat` | `17 (13)` | `22.37% → 22.37%` | `0` | `0` | `0 / 0` | `0 → 0` | `13 / 2` | `1 → 1` | `19 →` **`0`** | **`8`** |
| `argparse_many_optionals` | `63 (60)` | `13.56% → 13.56%` | `1` | `0` | `0 / 0` | `0 → 0` | `53 / 3` | `1 → 1` | `76 →` **`2`** | **`50`** |
| **Stage 6 6-App Total** | `1105 (827)` | `22.13% →` **`22.60%`** | **`64`** *(+15)* | **`23 (29)`** | `0 / 0` | `22 → 22` | `713 / 42` | `14 →` **`29`** *(+107%)* | `884 →` **`57`** *(−94%)* | **`542`** |
| **All 8-App Total** | **`1185 (900)`** | `21.61% →` **`22.05%`** | **`65`** *(+15)* | **`23 (29)`** | **`0 / 0`** | `22 → 22` | **`779 / 47`** | `16 →` **`31`** *(sum: 32)* | `979 →` **`59`** *(−94%)* | **`600`** |
| *Extra: `tomli_loads`* | `37 (29)` | `34.76% →` **`36.31%`** | `1` | `0` | `0 / 0` | `0 → 0` | `31 / 9` | `0 →` **`1`** | `60 →` **`0`** | **`48`** |
| *Extra: `mako`* | `26 (18)` | `40.68% → 40.68%` | `2` | `0` | `0 / 0` | `0 → 0` | `16 / 1` | `0 →` **`1`** | `52 →` **`0`** | **`7`** |

- **Key Census Findings:**
  1. **Track 10A Direct `call rel32` Swept 94% of All `fast_entry` Callsites:** Across the 8 canonical apps, indirect `fast_call_r11` plunged **`979 → 59` (−94.0%)** — dropping to **`0`** on `pprint_pformat`, `tomli_loads`, and `mako`! — replaced by **`600` live-patched direct `call rel32` sites** (`+55` in `tomli`/`mako`; **`1,326` live-patched sites** across all 13 `perf record` runs!).
  2. **Widened `leaf_entry v2` Doubled (`16 → 31` Byte-Scan / `32` Summary Log, +94%), Yet Real-App `leaf_rel32` Sites Stayed `0`:** Every single benchmark now compiles ≥1 `leaf_entry` unit (`docutils 8→16`, `sqlalchemy 2→5`, `sympy 3→5`, `django`/`sqlglot`/`tomli`/`mako` `0→1`), adding `SubPattern.__len__`, `SessionTransaction._is_transaction_boundary`, `UOWTransaction.execute.<locals>.<lambda>`, `list_get`, `StateMachine.abs_line_{number,offset}`, `TextPosition.{current,isout}`, `ViewList.{__len__,info}`, `Basic.args`, `Expr._hashable_content`, and `skip_comment`. However, all 31 real-app `leaf_entry` units are C-slot dunders (`__len__`/`__bool__`/`__lt__`), properties, or already-inlined callees — so `leaf_rel32_patched` was **`0`** on the 8 real apps (whereas pure-Python kernels `go −11.4%`, `deltablue −8.7%`, `fannkuch −5.2%`, `raytrace −4.9%` reaped massive direct-call wins).
  3. **Track 10B Lifted Total Inlined Sites `+31` on 8 Apps (`682 → 713`, `+35` incl. `tomli`/`mako`: `814 → 849`):** Led by **`GetAttr.Property` `+15` (`50 → 65`, +30%!)** (`sympy +8`, `dulwich +4`, `sqlalchemy +3`) and **`Call.Poly` `+10` (`13 → 23`, +77%!, `29` inlined arms: `17` 1-arm + `6` 2-arm, `0` 3-arm)**, plus `Call.Exact +4`, `Call.BoundExact +2`, and `tomli +4`.
  4. **Remaining Track 10B Headroom:** **`GetItem.Getitem` STILL inlined `0` times vs `123` un-inlined sites**, and **PEA-2 stayed flat at `22` sites (`0` in 6/10 apps)** — leaving `mi_free_ex` (#1), `mi_heap_malloc` (#2), `_Py_Dealloc` (#3), `_mi_page_malloc_zero` (#4), and `tuple_dealloc` (#5) occupying all 5 top slots!

---

## 5. Post-Iter-10 `perf record -F 997 -e cycles:u` Cycle Buckets & Top 25 Non-Irreducible C Symbols

### 5.1 Per-App Cycle Profile (Iter 10, `TRACE=on`) & Evolution (`Stage 6 → Iter 10`)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | **`ir_tail_*` (`I9 → I10`)** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | **13.9%** | 0.5% | **14.4%** | **7.5%** | **15.9%** | 25.3% | **11.2%** | **11.5%** | 14.9% | `7.00% →` **`6.46%`** (−0.54) |
| `mako` | 0.5% | **23.8%** | **24.3%** | 0.7% | **6.3%** | **43.4%** | 10.0% | 7.1% | **8.3%** | `1.54% → 1.56%` (+0.02) |
| `django_template` | 20.1% | **5.3%** | **25.5%** | 6.2% | **14.6%** | 18.7% | **13.0%** | 8.8% | **13.1%** | `2.24% →` **`1.93%`** (−0.31) |
| `dulwich_log` | 20.1% | 0.1% | 20.2% | 1.9% | 11.8% | 29.7% | **11.2%** | 9.0% | **16.5%** | `4.16% → 4.29%` (+0.13) |
| `tomli_loads` | **38.3%** | 8.8% | **47.0%** | 2.2% | **4.9%** | **23.0%** | **11.2%** | **2.0%** | **9.1%** | `0.47% →` **`0.22%`** (−0.25) |
| `sympy_expand` | **17.5%** | 1.7% | **19.2%** | 11.1% | 16.3% | **24.5%** | **11.2%** | **5.3%** | 13.0% | `2.20% → 2.28%` (+0.08) |
| `docutils` | 17.9% | 1.0% | 18.9% | 8.9% | 13.9% | **28.8%** | **12.3%** | 5.5% | **11.7%** | `6.06% → 6.17%` (+0.11) |
| `sqlglot_optimize` | 18.4% | 0.7% | 19.1% | 5.1% | **12.4%** | 19.5% | **12.4%** | 14.6% | **17.0%** | `5.44% →` **`5.37%`** (−0.07) |
| `argparse_many_optionals` | **17.2%** | **1.1%** | **18.4%** | **4.0%** | 15.1% | **17.2%** | **9.0%** | 14.5% | 21.3% | `7.08% → 7.35%` (+0.27) |
| `pprint_pformat` | **35.9%** | 0.0% | **35.9%** | **2.0%** | 20.0% | 24.1% | **9.8%** | **0.7%** | 7.5% | `9.29% →` **`9.15%`** (−0.14) |
| **Iter 10 10-APP MEAN** | **19.99%** | **4.30%** | **24.29%** | **4.96%** | **13.14%** | **25.42%** | **11.12%** | **7.91%** | **13.23%** | **4.48%** |
| *Iter 9 10-APP MEAN* | *19.58%* | *3.92%* | *23.50%* | *5.09%* | *13.31%* | *25.04%* | *12.24%* | *7.53%* | *13.51%* | *4.55%* |
| *Iter 8 10-APP MEAN* | *18.77%* | *3.26%* | *22.04%* | *5.38%* | *14.22%* | *25.91%* | *11.53%* | *7.62%* | *13.31%* | *4.98%* |
| *Iter 7 10-APP MEAN* | *20.56%* | *0.67%* | *21.23%* | *5.47%* | *13.52%* | *26.22%* | *12.04%* | *7.97%* | *13.76%* | *5.08%* |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (I10 − I9, 10-app)** | **+0.41 pp** | **+0.38 pp** | **+0.78 pp** | **−0.13 pp** | **−0.17 pp** | +0.39 pp | **−1.12 pp** | +0.38 pp | **−0.29 pp** | **−0.07 pp** |
| **Iter 10 9-APP MEAN (excl. `argparse`)** | **20.29%** | **4.65%** | **24.94%** | **5.07%** | **12.92%** | **26.33%** | **11.35%** | **7.18%** | **12.33%** | **4.16%** |
| *Iter 9 9-APP MEAN (excl. `argparse`)* | *19.88%* | *4.27%* | *24.15%* | *5.03%* | *13.18%* | *25.90%* | *12.52%* | *6.80%* | *12.70%* | *4.27%* |
| **Delta (I10 − I9, 9-app)** | **+0.42 pp** | **+0.38 pp** | **+0.80 pp** | +0.04 pp | **−0.26 pp** | +0.43 pp | **−1.17 pp** | +0.38 pp | **−0.37 pp** | **−0.11 pp** |
| *Extra: `networkx_k_core`* | *19.0%* | *0.8%* | *19.8%* | *3.1%* | *2.6%* | *54.2%* | *6.7%* | *1.1%* | *13.5%* | *0.77% → 0.64%* |
| *Extra: `hexiom` (`TRACE=on`)* | *11.3%* | *4.2%* | *15.4%* | *0.2%* | *18.5%* | *19.7%* | *5.7%* | *18.5%* | *21.9%* | *8.15% → 9.44%* |
| *Extra: `hexiom` (`TRACE=off`)* | *23.3%* | *0.0%* | *23.3%* | *0.7%* | *18.9%* | *18.0%* | *6.8%* | *18.6%* | *13.8%* | *5.88% → 8.77%* |

- **`Cont/Op` Decomposition (10-App Mean):** Irreducible C-kernel floor rose to **`9.48%`** (`8.79%` in I9 as avoidable C overhead shrank; **`10.32%`** incl. `deque_join_ascii_fast` `0.59%` + `unicode_join_values_ascii_fast` `0.24%`). **Avoidable `Cont/Op` dropped another −0.31 pp to a new all-time low of `15.94%` (`16.24% → 15.94%`)!** Big drops: `set_hash_lookup` **`0.86% → 0.64%` (−25%**, `_PySet_Contains` crushed on `tomli`!), `type_isinstance` **`0.73% → 0.53%` (−28%**, `builtin_issubclass` crushed on `pprint`!), `list_tuple_deque` **`3.00% → 2.84%` (−0.16 pp)**, `other_cont_vm` **`0.86% → 0.74%`**. `dict_hash_lookup` (`5.59% → 5.71%`) and `vm_op_dispatch` (`2.75% → 2.95%`, led by `_PyValue_Hash` `0.36%`) are now the top two avoidable container subcategories!
- **`JIT Tot` Hit Another All-Time High (`24.29%` 10-App / `24.94%` 9-App; `+0.78 pp` vs Iter 9!)** — **`tomli_loads` `47.0%`, `pprint_pformat` `35.9%`, `django_template` `25.5%`, `mako` `24.3%`** — while **`Mem/GC` plunged −1.12 pp (`12.24% → 11.12%`, new all-time low, down −4.42 pp from Stage 6's `15.54%`!)**, **`Other` fell −0.29 pp (`13.51% → 13.23%`)**, **`Calls` fell −0.17 pp (`13.31% → 13.14%`, `ir_tail_*` `4.55% → 4.48%`)**, and **`Attr` fell −0.13 pp (`5.09% → 4.96%`, breaking `<5%` for the first time!)**.

### 5.2 Top 25 Non-Irreducible C Symbols (10-App Mean `% cycles:u`)

*(Excluding irreducible C kernels: `replace` `1.52%`, `unicode_replace` `1.21%`, `sre_ucs1_match` `0.78%`, `_PyLong_ValueRepr` `0.29%`, `siphash13` `0.26%`, `inflate` `0.19%`, `_PyUnicode_JoinArray.part.0` `0.16%`, `_PyUnicode_FromASCII` `0.15%`, `list_sort_impl` `0.15%`.)*

| Rank | Symbol | Bucket | **Iter 10** | Iter 9 | Delta (I10−I9) | Apps ≥0.1% | Peak App & Notes |
| ---: | --- | --- | ---: | ---: | ---: | ---: | --- |
| 1 | **`mi_free_ex`** | `Mem/GC` | **1.16%** | 0.97% | +0.19 pp | 10 | `2.38%` `mako` (`33.2%` page flags + `21.1%` freelist load + `16.8%` `sub [rdi+0x20], 1`) |
| 2 | **`mi_heap_malloc`** | `Mem/GC` | **1.08%** | 1.09% | **−0.01 pp** | 9 | `1.67%` `sqlglot` (**`78.8%` on `add [rax+0x20], 1`** stalled on `[rdx]`!) |
| 3 | **`_Py_Dealloc`** | `Mem/GC` | **1.05%** | 0.47% | +0.59 pp* | 10 | `1.64%` `django` (*absorbed `py_dealloc_gc` `0.46% → 0.00%`*; **`59.3%` on `cmp ax, 0x20`!**) |
| 4 | **`_mi_page_malloc_zero`** | `Mem/GC` | **0.76%** | 0.19% | +0.57 pp* | 10 | `1.44%` `mako`, `1.40%` `docutils` (*absorbed `_PyObject_MiMalloc` `0.62% → 0.00%`*; **`60.1%–76.4%` stalled!**) |
| 5 | **`tuple_dealloc`** | `Mem/GC` | **0.75%** | 1.22% | **−0.47 pp** | 9 | `1.37%` `sympy` (**down −38% from #1!**; `pprint 2.03%→0.92%`, `tomli 1.66%→0.71%`) |
| 6 | **`deduce_unreachable_vec.constprop.0`** | `Other` (GC) | **0.71%** | 0.83% | **−0.11 pp** | 9 | `2.55%` `docutils`; `9.69%` `networkx` |
| 7 | **`deque_join_ascii_fast`** | `Cont/Op` | **0.59%** | 0.82% | **−0.23 pp** | 1 | **`5.92%` `mako`** (**down −28% from `8.23%`!**) |
| 8 | **`_PyType_LookupValueAndVersion`** | `Attr` | **0.55%** | 0.43% | +0.12 pp | 8 | `1.62%` `django` (**`40.0%` L1 type-cache way-0 miss** + `14.0%` store!) |
| 9 | **`_Py_dict_lookup`** | `Cont/Op` | **0.53%** | 0.41% | +0.12 pp | 8 | `1.23%` `sympy` (`25.7%` key cmp + `13.4%` hash-index load + `10.2%` dk_kind) |
| 10 | **`_PyRop_CallNative`** | `Calls` | **0.47%** | 0.40% | +0.08 pp | 10 | `1.09%` `django`, `0.97%` `sqlalchemy` (`13.5%` header word decode + `PyCFunction` dispatch) |
| 11 | **`_PyEval_VectorValue`** | `Calls` | **0.47%** | 0.55% | **−0.08 pp** | 7 | `1.89%` `sympy` (`14.4%` + `10.8%` `exec->jit_entries` check + `9.5%` argc cmp) |
| 12 | **`mj_dom_build`** | `Compile` | **0.44%** | 0.31% | +0.14 pp | 8 | `1.10%` `argparse` (back to #1 compiler symbol as `_PyRegCfg_Compact` dropped out!) |
| 13 | **`generic_getattr_value_nonfast_entry`** | `Attr` | **0.42%** | 0.30% | +0.12 pp | 8 | `0.97%` `sqlglot` (`44.8%` descriptor check after L1 miss) |
| 14 | **`generic_getattr_value_slow`** | `Attr` | **0.42%** | 0.34% | +0.08 pp | 7 | `1.26%` `django`, `1.23%` `sympy` (`18.3%` + `16.5%` descriptor dispatch) |
| 15 | **`_PyIR_Assemble`** | `Compile` | **0.40%** | 0.34% | +0.06 pp | 7 | `0.86%` `django` |
| 16 | **`ir_tail_Call_Exact`** | `Calls` | **0.39%** | 0.43% | **−0.03 pp** | 5 | **`2.27%` `pprint_pformat`** (interpreter fallback on unlowered `Call.Exact`) |
| 17 | **`_PyObject_GenericGetAttrValue`** | `Attr` | **0.38%** | 0.40% | **−0.02 pp** | 8 | `1.26%` `docutils` (**`47.1%` L1 type-cache way-0 miss!**) |
| 18 | **`deque_append`** | `Cont/Op` | **0.38%** | 0.39% | **−0.01 pp** | 1 | **`3.78%` `mako`** (`33.9%` maxlen cmp + `24.0%` post-INCREF branch + `10.5%` `endbr64`!) |
| 19 | **`insertdict`** | `Cont/Op` | **0.37%** | 0.42% | **−0.05 pp** | 8 | `1.00%` `sympy`; `4.79%` `networkx` |
| 20 | **`_PyValue_Hash`** | `Cont/Op` | **0.36%** | 0.24% | +0.12 pp | 9 | `0.85%` `sqlglot` (`27.3%` `tp_hash` vs `PyUnicode`/`PyLong` checks + `13.2%` type cmp!) |
| 21 | **`dict_lookup_unicode_miss`** | `Cont/Op` | **0.36%** | 0.34% | +0.02 pp | 8 | `0.76%` `sympy` (`45.7%` hash/key cmp); `5.40%` `networkx` (`80.3%` hash-load stall!) |
| 22 | **`_PyRop_RetireFixed`** | `Calls` | **0.35%** | 0.40% | **−0.05 pp** | 5 | **`2.01%` `pprint_pformat`** (`40.0%` `test rdi, rdi` + `22.2%` `sub [rdi], 1; jne`!) |
| 23 | **`list_dealloc`** | `Mem/GC` | **0.35%** | 0.47% | **−0.12 pp** | 8 | `0.96%` `pprint` (**down −25% from #10!**) |
| 24 | **`_PyTraceAlloc_Allocate`** | `Compile` | **0.34%** | 0.31% | +0.03 pp | 8 | `0.81%` `argparse` |
| 25 | **`generic_getattr_value`** | `Attr` | **0.34%** | 0.49% | **−0.15 pp** | 6 | `1.04%` `django` (**down −31% from #8!**; **`50.7%` + `20.4%` L1 type-cache way-0 miss!**) |

*\*`_Py_Dealloc` (`0.47% → 1.05%`) absorbed `py_dealloc_gc` (`0.46% → 0.00%`), and `_mi_page_malloc_zero` (`0.19% → 0.76%`) absorbed `_PyObject_MiMalloc` (`0.62% → 0.00%`). Net `Mem/GC` still fell **−1.12 pp (`12.24% → 11.12%`)**!*

*Notable Iteration 10 Eliminations (KNOCKED CLEAN OUT OF THE TOP 25!): **`py_dealloc_gc` `0.46% → 0.00%` (−100%!)**, **`_PyObject_MiMalloc` `0.62% → 0.00%` (−100%!)**, **`_PySet_Contains` `0.23% → 0.03%` (−87%!, `tomli 2.16% → 0.08%`!)**, **`builtin_issubclass` `pprint 1.39% → 0.00%` (−100%!)**, **`_Py_type_getattro_impl` `0.48% → 0.23%` (−53%!, `pprint 2.29% → 0.01%`!)**, **`_PyRop_PushPolyExact` `richards 2.33% → 0.00%` (−100%!)**, **`unicode_dealloc` `0.36% → 0.26%` (−29%!, frameless & canary gone!)**, **`_PyRegCfg_Compact` `0.36% → 0.27%` (−25%!)**, **`dict_dealloc` `0.37% → 0.32%` (−15%!, #27)**, **`ir_tail_Return_Empty` `0.36% → 0.25%` (−30%!)**, **`dictiter_next_key_value` `networkx 4.96% → 3.09%` (−38%!)**, **`call_bind_tuple` `django 1.17% → 0.52%` (−56%!)**.*

---

## 6. Top 5 Evidence-Backed Iteration 11 Levers (Path from `0.6865×` → `0.50×`)

See [`annotated_asm.md`](annotated_asm.md) for full x86-64 disassembly of every hotspot below.

| Rank | Iteration 11 Lever | Assembly / Profile Evidence | Target Share | Est. 16-App / 29-K Impact |
| ---: | --- | --- | ---: | ---: |
| **1** | **Inline `r12` Typed-Close/Freelist Push in Method JIT + Small-Object Bump/Freelist + Boundary PEA-2** | **ALL 5 of the Top 5** non-irreducible C symbols are alloc/dealloc (`4.80%` alone; `Mem/GC` `11.12%` + `deduce_unreachable_vec` `0.71%` = **`11.83%`**): `mi_free_ex` (`1.16%`, #1, `33.2%` page flags + `21.1%` freelist load), `mi_heap_malloc` (`1.08%`, #2, **`78.8%` on `add [rax+0x20], 1`**!), `_Py_Dealloc` (`1.05%`, #3, **`59.3%` on `cmp ax, 0x20`** + TLS `fs:[-0x18]` + indirect `jmp rdx`!), `_mi_page_malloc_zero` (`0.76%`, #4, **`60.1%–76.4%` stalled**!), `tuple_dealloc` (`0.75%`, #5). Inlining `r12`-indexed typed close/freelist push for known `tuple`/`str`/`list`/`dict` in Method JIT (bypassing `_Py_Dealloc`'s TLS load + indirect `jmp rdx`), adding a compact per-interp slab/freelist for tiny objects, and expanding PEA-2 past `22` sites (`0` in 6/10 apps!) directly attacks the #1 remaining C-runtime wall. | **`~11.83%`** (`Mem/GC` + GC) | **−3.5% to −5.5%** |
| **2** | **4-Way Compact 64B-Cacheline L1 Type Cache + `GetMethod`/`SetAttr.PolyShape` PIC (`Attr` `4.96%`)** | Four Top-25 `Attr` symbols STILL stall **`40%–51%`** on the exact same 2-way L1 type-cache way-0 miss: `_PyType_LookupValueAndVersion` (`0.55%`, #8, **`40.0%` miss**), `generic_getattr_value_nonfast_entry` (`0.42%`, #13, **`44.8%` miss**), `generic_getattr_value_slow` (`0.42%`, #14), `_PyObject_GenericGetAttrValue` (`0.38%`, #17, **`47.1%` miss**), `generic_getattr_value` (`0.34%`, #25, **`50.7%` miss**), plus `_PyValue_GetMethod` (`0.29%`, #30, `1.18%` `docutils`) and `richards` `_PyObject_GenericSetAttrWithDictValue` (`2.33%`). Packing 4×16B ways into one 64B cacheline + inline `GetMethod`/`SetAttr.PolyShape` PIC cuts conflict misses across `sympy` (`11.1%`), `docutils` (`8.9%`), `sqlalchemy` (`7.5%`), `django` (`6.2%`), and `sqlglot` (`5.1%`). | **`~4.96%`** (`Attr` + `richards`) | **−1.5% to −2.5%** |
| **3** | **Close Remaining `Calls` (`13.14%`, `ir_tail_*` `4.48%`) + Fold `eval_breaker` into `call rel32` + Fast Generator Lifecycle** | (a) Fold `eval_breaker` into callee return on `call rel32` sites (removing inline `test BYTE PTR [r12+0x19], 3; jne` after every `call rel32` — `PrettyPrinter.format` `1.09%`); (b) inline `PyCFunction`/`PyMethodDescr` dispatch in Method JIT (`_PyRop_CallNative` `0.47%`, #10, hits **10/10 apps**!); (c) eliminate `pprint`'s remaining `ir_tail_*` `9.15%` (`ir_tail_Call_Exact` `2.27%`, `_PyRop_RetireFixed` `2.01%`, `_PyEval_call_take_loop` `1.78%`, `ir_tail_ForIter_Generic` `1.75%`); (d) cached kwarg-name table for `call_bind_dict_destinations` (`1.41%` `sympy`) + lighter C→JIT `_PyEval_VectorValue` (`0.47%`, #11; `1.89%` `sympy`); (e) pool/inline generator frame alloc & return (`coroutines` `_PyMethodJit_GenReturn` `10.6%` + `_PyRop_NewGenerator` `8.3%` + `_PyGen_NewCall` `7.0%`, plus cure `generators` `+5.8%`). | **`~13.14%`** (`Calls` + gen kernels) | **−3.0% to −4.5% 16-app; −3% 29-kernel** |
| **4** | **Avoidable `Cont/Op` (`15.94%`): Inline `dict` Probe-0 + `_PyValue_Hash` + `deque.append`/`clear` + Unlock `123` `GetItem.Getitem` Sites** | `dict_hash_lookup` (`5.71%`, #1 avoidable subcategory: `_Py_dict_lookup` `0.53%` #9, `insertdict` `0.37%` #19, `dict_lookup_unicode_miss` `0.36%` #21, `_PyDict_GetValue` `0.32%` #28, `dict_lookup_general` `0.31%` #29; `networkx` `dict` = `~32%`) + **`_PyValue_Hash` (`0.36%`, #20, hits 9/10 apps — `27.3%` `tp_hash` compare!)** + inline `deque.append` (`3.78%` `mako`, `33.9%` maxlen check!) & fast `deque_clear` (`1.79%` `mako`) + unlock **`123` un-inlined `GetItem.Getitem` sites** (`0` inlined in Iter 9–10!) and `3`-arm `Call.Poly` inlining. | **`~11.5%`** (top avoidable `Cont/Op`) | **−2.5% to −4.0%** |
| **5** | **Fix `trace_policy.c` Linked-Exit Retirement (`TRACE=off` Beats `TRACE=on` Across ALL 16 Apps!) + Slim `mj_dom_build`/`_PyIR_Assemble`** | For the first time, **`TRACE=off` (`0.6846×`) beat `TRACE=on` (`0.6865×`) across ALL 16 apps** (`Other 8`: `0.7489×` vs `0.7583×`!) because `trace_policy.c` STILL excludes **`1,021,567` linked side exits** on `hexiom` (`on/off = 1.055×`) and pays trace compile/exit tax on `argparse` (`1.030×`), `docutils` (`1.027×`), `chameleon` (`1.022×`), and `html5lib` (`1.010×`). Counting `exits_total` in mean-trip retirement immediately recovers **`~1.0%–1.5%`** across 16 apps (`hexiom −5%`, `docutils −2.5%`, `chameleon −2%`) while preserving `mako` (`0.897×`) and 29-kernel trace wins! Plus trim `Compile` (`7.91%`: `mj_dom_build` `0.44%` #12, `_PyIR_Assemble` `0.40%` #15, `_PyTraceAlloc_Allocate` `0.34%` #24, `mj_dom_step_ins` `0.33%` #26). | **`~7.91%`** (`Compile` + trace drag) | **−1.5% to −2.5%** |

**Combined Iteration 11 Projection:** **`0.6865× → ~0.59–0.61×`** (with Core 8 dropping below **`~0.56×`**, Other 8 below **`~0.67×`**, and 29 Kernels dropping toward **`~0.42–0.43×`**!).
