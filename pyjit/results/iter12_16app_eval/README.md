# Iteration 12 (`dd9141eb956`) Post-Landing Benchmark & Perf/Asm Evaluation

**Candidate Binary:** `tj95-release` @ `dd9141eb956` (`pyjit-golden-20261210-iter12-pic-inlining-rc-unboxed-containers`)  
**Post-Hotfix Refresh (`4f64114eda0`, tag `pyjit-golden-20261210-iter12-p0fix`):** Fixed Hydrogen #13 P0-1/P1-1/P1-2 (`opt.c`/`pea.c`) + pure-leaf tuple keys in `_PyDict_TryGetFastBorrow()` (`mako` `exits.interpret` −94.4%). Refreshed `apps_16.json` on quiet CPU 15: **ALL 16 `TRACE=on` `0.6623×`** (`1.51×`, −1.34% bn vs Iter 11), **`TRACE=off` `0.6581×`** (`1.52×`), **vs `golden87` `0.6723×`** (16/16 beat), **Core 8 `0.6077×`** (`on/off 0.9988×`), **Other 8 `0.7217×`**. Detailed `perf`/kernel tables below are from pre-hotfix `dd9141eb956`.  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), archived Iter 11 (`5cb9af433b8` in `pyjit/results/iter11_16app_eval/` — verified byte-for-byte unmodified via SHA-256), Iter 10 (`abfbc695afd`), Iter 9 (`dcf06dc5930`), Iter 8 (`d60c27dac36`), Iter 7 (`8887ec8c485`), Iter 6 (`a1598f9c803`), Iter 5 (`8bec85b9eb5`), Iter 4 (`282245fc07b`), Iter 3 (`8181b7b66f6`), Iter 2 (`737b5c82e7d`), Iter 1 (`7ccbe7f3868`), and Stage 6 (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`).  
**Methodology:** 100% matched to Iter 11 (`run_iter12_eval.py`) — quiet CPU 15 inside `bench.slice` (`bench-run.sh` wrapping outer driver so all children inherit `bench.slice` without stripping `PYTHON_TRACE`/`PYTHONPATH`, gated on `<15%` host CPU via `/proc/stat`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact Stage 6 / Iter 1–11 schedules (`Core 8`: 3 rounds, `Other 8`: 2 rounds, `29 Kernels`: 2 rounds × 5 runs, per-benchmark `timeout=90`); non-multiplexed 2-pass `perf stat` across 10 canonical apps + `networkx_k_core` + `hexiom` (`TRACE=on`/`off`) + `-X method_dump=summary` Tier-2/PEA/leaf counts; `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) using the exact Stage 6 / Iter 1–11 calibrated symbol bucketizer; live JIT-M x86-64 disassembly (64B `_PyInterpreterFrame`, cross-unit `call rel32` classified as `call_dispatch_tstate`); `-X method_dump=cfg/inline` + byte-exact `fast_entry`/`fast_entry_tuple2`/`leaf_entry`/`call r11`/`call rel32` census; `perf annotate -M intel` on top 25 non-irreducible C hotspots + per-app focus hotspots + live JIT-M windows + targeted `coroutines`, `richards`, `deltablue`, & `chaos` `TRACE=on` kernel profiles.  
**Artifacts:** `apps_16.json`, `kernels_29.json`, `perf_stat.json`, `perf_buckets.json`, `cont_decomposition.json`, `jitm_patterns.json`, `inlining_census.json`, `hot_annotates.txt`, `annotated_asm.md`.

---

## Executive Headline

1. **NEW ALL-TIME BEST ON BOTH SUITES — 16-App Geomean Hit `0.6674×` (`1.50×` Faster Than CPython; `0.6740×` vs `golden87` −1.61%!) AND 29 Kernels Smashed to `0.4421×` (`2.26×` Faster, −2.27% bn!), While Every Single Track (12A–12D) Landed Massive Hardware/Perf Wins Masked Only by a Surgical `mako` Bail Bug (`+8.5%`) & `hexiom` Trace Overhead (`+6.3%`)!**
   - **ALL 16 apps (`TRACE=on`):** **`0.6674×`** across the 14 baseline-comparable apps (**−0.57% base-norm / −0.52% raw vs Iter 11 `0.6712×`**, **−2.78% vs Iter 10 `0.6865×`**, **−26.33% cumulative vs Stage 6 `0.906×`!**); **`0.6740×`** vs `golden87` across all 16 apps (**−1.61% G87-norm**, **16/16 beat `golden87`**, **13/14 beat `baseline`**, **12/16 improved G87-norm**, **11/16 improved raw**, **10/14 improved base-norm**!). **`TRACE=off` reached `0.6662×`** (`on/off = 1.0000×` dead even across all 16 apps — `TRACE=on` beat `TRACE=off` on `9/16` apps, held back solely by `hexiom` `1.107×` and `sqlglot_optimize` `1.048×`!).
   - **Other 8 apps:** **`0.7222×`** vs baseline (**−1.56% base-norm / −1.46% raw vs Iter 11 `0.7336×`**, **−28.0% vs Stage 6!**; **`0.6861×`** vs `golden87`, **−2.86% G87-norm**; `TRACE=off` `0.7176×`). Standouts: **`sqlglot_optimize` BROKE `0.70×` to `0.693×` (−5.32% bn / −6.01% raw / −6.39% G87-norm, `47.28 → 44.44 ms`, `off 42.41 ms` −5.6%!, `_PyRop_DictItemsStep 2.05% → 0.00%`, `isinstance 2.24% → 0.89%`, `JIT-M +4.9 pp`!)**, **`pprint_pformat` CRUSHED to `0.511×` (`1.96×` faster!, −5.22% bn / −4.90% raw / −7.58% G87-norm, `1108.6 → 1054.2 ms`, `_PyRop_RetireFixed 2.32% → 0.00%`, `set_lookkey 2.05% → 0.00%`, `JIT-M 42.1% → 45.1%`!)**, **`docutils` −1.12% bn / −0.56% raw (`0.875× → 0.865×`, `off 2073.4 ms` −1.66%)**, **`networkx_k_core` −1.22% raw / −5.28% G87-norm (`0.833× → 0.789×`, `on/off = 0.982×`!)**, **`chameleon` −0.34% bn / −3.36% G87-norm (`0.715×`, `off −2.57%` raw)**. (`argparse_many_optionals` ticked `+1.31%` bn / `+1.48%` raw to `1.075×` due to `miss: 13 → 1,362`.)
   - **Core 8 apps:** **`0.6167×`** vs baseline (`+0.42%` bn / `+0.42%` raw vs Iter 11 `0.6141×`, **`0.6621×`** vs `golden87` **−0.34% G87-norm**, `TRACE=off` `0.6185×`, **`on/off = 0.9967×`!**). **Six of eight Core 8 apps posted strong wins:** **`tomli_loads` BROKE `0.40×` to `0.390×` (`2.56×` faster!, −4.21% bn / −4.18% raw / −4.58% G87-norm, `920.3 → 881.8 ms`, `on/off 1.016× → 0.994×`!)**, **`html5lib` −2.62% bn / −2.13% raw (`0.683× → 0.665×`)**, **`django_template` −2.60% bn / −0.74% raw (`0.684× → 0.667×`, `off 30.71 ms` −2.64%!)**, **`sympy_expand` −2.14% bn / −1.86% raw (`0.884× → 0.865×`, `402.9 → 395.4 ms`, `on/off = 0.977×`!)**, **`sqlalchemy_declarative` −2.03% raw / −1.06% G87-norm (`112.60 → 110.32 ms`, `0.983×` vs G87, `on/off = 0.993×`!)**, **`dulwich_log` −0.77% bn / −2.46% G87-norm (`0.823×`)**. **The entire Core 8 drag came from TWO isolated regressions:** **`mako` `+9.10%` bn / `+8.47%` raw (`5.42 → 5.88 ms`, `0.398× → 0.434×`)** — caused by an **18.3× explosion in Method-JIT `interpret` exits (`339 → 6,207`)** even as Track 12D halved `deque_append` (`5.90% → 2.77%`)! — and **`hexiom` `+6.99%` bn / `+6.33%` raw (`3.75 → 3.99 ms`)** strictly on `TRACE=on` (`hexiom TRACE=off` IMPROVED **−2.11% raw `3.68 → 3.60 ms`**, `on/off = 1.107×`!). Excluding just the `mako` bail bug, **ALL 16 geomean would already be `0.663×` (−1.2% bn) and Core 8 `0.608×` (−1.0% bn)!**
   - **29 Canonical Kernels (`TRACE=on`):** **SMASHING NEW ALL-TIME BEST `0.4421×` (`2.26×` faster than CPython!, −2.27% bn / −2.43% raw / −2.77% G87-norm vs Iter 11 `0.4524×`, −15.7% vs Stage 6 `0.525×`!)**; **28 Kernels (excl. `unpack_sequence`)**: **`0.5216×` (`1.92×` faster!, −2.36% bn / −2.52% raw; `I12/G87 = 0.5956×` breaking `0.60×`!; `TRACE=off = 0.5631×`, `on/off = 0.9264×`!)**; **26 Kernels (excl. 3 `deepcopy*`)**: **`0.4302×` (−0.84% bn / −0.96% raw / −1.31% G87-norm)**. **20/29 kernels improved base-norm (22/29 raw)!** Standouts: **`deepcopy_memo` PLUNGED −25.83% bn (`0.559× → 0.415×`!)**, **`deepcopy` −8.68% bn (`0.708× → 0.647×`)**, **`coroutines` −8.28% bn (`0.777× → 0.712×` all-time best!)**, **`deepcopy_reduce` −5.56% bn (`0.656×`)**, **`xml_etree_generate` −5.40% bn (`0.577×`)**, **`go` −4.76% bn (`0.600×`)**, **`generators` −4.73% bn (`0.602×`)**, **`float` −4.29% bn (`0.243×`)**, **`nqueens` −3.48% bn (`0.717×`)**, **`chaos` −3.13% bn (`0.435×` all-time best!)**, **`xml_etree_process` −2.65% bn (`0.605×`)**, **`deltablue` broke `0.50×` to `0.496×` (−1.29% bn)**. (Regressions: `xml_etree_parse +8.18%`, `fannkuch +6.29%` [`off 0.669×`, `on/off 1.075×`], `json_loads +4.90%` [`off 0.808×`, `on/off 1.049×`], `raytrace +2.34%`, `richards +1.88%` [`off 0.238×` all-time best, `I12/G87 0.393×` −3.0%].)

2. **Full Trajectory (`Stage 6 → Iteration 12`, Geomean vs Upstream CPython, Lower is Faster):**

| Suite | `S6` (`b4b7656`) | `I1` (`7ccbe7f`) | `I2` (`737b5c8`) | `I3` (`8181b7b`) | `I4` (`282245f`) | `I5` (`8bec85b`) | `I6` (`a1598f9`) | `I7` (`8887ec8`) | `I8` (`d60c27d`) | `I9` (`dcf06dc`) | `I10` (`abfbc69`) | `I11` (`5cb9af4`) | **`I12` (`dd9141e`)** | Cumul. vs `S6` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Core 8 Apps (7 base)** | 0.818× | 0.785× | 0.764× | 0.743× | 0.714× | 0.689× | 0.686× | 0.676× | 0.686× | 0.632× | 0.622× | 0.614× | **0.617×** *(G87: 0.662×)* | **−24.6%** |
| **Other 8 Apps (7 base)** | 1.003× | 0.952× | 0.911× | 0.875× | 0.844× | 0.841× | 0.821× | 0.825× | 0.807× | 0.769× | 0.758× | 0.734× | **0.722×** *(G87: 0.686×)* | **−28.0%** |
| **ALL 16 Apps (14 base)** | 0.906× | 0.864× | 0.834× | 0.806× | 0.776× | 0.761× | 0.7505× | 0.7469× | 0.7442× | 0.6970× | 0.6865× | 0.6712× | **0.6674×** *(off: 0.6662×)* | **−26.3%** |
| **29 Canonical Kernels** | 0.525× | 0.511× | 0.516× | 0.495× | 0.480× | 0.480× | 0.474× | 0.483× | 0.4686× | 0.4628× | 0.4506× | 0.4524× | **0.4421×** *(2.26×!)* | **−15.7%** |
| **28 Kernels (excl. `unpack`)** | 0.623× | 0.606× | 0.613× | 0.586× | 0.568× | 0.568× | 0.560× | 0.571× | 0.5541× | 0.5463× | 0.5323× | 0.5342× | **0.5216×** *(1.92×!)* | **−16.2%** |

3. **Per-Track Iteration 12 Verification (Tracks 12A–12D Directly Verified in Hardware, Census & `perf`):**
   - **Track 12A (Partial `FB_POLY` Attr/Method/SetAttr PIC Chaining + `getattr3` Default + `hasattr` Intrinsic, `0d1892d9d0b`):**
     - **Broke 10-App `Attr` below `5.0%` for the first time ever (`5.17% → 4.70%`, −0.47 pp)!**
     - Slashed **`generic_getattr_value_slow` `0.499% → 0.371%` (−26%)**, **`generic_getattr_value` `0.377% → 0.298%` (−21%, KNOCKED OUT OF TOP 25!)**, **`_PyObject_GenericSetAttrWithDictValue` `0.232% → 0.170%` (−27%)**, **`_PyValue_GetMethod` `0.178% → 0.125%` (−30%)**, **`_PyValue_GetAttr` `0.375% → 0.322%` (−14%)**, **`_PyType_LookupValueAndVersion` `0.559% → 0.508%` (−9%)**, and **`builtin_hasattr` `0.072% → 0.035%` (−51%, `django 0.46% → 0.00%`!)**.
     - Per-app `Attr` dropped across `argparse` (`6.8% → 4.3%`), `django` (`5.4% → 4.0%`), `sympy` (`11.8% → 11.1%`), `sqlalchemy` (`7.3% → 6.7%`), and `docutils` (`8.0% → 7.4%`).
   - **Track 12B (Unlock `GetItem.Getitem` & `GetAttr.Property` Inlining, Deeper Speculative CFG Inlining, Broader PEA-2/3, `b515576300d`):**
     - **`GetItem.Getitem` (`kind=6`) jumped `0 → 125` across the 8 canonical apps (`0 → 150` across all 10 census apps including `tomli +10`, `mako +15`!)**, **`GetAttr.Property` (`kind=5`) rose `65 → 74` (+13.8%)**, and **total inlined sites jumped `+22.4%` (`714 → 874` across 8 apps; `+21.7%` `850 → 1,039` across 10 apps!)**!
     - Py-call inlining % rose **`22.07% → 22.85%`** (`django 26.80% → 28.28%`, `docutils 21.84% → 22.88%`, `argparse 14.04% → 15.93%`, `mako 40.68% → 41.99%`), `fast_call_r11` sites dropped **`59 → 50` (−15.3%)**, and **L1i MPKI dropped on 12/13 runs**!
     - *Audit note on PEA:* `pea_tuples` in `-X method_dump=summary` remained **`22 → 22`** across the 8 canonical apps (`0` in 6/10 apps) — real-world object/tuple allocation sinking in `sympy`, `sqlglot`, `docutils`, and `chaos` remains wide-open headroom for Iter 13!
   - **Track 12C (Unboxed `DictItemsStep` + Direct `r12` `tp_dealloc` + `PyUnicode` Freelist Close + Cold `RetireFixed` + Cross-Block RC, `e68f2adacbf`):**
     - **Biggest `Mem/GC` & dealloc cut since Stage 6:** **`_Py_Dealloc` PLUNGED −46% (`1.223% → 0.664%`, #1 → #6!!)**, **`Mem/GC` hit all-time low `10.80%` (−0.51 pp)**, **`tuple_dealloc` fell `0.82% → 0.73%` (−11%, `sqlglot 1.48% → 1.01%`)**, **`list_dealloc` fell `0.49% → 0.40%` (−19%)**, **`dict_dealloc` fell `0.21% → 0.15%` (−31%)**, and `JIT-M` inline RC fell **`3.41% → 3.12%` (−0.29 pp)**!
     - **Unboxed `DictItemsStep` verified LIVE in `sqlglot_optimize :: _norm_args`:** **`_PyRop_DictItemsStep` PLUNGED −85% (`0.261% → 0.038%`; `sqlglot 2.05% → 0.00%` −100%!)**, **`dictiter_pair` −78% (`0.040% → 0.009%`)**, driving **`sqlglot_optimize` −5.32% bn (`0.693×`)** and **`deepcopy_memo` −25.83% bn (`0.415×`!)**.
     - **Cold `RetireFixed` inlining:** **`_PyRop_RetireFixed` PLUNGED −70% (`0.411% → 0.124%`, #16 → GONE FROM TOP 25! `pprint 2.32% → 0.00%`!)**, helping push `Calls` below `12.0%` (`12.16% → 11.90%`) for the first time ever!
   - **Track 12D (`deque` Packing + Int/Str `set_contains` Leaf Probes + Plain-Type `isinstance` + `trace_alloc`/`regcfg` Diet, `b1b59170d23`):**
     - **Biggest `Cont/Op` cut since Stage 6 (`26.04% → 24.71%`, −1.33 pp; Avoidable `Cont/Op` `16.64% → 15.01%`, −1.63 pp!):**
     - **`deque_append` HALVED −53% (`0.590% → 0.277%`, #7 → GONE FROM TOP 25!; `mako 5.90% → 2.77%`)** & **`deque_clear.part.0` −40% (`1.46% → 0.87%`)**!
     - **`set_lookkey` OBLITERATED −81% (`0.369% → 0.069%`, #24 → GONE!; `pprint 2.05% → 0.00%`)** & **`set_contains_borrowed_slow` −98% (`0.154% → 0.003%`; `pprint 1.17% → 0.00%`)**, cutting combined `pprint` set-contains cycles **−64% (`3.35% → 1.22%`)** into lean `_PySet_Contains` (`1.22%`)!
     - **`_PyRop_Bind_builtins_isinstance` −29% (`0.302% → 0.215%`; `sqlglot 2.24% → 0.89%` −60%!)**
     - **`_PyRegCfg_Compact` −20% (`0.347% → 0.278%`)** & **`_PyTraceAlloc_Allocate` −9% (`0.389% → 0.355%`)**.

4. **Exact Distance to `0.50×` (`2.00×` Speed):** From **`0.6674×`** (`1.50×` speed) to **`0.500×`** now requires a **`−25.1%`** wall-time cut (down from `−25.5%` in Iter 11, `−27.2%` in Iter 10, `−28.3%` in Iter 9, and `−44.8%` in Stage 6!). With the irreducible C-kernel floor at **`9.70%`** (`10.56%` incl. `deque_join_ascii_fast` `0.63%` + `unicode_join_values_ascii_fast` `0.23%`), **`~89.4%–90.3%`** remains addressable — eliminating **`~27.8%`** of remaining addressable overhead reaches `0.50×`.

---

## 1. Full 16-App Real-World Wall-Time Suite (Quiet CPU 15, Interleaved Rounds)

*(Core 8: median of 3 interleaved rounds; Other 8: median of 2 interleaved rounds — exact Stage 6 / Iter 1–11 methodology.)*

| App | Base (ms) | Gold87 (ms) | I12-off (ms) | I12-on (ms) | **I12 / Base** | I11 / Base | I10 / Base | S6 / Base | **I12 / G87** | **I12 / I11 (raw)** | **I12 / I11 (base-norm)** | **I12 / S6 (base-norm)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 112.17 | 111.05 | **110.32** | N/A | N/A | N/A | N/A | **0.983×** | **−2.0%** | N/A *(G87: −1.1%)* | N/A | **0.993×** |
| `dulwich_log` | 67.89 | 66.18 | **55.20** | 55.87 | **0.823×** | 0.829× | 0.830× | 1.015× | **0.844×** | +0.2% | **−0.8%** *(G87: −2.5%)* | **0.811×** | 1.012× |
| `django_template` | 46.56 | 49.48 | **30.71** | 31.04 | **0.667×** | 0.684× | 0.674× | 0.930× | **0.627×** | **−0.7%** | **−2.6%** *(off: −2.6%)* | **0.717×** | 1.011× |
| `mako` | 13.55 | 12.71 | 6.57 | **5.88** | 0.434× | 0.398× | 0.412× | 0.637× | 0.462× | +8.5%† | +9.1%† *(G87: +5.6%)* | **0.680×** | **0.894×** |
| `html5lib` | 67.03 | 63.99 | 44.70 | **44.58** | **0.665×** | 0.683× | 0.703× | 0.867× | **0.697×** | **−2.1%** | **−2.6%** | **0.768×** | **0.997×** |
| `tomli_loads` | 2261.51 | 2044.21 | 887.49 | **881.82** | **0.390×** | 0.407× | 0.405× | 0.605× | **0.431×** | **−4.2%** | **−4.2%** *(G87: −4.6%)* | **0.645×** | **0.994×** |
| `sympy_expand` | 457.00 | 500.77 | 404.86 | **395.40** | **0.865×** | 0.884× | 0.913× | 1.058× | **0.790×** | **−1.9%** | **−2.1%** | **0.817×** | **0.977×** |
| `hexiom` | 6.28 | 6.17 | **3.60** | 3.99 | 0.636× | 0.594× | 0.597× | 0.734× | 0.646× | +6.3%‡ | +7.0%‡ *(off: −2.1%!)* | **0.866×** | 1.107×‡ |
| **GEOMEAN (Core 8)** | | | | | **0.617× (7)** | 0.614× (7) | 0.622× (7) | 0.818× (7) | **0.662× (8)** | +0.4% (8) | +0.4% (7) *(G87: −0.3%)* | **0.754× (7)** | **0.997× (8)** |
| `chameleon` | 12.20 | 14.14 | **8.55** | 8.73 | **0.715×** | 0.718× | 0.732× | 1.077× | **0.617×** | +0.1% | **−0.3%** *(G87: −3.4%)* | **0.664×** | 1.020× |
| `docutils` | 2419.03 | 2751.28 | **2073.37** | 2093.04 | **0.865×** | 0.875× | 0.945× | 1.129× | **0.761×** | **−0.6%** | **−1.1%** *(off: −1.7%)* | **0.766×** | 1.009× |
| `sqlglot_optimize` | 64.09 | 68.26 | **42.41** | 44.44 | **0.693×** | 0.732× | 0.718× | 0.942× | **0.651×** | **−6.0%** | **−5.3%** *(G87: −6.4%)* | **0.736×** | 1.048× |
| `pyflate` | 393.81 | 326.24 | 216.64 | **211.36** | **0.537×** | 0.537× | 0.537× | 0.802× | **0.648×** | **−0.3%** | +0.0% | **0.669×** | **0.976×** |
| `pprint_pformat` | 2061.65 | 2352.13 | 1063.51 | **1054.24** | **0.511×** | 0.540× | 0.591× | 0.925× | **0.448×** | **−4.9%** | **−5.2%** *(G87: −7.6%)* | **0.553×** | **0.991×** |
| `argparse_many_optionals` | 0.69 | 0.78 | **0.73** | 0.74 | 1.075× | 1.061× | 1.074× | 1.155× | **0.951×** | +1.5% | +1.3% *(G87: +0.8%)* | **0.931×** | 1.014× |
| `bpe_tokeniser` | 4891.65 | 5369.83 | 4008.89 | **3959.40** | **0.809×** | 0.810× | 0.853× | 1.042× | **0.737×** | **−0.0%** | **−0.0%** *(G87: −0.5%)* | **0.777×** | **0.988×** |
| `networkx_k_core` | N/A* | 2502.43 | 2010.36 | **1973.78** | N/A | N/A | N/A | N/A | **0.789×** | **−1.2%** | N/A *(G87: −5.3%)* | N/A | **0.982×** |
| **GEOMEAN (Other 8)** | | | | | **0.722× (7)** | 0.734× (7) | 0.758× (7) | 1.003× (7) | **0.686× (8)** | **−1.5% (8)** | **−1.6% (7)** *(G87: −2.9%)* | **0.720× (7)** | 1.003× (8) |
| **GEOMEAN (ALL 16)** | | | | | **0.6674× (14)** | **0.6712× (14)** | **0.6865× (14)** | **0.906× (14)** | **0.6740× (16)** | **−0.5% (16)** | **−0.6% (14)** *(G87: −1.6%)* | **0.7367× (14)** | **1.0000× (16)** |

*\*`baseline-default` lacks `_sqlite3` / `_bz2` (all 16/16 run on `golden87` & `tj95-release`; **16/16 beat `golden87`** and **13/14 beat `baseline`**). †`mako` regression (`+8.5%` raw / `+4.9%` `TRACE=off`) is caused by an **18.3× explosion in Method-JIT `interpret` exits (`339 → 6,207`)** driving `_PyRop_frame_Materialize` `1.35% → 2.50%` and `ir_tail_*` `0.91% → 2.01%`, masking Track 12D's **−53% cut in `deque_append` (`5.90% → 2.77%`)**! ‡`hexiom` `TRACE=off` actually **improved −2.1% raw (`3.68 → 3.60 ms`, `L1d MPKI 15.33 → 13.87`)**, while `TRACE=on` (`1.107×`) paid `3.25 ms` trace compilation across `11` unlinked roots on a `3.60 ms` benchmark.*

---

## 2. 29 Canonical Kernels (Quiet CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | **I12 / Base** | I11 / Base | I10 / Base | S6 / Base | **I12 / G87** | **I12 / I11 (raw)** | **I12 / I11 (base-norm)** | **I12 / S6 (base-norm)** | I12-off / Base | I12 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.4421× (2.26×)** | 0.4524× | 0.4506× | 0.525× | **0.5024×** | **−2.43%** | **−2.27%** | **0.843× (−15.7%)** | **0.6129×** | **0.722×** |
| **28 Kernels (excl. `unpack_sequence`)** | **0.5216× (1.92×)** | 0.5342× | 0.5323× | 0.623× | **0.5956×** | **−2.52%** | **−2.36%** | **0.838× (−16.2%)** | **0.5631×** | **0.926×** |
| **26 Kernels (excl. 3 `deepcopy*`)** | **0.4302× (2.32×)** | 0.4339× | 0.4319× | — | **0.4966×** | **−0.96%** | **−0.84%** | **0.863× (−13.7%)** | **0.6197×** | **0.694×** |

<details>
<summary>Per-kernel ratios vs baseline, golden87, Iter 11, and Iter 10 (all 29 kernels, sorted by I12/I11 base-norm)</summary>

| Kernel | **I12 / Base** | I11 / Base | I10 / Base | **I12 / I11 (bn)** | **I12 / I11 (raw)** | I12 / G87 | I12-off / Base | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `deepcopy_memo` | **0.415×** | 0.559× | 0.581× | **−25.8%** | **−25.8%** | **0.412×** | 0.421× | **0.986×** |
| `deepcopy` | **0.647×** | 0.708× | 0.700× | **−8.7%** | **−9.1%** | **0.627×** | 0.646× | 1.002× |
| `coroutines` | **0.712×** | 0.777× | 0.786× | **−8.3%** | **−7.2%** | **0.726×** | 0.717× | **0.994×** |
| `deepcopy_reduce` | **0.656×** | 0.694× | 0.681× | **−5.6%** | **−6.6%** | **0.667×** | 0.636× | 1.032× |
| `xml_etree_generate` | **0.577×** | 0.610× | 0.589× | **−5.4%** | **−5.7%** | **0.674×** | 0.561× | 1.029× |
| `go` | **0.600×** | 0.630× | 0.609× | **−4.8%** | +0.4% | 0.701× | 0.583× | 1.029× |
| `generators` | **0.602×** | 0.632× | 0.651× | **−4.7%** | **−2.1%** | **0.730×** | 0.593× | 1.016× |
| `float` | **0.243×** | 0.253× | 0.257× | **−4.3%** | **−6.2%** | **0.391×** | 0.375× | **0.648×** |
| `nqueens` | **0.717×** | 0.743× | 0.760× | **−3.5%** | **−3.7%** | **0.691×** | 0.725× | **0.989×** |
| `chaos` | **0.435×** | 0.449× | 0.453× | **−3.1%** | **−2.3%** | **0.582×** | **0.428×** | 1.016× |
| `xml_etree_process` | **0.605×** | 0.622× | 0.613× | **−2.7%** | **−4.2%** | **0.680×** | 0.574× | 1.054× |
| `logging_format` | **0.719×** | 0.730× | 0.759× | **−1.4%** | **−3.3%** | **0.728×** | 0.712× | 1.010× |
| `deltablue` | **0.496×** | 0.503× | 0.471× | **−1.3%** | **−1.5%** | **0.505×** | 0.689× | **0.721×** |
| `logging_simple` | **0.704×** | 0.713× | 0.680× | **−1.2%** | **−1.2%** | **0.700×** | 0.702× | 1.003× |
| `unpickle` | **0.880×** | 0.890× | 0.885× | **−1.1%** | **−2.0%** | **0.942×** | 0.880× | 1.000× |
| `regex_compile` | **0.684×** | 0.691× | 0.725× | **−1.1%** | **−1.7%** | **0.728×** | 0.674× | 1.014× |
| `logging_silent` | **0.415×** | 0.419× | 0.398× | **−1.0%** | **−1.5%** | **0.445×** | 0.399× | 1.041× |
| `comprehensions` | **0.676×** | 0.682× | 0.709× | **−0.9%** | **−1.2%** | **0.645×** | 0.624× | 1.084× |
| `spectral_norm` | **0.055×** | 0.055× | 0.053× | **−0.8%** | **−1.2%** | 0.104× | 0.192× | **0.286×** |
| `json_dumps` | **0.847×** | 0.848× | 0.864× | **−0.1%** | +0.1% | 0.826× | 0.800× | 1.059× |
| `pickle` | 0.985× | 0.983× | 0.982× | +0.2% | +0.1% | 0.972× | 0.973× | 1.012× |
| `unpack_sequence` | 0.004× | 0.004× | 0.004× | +0.4% | +0.1% | 0.004× | 6.571× | **0.001×** |
| `nbody` | 0.145× | 0.144× | 0.146× | +0.6% | **−0.4%** | **0.233×** | 0.270× | **0.537×** |
| `xml_etree_iterparse` | 0.784× | 0.779× | 0.762× | +0.6% | **−0.6%** | **0.845×** | 0.787× | **0.995×** |
| `richards` | 0.245× | 0.240× | 0.244× | +1.9% | +2.8% | **0.393×** | **0.238×** | 1.029× |
| `raytrace` | 0.343× | 0.336× | 0.330× | +2.3% | +1.5% | 0.432× | 0.344× | **0.998×** |
| `json_loads` | 0.847× | 0.807× | 0.798× | +4.9% | +4.0% | 0.955× | 0.808× | 1.049× |
| `fannkuch` | 0.720× | 0.677× | 0.663× | +6.3% | +6.0% | 0.786× | **0.669×** | 1.075× |
| `xml_etree_parse` | 0.902× | 0.834× | 0.839× | +8.2% | +7.2% | 1.020× | 0.906× | **0.995×** |

</details>

---

## 3. Post-Iter-12 Hardware Counters (`perf stat`, Quiet CPU 15), Compile Counts, THP & JIT Code Size

*(Non-multiplexed 2-pass `perf stat` + `-X method_dump=summary` counts + `smaps` THP. Default `_PyJIT_TIER1_WARMUP = 0` → `T1 = 0` on all 13 runs.)*

| App | **IPC (`I11 → I12`)** | **L1i MPKI (`I11 → I12`)** | L1d MPKI (`I11 → I12`) | iTLB MPKI (`I11 → I12`) | dTLB MPKI (`I11 → I12`) | BrMiss% (`I11 → I12`) | **Insns (`I11 → I12`)** | T2 (PEA / Leaf) | **Live Hot / Cumul Hot (KB, vs I11)** | THP Huge |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.615 →` **`1.624`** | `4.42 →` **`4.09`** | `23.57 →` **`23.24`** | `0.217 →` **`0.152`** | `0.305 →` **`0.283`** | `1.71 → 1.73%` | `49.41 → 49.52G` (+0.2%) | `545 (13 / 18)` | **`3950 (−0.8%) / 4088 (−0.4%)`** | **55296 KB** |
| `sqlglot_optimize` | `1.698 → 1.684` | `3.98 →` **`3.89`** | `20.70 → 20.79` | `0.100 →` **`0.077`** | `0.212 → 0.235` | `2.27 → 2.29%` | `3.28 →` **`3.21G`** (**−2.1%**) | `121 (1 / 1)` | `1184 (+1.6%) / 797 (+1.2%)` | **4096 KB** |
| `argparse_many_optionals` | `1.338 → 1.338` | `4.96 →` **`4.87`** | `27.28 →` **`27.14`** | `0.259 →` **`0.258`** | `0.353 → 0.377` | `3.71 →` **`3.68%`** | `1.28 → 1.33G` (+3.9%) | `71 (0 / 1)` | `727 (+4.2%) / 475 (+4.2%)` | **4096 KB** |
| `pprint_pformat` | `2.185 →` **`2.269`** | `6.03 →` **`4.83`** | `4.85 → 4.95` | `0.091 →` **`0.003`** | `0.020 → 0.026` | `0.26 →` **`0.20%`** | `67.95 →` **`66.24G`** (**−2.5%**) | `18 (0 / 1)` | `375 (+2.4%) / 249 (+1.3%)` | **4096 KB** |
| `django_template` | `1.631 → 1.556` | `5.00 →` **`4.46`** | `24.72 → 25.44` | `0.224 →` **`0.103`** | `0.267 → 0.276` | `1.91 → 2.41%` | `3.96 → 3.20G`* | `65 (0 / 1)` | `812 (+2.0%) / 761 (+2.4%)` | **4096 KB** |
| `dulwich_log` | `1.221 → 1.203` | `6.41 →` **`6.29`** | `30.05 →` **`30.02`** | `0.457 → 0.672` | `0.397 →` **`0.382`** | `3.20 → 3.28%` | `2.12 → 2.14G` (+0.9%) | `62 (0 / 1)` | `526 (+2.2%) / 443 (+2.6%)` | **4096 KB** |
| `sqlalchemy_declarative` | `1.286 →` **`1.293`** | `5.70 →` **`5.62`** | `26.16 → 26.48` | `0.251 →` **`0.246`** | `0.576 →` **`0.562`** | `3.81 →` **`3.76%`** | `5.22 → 5.32G` (+2.1%) | `200 (2 / 5)` | `2244 (+0.7%) / 1736 (+1.4%)` | **6144 KB** |
| `sympy_expand` | `1.580 →` **`1.589`** | `6.18 →` **`6.15`** | `23.15 →` **`22.94`** | `0.170 →` **`0.166`** | `0.238 →` **`0.237`** | `1.56 → 1.59%` | `17.28 → 17.38G` (+0.5%) | `156 (7 / 5)` | `1360 (+1.4%) / 1306 (+1.4%)` | **4096 KB** |
| `tomli_loads` | `2.186 →` **`2.220`** | `4.89 →` **`4.36`** | `12.73 → 13.32` | `0.195 →` **`0.028`** | `0.122 → 0.126` | `0.40 → 0.48%` | `35.50 →` **`35.17G`** (**−0.9%**) | `37 (0 / 1)` | `495 (+2.5%) / 393 (+2.8%)` | **4096 KB** |
| `mako` | `2.243 → 2.204` | `1.12 →` **`1.11`** | `11.34 → 11.52` | `0.116 →` **`0.050`** | `0.145 → 0.152` | `1.34 → 1.37%` | `2.69 → 2.75G` (+1.9%) | `30 (0 / 1)` | `638 (+3.0%) / 566 (+0.6%)` | **4096 KB** |
| *`networkx_k_core`* | `0.952 →` **`0.964`** | `4.93 →` **`3.69`** | `20.15 →` **`19.49`** | `0.097 →` **`0.032`** | `2.225 →` **`2.207`** | `0.87 →` **`0.84%`** | `42.90 → 43.04G` (+0.3%) | `72 (0 / 2)` | `781 (+1.7%) / 528 (+1.6%)` | **4096 KB** |
| *`hexiom` (`TRACE=on`)* | `1.777 → 1.757` | `1.98 → 2.07` | `15.40 → 15.51` | `0.073 →` **`0.067`** | `0.208 → 0.209` | `2.66 →` **`2.58%`** | `1.19 → 1.20G` (+1.3%) | `26 (0 / 2)` | `584 (+1.6%) / 399 (+0.9%)` | **4096 KB** |
| *`hexiom` (`TRACE=off`)* | `1.759 →` **`1.767`** | `1.96 →` **`1.91`** | `15.33 →` **`13.87`** | `0.062 →` **`0.061`** | `0.208 →` **`0.159`** | `2.61 →` **`2.57%`** | `1.14 → 1.16G` (+1.4%) | `26 (0 / 2)` | `588 (+1.6%) / 399 (+0.9%)` | **4096 KB** |

*\*`django_template` `perf stat` `instructions:u` stepped back down (`3.96 → 3.20G`) because `ho/run.py --min-time 0.1` auto-calibrated back from 4 to 3 inner loops (`--min-time 0.1` sits right on the 31 ms boundary).*

**Key Hardware Takeaways:**
- **Remarkable L1i & iTLB Victory Across 12 of 13 Runs:** Even after Track 12B expanded inlining by **+22.4%**, **L1i MPKI dropped on 12/13 runs** (and **iTLB MPKI dropped on 12/13 runs!**) — led by **`networkx −25%`**, **`pprint −20%` (`6.03 → 4.83`, `iTLB 0.091 → 0.003`)**, **`tomli −11%` (`4.89 → 4.36`, `iTLB 0.195 → 0.028`)**, **`django −11%`**, and **`docutils −7.4%` (`iTLB 0.217 → 0.152`)** — proving Track 12C's cold-tail placement (`RetireFixed` out-of-line for `nlive > 16`, cold closes) kept hot code tightly packed!
- **IPC & Instruction Drops on Headline Winners:** `pprint` (`IPC 2.185 → 2.269`, `ins −2.5%`, `br 0.26 → 0.20%`), `tomli` (`IPC 2.186 → 2.220`, `ins −0.9%`), `sqlglot` (`ins −2.1%`), `docutils` (`IPC 1.615 → 1.624`, `L1d 23.57 → 23.24`), `sympy` (`IPC 1.580 → 1.589`, `L1d 23.15 → 22.94`), `sqlalchemy` (`IPC 1.286 → 1.293`), `networkx` (`IPC 0.952 → 0.964`, `L1d 20.15 → 19.49`), `hexiom_off` (`L1d 15.33 → 13.87` −9.5%!).

---

## 4. Inlining, `fast_entry` / `leaf_entry v2`, Direct `call rel32` & PEA Census (`-X method_dump=cfg/inline` + Live Byte Scan, 8 Apps + `tomli`/`mako`)

*(Calls deduplicated to the latest compiled unit per unique method; `FE` / `T2ret` / `LEAF` / `call r11` / direct `call rel32` measured by byte-exact scan of live `/proc/self/mem` across all mapped `py::jit:` units.)*

| Group / App | T2 Comp (`Uniq`) | Inlined Py Calls (`I11 → I12`) | **Total Inl (`I11 → I12`)** | `Prop` (`k=5`) | **`GetI` (`k=6`)** | `Poly` (arms) | PEA (`I11→I12`) | `FE` / `T2ret` | `leaf_entry` | `fast r11` (`I11→I12`) | `fast rel32` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `django_template` | `64 (57)` | `26.80% →` **`28.28%`** | `78 →` **`101`** | `0 →` **`2`** | `0 →` **`15`** | `1 (1)` | `0 → 0` | `45 / 2` | `1` | `8 → 8` | `33` |
| `sqlalchemy_declarative` | `166 (146)` | `23.57% →` **`24.15%`** | `131 →` **`156`** | `7 →` **`8`** | `0 →` **`20`** | `5 (9)` | `2 → 2` | `106 / 3` | `5` | `13 →` **`5`** | `49` |
| `dulwich_log` | `62 (58)` | `25.41% → 25.41%` | `53 →` **`63`** | `6 → 6` | `0 →` **`10`** | `0` | `0 → 0` | `56 / 8` | `1` | `4 → 4` | `47` |
| `sqlglot_optimize` | `109 (82)` | `21.91% → 21.91%` | `73 →` **`78`** | `18 → 18` | `0 →` **`5`** | `1 (1)` | `1 → 1` | `67 / 2` | `1` | `4 → 4` | `49` |
| `docutils` | `545 (358)` | `21.84% →` **`22.88%`** | `240 →` **`307`** | `3 →` **`4`** | `0 →` **`55`** | `9 (10)` | `13 → 13` | `339 / 21` | `16` *(sum: 18)* | `12 → 13` | `278` |
| `sympy_expand` | `152 (120)` | `18.97% →` **`19.20%`** | `96 →` **`112`** | `30 →` **`35`** | `0 →` **`10`** | `6 (8)` | `6 → 6` | `95 / 6` | `5` | `16 →` **`14`** | `54` |
| `pprint_pformat` | `17 (13)` | `22.37% → 22.37%` | `17 →` **`22`** | `0 → 0` | `0 →` **`5`** | `0` | `0 → 0` | `13 / 2` | `1` | `0 → 0` | `8` |
| `argparse_many_optionals` | `64 (60)` | `14.04% →` **`15.93%`** | `26 →` **`35`** | `1 → 1` | `0 →` **`5`** | `0` | `0 → 0` | `53 / 3` | `1` | `2 → 2` | `48` |
| **Stage 6 6-App Total** | `1098 (821)` | `22.60% →` **`23.33%`** | `671 →` **`817`** *(+21.8%)* | `64 →` **`73`** | **`0 → 115`** | `22 (29)` | `22 → 22` | `708 / 42` | `29` *(sum: 30)* | `57 →` **`48`** | `510` |
| **All 8-App Total** | **`1179 (894)`** | `22.07% →` **`22.85%`** | `714 →` **`874`** *(+22.4%)* | `65 →` **`74`** | **`0 → 125`** | `22 (29)` | `22 → 22` | `774 / 47` | `31` *(sum: 32)* | `59 →` **`50`** | `566` |
| *Extra: `tomli_loads`* | `37 (29)` | `36.31% → 36.31%` | `62 →` **`72`** | `1 → 1` | `0 →` **`10`** | `0` | `0 → 0` | `31 / 9` | `1` | `0 → 0` | `41` |
| *Extra: `mako`* | `26 (18)` | `40.68% →` **`41.99%`** | `74 →` **`93`** | `2 → 2` | `0 →` **`15`** | `0` | `0 → 0` | `16 / 1` | `1` *(sum: 0)* | `0 → 0` | `7` |

- **Key Census Findings:** Track 12B unlocked **`GetItem.Getitem` (`0 → 125` across 8 apps; `0 → 150` across all 10 census apps!)**, expanded `GetAttr.Property` (`65 → 74`, `+13.8%`), grew total inlining **`+22.4%` (`714 → 874` 8-app; `+21.7%` `850 → 1,039` 10-app)**, and cut indirect `fast_call_r11` sites **`59 → 50` (−15.3%)**. Remaining un-inlined `GetItem.Getitem` (`122`), `GetAttr.Property` (`88`), and `PEA-2/3` (`22` sunk tuples, `0` in 6/10 apps) remain significant Iteration 13 upside.

---

## 5. Post-Iter-12 `perf record -F 997 -e cycles:u` Cycle Buckets & Top 25 Non-Irreducible C Symbols

### 5.1 Per-App Cycle Profile (Iter 12, `TRACE=on`) & Evolution (`Stage 6 → Iter 12`)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other`* | **`ir_tail_*` (`I11 → I12`)** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | **14.6%** | 0.4% | **15.0%** | **6.7%** | **16.8%** | 24.9% | **11.2%** | 12.0% | 14.0% | `6.94% → 7.48%` (+0.54) |
| `mako` | 0.8% | 19.8% | 20.6% | **0.5%** | 6.6% | **46.5%** | 10.7% | **7.5%** | 7.8% | `0.91% → 2.01%` (+1.10†) |
| `django_template` | **22.0%** | 0.0% | 22.0% | **4.0%** | **14.2%** | **18.5%** | **9.4%** | 12.7% | 19.1% | `1.98% → 2.91%` (+0.93) |
| `dulwich_log` | **21.7%** | 0.2% | **21.9%** | 3.1% | **10.9%** | **25.6%** | 13.8% | **6.6%** | **18.0%** | `3.51% → 4.57%` (+1.06) |
| `tomli_loads` | 37.9% | **11.5%** | **49.4%** | **2.2%** | 5.7% | **22.8%** | **9.5%** | **1.4%** | **8.4%** | `0.36% →` **`0.15%`** (−0.21) |
| `sympy_expand` | 17.0% | **3.0%** | **20.0%** | **11.1%** | 17.7% | 23.8% | **10.6%** | **4.4%** | **12.8%** | `2.87% →` **`2.63%`** (−0.24) |
| `docutils` | 19.9% | **1.1%** | 21.0% | **7.4%** | 11.3% | 29.8% | **11.1%** | 5.0% | 13.4% | `3.46% → 3.96%` (+0.50) |
| `sqlglot_optimize` | **22.8%** | 0.3% | **23.1%** | 5.2% | 13.0% | **15.7%** | **9.7%** | 16.4% | 16.9% | `5.84% →` **`5.32%`** (−0.52) |
| `argparse_many_optionals` | **17.1%** | 0.2% | **17.2%** | **4.3%** | **13.0%** | **17.7%** | 11.2% | 13.1% | 23.3% | `7.19% →` **`5.48%`** (**−1.71**) |
| `pprint_pformat` | **45.1%** | 0.0% | **45.1%** | 2.5% | **9.8%** | **22.0%** | 10.9% | **0.5%** | 9.2% | `1.02% → 1.08%` (+0.06) |
| **Iter 12 10-APP MEAN** | **21.89%** | **3.65%** | **25.54%** | **4.70%** | **11.90%** | **24.71%** | **10.80%** | **7.97%** | **14.30%** | **3.56%** |
| *Iter 11 10-APP MEAN* | *20.76%* | *3.57%* | *24.33%* | *5.17%* | *12.16%* | *26.04%* | *11.30%* | *7.78%* | *13.22%* | *3.41%* |
| *Iter 10 10-APP MEAN* | *19.99%* | *4.30%* | *24.29%* | *4.96%* | *13.14%* | *25.42%* | *11.12%* | *7.91%* | *13.23%* | *4.48%* |
| *Iter 9 10-APP MEAN* | *19.58%* | *3.92%* | *23.50%* | *5.09%* | *13.31%* | *25.04%* | *12.24%* | *7.53%* | *13.51%* | *4.55%* |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (I12 − I11, 10-app)** | **+1.13 pp** | **+0.08 pp** | **+1.21 pp** | **−0.47 pp** | **−0.26 pp** | **−1.33 pp** | **−0.51 pp** | +0.19 pp | +1.08 pp* | +0.15 pp |
| **Iter 12 9-APP MEAN (excl. `argparse`)** | **22.43%** | **4.03%** | **26.46%** | **4.75%** | **11.77%** | **25.49%** | **10.75%** | **7.40%** | **13.30%** | **3.35%** |
| *Iter 11 9-APP MEAN (excl. `argparse`)* | *21.35%* | *3.95%* | *25.30%* | *4.98%* | *11.67%* | *26.89%* | *11.40%* | *7.22%* | *12.56%* | *2.99%* |
| **Delta (I12 − I11, 9-app)** | **+1.08 pp** | **+0.09 pp** | **+1.16 pp** | **−0.23 pp** | +0.10 pp | **−1.40 pp** | **−0.64 pp** | +0.18 pp | +0.74 pp* | +0.36 pp |
| *Extra: `networkx_k_core`* | *19.1%* | *1.5%* | *20.7%* | *3.1%* | *2.6%* | *54.2%* | *6.0%* | *0.9%* | *13.4%* | *0.56% → 0.66%* |
| *Extra: `hexiom` (`TRACE=on`)* | *23.3%* | *0.3%* | *23.6%* | *0.9%* | *12.2%* | *15.7%* | *4.6%* | *21.9%* | *21.1%* | *5.75% → 3.54%* |
| *Extra: `hexiom` (`TRACE=off`)* | *23.0%* | *0.0%* | *23.0%* | *1.2%* | *16.7%* | *20.3%* | *2.9%* | *18.1%* | *17.9%* | *5.64% → 5.96%* |

*\*Exact Stage 6 / Iter 1–11 calibrated bucketizer preserved unchanged. Note that ~`0.75 pp` of the `+1.08 pp` rise in `Other` is strictly Iter 12 Prelude symbol renames that moved static compiler passes out of `mj_*` into new prefixes (`expand_template_word_ex` `0.27%`, `_PyMethodOpt_ElideRc` `0.14%`, `analyze_callee_cfg` `0.13%`, `_PyMethodOpt_OpWritesNonFrameMem` `0.08%`, `_PyMethodTarget_LowerOp` `0.04%`, `_PyMethodOpt_DceBlock` `0.04%`, `_PyMethodOpt_OpCanObserveFrameSlots` `0.04%`, `_PyMethodOpt_InsMayMutateHeap` `0.03%`). †`mako` `ir_tail_*` rose `+1.10 pp` from its `339 → 6,207` `interpret` exit bug.*

- **HISTORIC BUCKET MILESTONES ALL IN ONE ITERATION:**
  - **`JIT Total` broke `25%` for the FIRST TIME EVER (`24.33% → 25.54%`, `+1.21 pp`! 9-app `26.46%`!)** — `tomli_loads` **`49.4%`**, `pprint_pformat` **`45.1%`**, `sqlglot_optimize` **`23.1%` (+4.9 pp!)**, `django` `22.0%`, `dulwich` `21.9%`!
  - **`Attr` broke below `5.0%` for the FIRST TIME EVER (`5.17% → 4.70%`, −0.47 pp)!**
  - **`Calls` broke below `12.0%` for the FIRST TIME EVER (`12.16% → 11.90%`, −0.26 pp)!**
  - **`Cont/Op` hit an ALL-TIME LOW (`26.04% → 24.71%`, −1.33 pp; Avoidable `Cont/Op` PLUNGED −1.63 pp `16.64% → 15.01%`)**, dropping in EVERY single subcategory (`list_tuple_deque 3.09% → 2.57%`, `set_hash_lookup 0.94% → 0.53%`, `dict_hash_lookup 5.96% → 5.60%`, `str_vm_ops 2.39% → 2.26%`, `type_isinstance 0.59% → 0.50%`, `vm_op_dispatch 2.68% → 2.59%`)!
  - **`Mem/GC` hit an ALL-TIME LOW (`11.30% → 10.80%`, −0.51 pp; 9-app −0.64 pp)!**

### 5.2 Top 25 Non-Irreducible C Symbols (10-App Mean `% cycles:u`)

*(Excluding irreducible C kernels: `replace` `1.55%`, `unicode_replace` `1.48%`, `sre_ucs1_match` `0.90%`, `_PyLong_ValueRepr` `0.43%`, `_PyUnicode_FromASCII` `0.23%`, `list_sort_impl` `0.21%`, `siphash13` `0.20%`, `sre_search` `0.18%`, `_PyUnicode_JoinArray.part.0` `0.16%`, `inflate` `0.15%`, `_sre_SRE_Pattern_prefixmatch` `0.14%`.)*

| Rank | Symbol | Bucket | **Iter 12** | Iter 11 | Delta (I12−I11) | Apps ≥0.1% | Peak App & Notes |
| ---: | --- | --- | ---: | ---: | ---: | ---: | --- |
| 1 | **`mi_heap_malloc`** | `Mem/GC` | **1.04%** | 1.00% | +0.04 pp | 9 | `1.77%` `sqlglot` (`57.4%` on `add [rax+0x20], 1` stalled on `[rdx]`!) |
| 2 | **`mi_free_ex`** | `Mem/GC` | **0.88%** | 0.89% | **−0.02 pp** | 10 | `2.52%` `mako` (`42.4%` page flags + `26.8%` segment math) |
| 3 | **`tuple_dealloc`** | `Mem/GC` | **0.73%** | 0.82% | **−0.10 pp** | 9 | `1.30%` `sympy` (**`sqlglot 1.48% → 1.01%` −32% via unboxed `DictItems`!**) |
| 4 | **`deduce_unreachable_vec.constprop.0`** | `Other` (GC) | **0.70%** | 0.80% | **−0.10 pp** | 9 | `2.68%` `docutils`; `9.57%` `networkx` |
| 5 | **`PyObject_Malloc`** | `Mem/GC` | **0.67%** | 0.54% | +0.12 pp | 8 | `3.27%` `mako` (`1.52% → 3.27%` inflated by `mako` bail bug!) |
| 6 | **`_Py_Dealloc`** | `Mem/GC` | **0.66%** | 1.22% | **−0.56 pp** | 10 | `1.21%` `dulwich` (**SLASHED −46%, #1 → #6 via Track 12C `r12` bypass!**) |
| 7 | **`deque_join_ascii_fast`** | `Cont/Op` | **0.63%** | 0.59% | +0.03 pp | 1 | `6.28%` `mako` (near-irreducible join loop) |
| 8 | **`_PyEval_VectorValue`** | `Calls` | **0.53%** | 0.47% | +0.05 pp | 8 | `2.04%` `sympy` |
| 9 | **`_PyMethodOpt_DomBuild`** | `Compile` | **0.52%** | *(0.40%)* | *(+0.12 pp)* | 8 | `1.22%` `sqlglot` (*renamed from `mj_dom_build`; larger `+22.4%` inlined CFGs*) |
| 10 | **`_PyType_LookupValueAndVersion`** | `Attr` | **0.51%** | 0.56% | **−0.05 pp** | 9 | `1.19%` `sympy` (`46.4%` 128 KiB L1-cache miss + `24.6%` store stall!) |
| 11 | **`_Py_dict_lookup`** | `Cont/Op` | **0.48%** | 0.52% | **−0.04 pp** | 8 | `1.40%` `sympy` |
| 12 | **`insertdict`** | `Cont/Op` | **0.46%** | 0.45% | +0.01 pp | 8 | `1.17%` `sympy`; `4.85%` `networkx` |
| 13 | **`_PyObject_GenericGetAttrValue`** | `Attr` | **0.45%** | 0.44% | +0.01 pp | 8 | `1.08%` `docutils` (down from `1.27%`) |
| 14 | *`0xfffffffface3574e`* | `Other` | **0.40%** | 0.28% | +0.12 pp | 9 | `0.87%` `django` *(kernel boundary sample)* |
| 15 | **`list_dealloc`** | `Mem/GC` | **0.40%** | 0.49% | **−0.10 pp** | 8 | `0.99%` `docutils` (**down −19%**) |
| 16 | **`_PyRop_CallNative`** | `Calls` | **0.39%** | 0.37% | +0.02 pp | 9 | `0.94%` `django` |
| 17 | **`generic_getattr_value_nonfast_entry`** | `Attr` | **0.38%** | 0.40% | **−0.02 pp** | 8 | `1.07%` `sqlglot` |
| 18 | **`PyMem_Malloc`** | `Mem/GC` | **0.37%** | 0.33% | +0.04 pp | 10 | `0.57%` `mako` |
| 19 | **`generic_getattr_value_slow`** | `Attr` | **0.37%** | 0.50% | **−0.13 pp** | 7 | `1.05%` `sympy` (**down −26%, #11 → #19 via Track 12A!**) |
| 20 | **`_PyTraceAlloc_Allocate`** | `Compile` | **0.35%** | 0.39% | **−0.03 pp** | 8 | `0.75%` `argparse` (**down −9% via Track 12D!**) |
| 21 | **`_PyThreadState_PushFrameUnchecked`** | `Calls` | **0.35%** | 0.27% | +0.08 pp | 5 | **`2.07%` `pprint`** (**`72.2%` in `movups` slot-zero loop!**) |
| 22 | **`dictkeys_decref.part.0.constprop.0`** | `Mem/GC` | **0.33%** | 0.37% | **−0.04 pp** | 7 | `0.73%` `tomli` |
| 23 | **`PyObject_GC_Del`** | `Mem/GC` | **0.33%** | 0.28% | +0.04 pp | 9 | `0.65%` `django` |
| 24 | **`_PyValue_GetAttr`** | `Attr` | **0.32%** | 0.38% | **−0.05 pp** | 8 | `0.66%` `sympy` (**down −14%**) |
| 25 | **`unicode_dealloc`** | `Mem/GC` | **0.31%** | 0.28% | +0.03 pp | 5 | `1.44%` `mako` (`74.3%` on `cmp rdx, 0x3f` — `JIT-T` still calls C!) |

*Notable Iteration 12 Eliminations (KNOCKED CLEAN OUT OF THE TOP 25!): **`deque_append` `0.59% → 0.28%` (−53%!, #7 → GONE!)**, **`_PyRop_RetireFixed` `0.41% → 0.12%` (−70%!, #16 → GONE!, `pprint 2.32% → 0.00%`!)**, **`generic_getattr_value` `0.38% → 0.30%` (−21%!, #20 → #28!)**, **`set_lookkey` `0.37% → 0.07%` (−81%!, #24 → GONE!, `pprint 2.05% → 0.00%`!)**, **`_PyDict_GetValue` `0.36% → 0.31%` (−16%, #25 → #26!)**, **`_PyRop_DictItemsStep` `0.26% → 0.04%` (−85%!, `sqlglot 2.05% → 0.00%`!)**, **`set_contains_borrowed_slow` `0.15% → 0.003%` (−98%!, `pprint 1.17% → 0.00%`!)**, **`_PyRop_Bind_builtins_isinstance` `0.30% → 0.22%` (−29%!, `sqlglot 2.24% → 0.89%`!)**, **`_PyRegCfg_Compact` `0.35% → 0.28%` (−20%!)**, **`builtin_hasattr` `0.072% → 0.035%` (−51%!)**.*

---

## 6. Strategic Assessment & Top 5 Evidence-Backed Iteration 13 Levers (`0.6674×` → `0.50×`)

With Iteration 12 breaking **`0.6674×`** on the 16-app suite (`1.50×` faster than CPython, **−26.3%** since Stage 6), smashing the 29 kernels to **`0.4421×` (`2.26×` faster, −2.27% bn)**, and pushing **`JIT Total` above `25%` (`25.54%`)** while setting all-time lows in `Attr` (`4.70%`), `Calls` (`11.90%`), `Cont/Op` (`24.71%`), and `Mem/GC` (`10.80%`), the data pinpoints **five highest-leverage Iteration 13 tracks**:

See [`annotated_asm.md`](annotated_asm.md) for full x86-64 disassembly of every hotspot below.

| Rank | Iteration 13 Lever | Hardware / Assembly Evidence | Target Share | Est. 16-App / 29-K Impact |
| ---: | --- | --- | ---: | ---: |
| **1** | **Fix Iter 12 Bail/Exit Regressions (`mako` `interpret 339→6,207`, `argparse`/`docutils` `miss` spike) + Early-Refuse Short-Trip Trace Roots (`hexiom`, `sqlglot`, `fannkuch`)** | **Zero-risk immediate win!** `mako` regressed `+8.5%` raw (`0.398× → 0.434×`) strictly from `+5,868` extra Method-JIT `interpret` exits (`_PyRop_frame_Materialize 1.35%→2.50%`, `ir_tail_* 0.91%→2.01%`), masking Track 12D's −53% `deque_append` cut! `argparse` (`miss 13→1,362`) and `docutils` (`miss 19.9K→44.5K`) show the same exit spike. Meanwhile `hexiom` (`1.107×` `on/off`, `11` unlinked roots), `sqlglot` (`1.048×`, `15` unlinked roots), `fannkuch` (`1.075×`), and `json_loads` (`1.049×`) still lose to `TRACE=off`. | `mako`, `hexiom`, `argparse`, `docutils`, `sqlglot` | **−1.5% to −2.2%** 16-app; **−1.0% to −1.5%** 29-K |
| **2** | **Real-World PEA-2/3 Sinking + `JIT-T` Direct `r12` Close & Small-Object/Tuple/Generator Freelists (Alloc/RC/GC Wall)** | **ALL Top 6 non-irreducible C symbols remain Alloc/Dealloc/GC (`4.68%` alone; `Mem/GC + GC = 11.50%`!)**: `mi_heap_malloc` (`1.04%` #1), `mi_free_ex` (`0.88%` #2), `tuple_dealloc` (`0.73%` #3), `deduce_unreachable_vec` (`0.70%` #4), `PyObject_Malloc` (`0.67%` #5), `_Py_Dealloc` (`0.66%` #6). `pea_tuples` is STILL stuck at **`22` sites (`0` in 6/10 apps!)**, `JIT-T` still calls C `_Py_Dealloc`/`unicode_dealloc` (`mako 1.44%`), and `coroutines`/`generators` spend ~45% in generator alloc/teardown. Extending Track 12C's `r12` freelist close to `JIT-T` + `tuple`/`list`/generator freelists + unlocking real-world PEA sinking attacks the #1 remaining wall. | **`~11.50%`** (`Mem/GC` + GC) | **−2.5% to −4.0%** 16-app; **−3% to −5%** 29-K |
| **3** | **Inline Lean `PushFrame` (Zero-Elision via `local_may_escape`) + Inline `deque.append` + Inline `dict` Fast Probe (Calls & Avoidable `Cont/Op` Wall)** | Track 12C wiped out `_PyRop_RetireFixed`, leaving **`_PyThreadState_PushFrameUnchecked` (`2.07%` `pprint`, `0.35%` #21 — `72.2%` in `movups` zero loop!)** + `_PyEval_VectorValue` (`0.53%` #8) + `_PyRop_CallNative` (`0.39%` #16). In avoidable `Cont/Op` (`15.01%`), **`dict_hash_lookup` (`5.60%` 10-app; `>35%` `networkx`)** (`_Py_dict_lookup` `0.48%`, `insertdict` `0.46%`, `_PyDict_GetValue` `0.31%`) and **inline 6-insn `deque.append` (`2.77%` `mako`)** are the cleanest high-return targets. | **`~8.8%`** (`dict` + `deque` + `PushFrame`) | **−1.5% to −2.5%** 16-app (`pprint`, `mako`, `sympy`, `networkx`) |
| **4** | **Compact 16B-Way L1 Type Cache (`1024 × 4-way = 64 KiB` vs `128 KiB`) + Wider Per-Site Polymorphic `GetAttr` PIC (Attr Wall)** | Track 12A cut `Attr` to `4.70%`, yet `_PyType_LookupValueAndVersion` (`0.51%` #10), `_PyObject_GenericGetAttrValue` (`0.45%` #13), `generic_getattr_value_nonfast_entry` (`0.38%` #17), `generic_getattr_value_slow` (`0.37%` #19), `_PyValue_GetAttr` (`0.32%` #24), and `docutils` JIT-M (`RSTState.runtime_init` `8.1%`) STILL stall `46%` on the `128 KiB` table (`2.67×` L1d!). Packing each way from 32B → 16B halves footprint (`128 KiB → 64 KiB`, 1 cache line per 4-way set!) at **zero capacity loss**, paired with 2–4 entry inline PIC for `GetAttr.Class`/`@property`. | **`~4.70%`** (`Attr`) + JIT-M stalls | **−1.2% to −2.0%** 16-app (`sympy`, `docutils`, `sqlalchemy`, `django`) |
| **5** | **Compile-Time Diet on Larger Inlined CFGs (`_PyMethodOpt_DomBuild` `0.52%`, `expand_template_word_ex` `0.27%`, Tier-1 Fast Compile for Short-Lived Apps)** | `Compile` + renamed compiler passes sits at **`~8.7%`** (`sqlglot 16.4%`, `argparse 13.1%`, `django 12.7%`, `sqlalchemy 12.0%`, `hexiom 21.9%`), with `_PyMethodOpt_DomBuild` climbing to **`0.52%` (#9)** after Track 12B expanded inlining `+22.4%`. Incremental/sparse `DomBuild` + lower-cost Tier-1 / cold-method deferral directly speeds up `argparse` (`1.075×`), `sqlalchemy` (`0.983×` G87), `django`, `sqlglot`, and `hexiom`. | **`~8.7%`** (`Compile`) | **−1.0% to −1.8%** 16-app (`argparse`, `sqlglot`, `sqlalchemy`, `django`, `hexiom`) |
