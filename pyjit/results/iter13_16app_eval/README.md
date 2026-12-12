# Iteration 13 (`6145b941815`) Post-Landing Benchmark & Perf/Asm Evaluation

**Candidate Binary:** `tj95-release` @ `6145b941815` (`pyjit-golden-20261211-iter13-fastentry-pea-genfl-pushframe-pic`)  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), archived Iter 12 (`pyjit/results/iter12_16app_eval/` — `4f64114eda0` post-hotfix `apps_16.json`, `dd9141eb956` `kernels_29`/`perf_*`, verified byte-for-byte unmodified via SHA-256), archived Iter 11 (`5cb9af433b8` in `pyjit/results/iter11_16app_eval/`, verified byte-for-byte unmodified via SHA-256), Iter 10 (`abfbc695afd`), Iter 9 (`dcf06dc5930`), Iter 8 (`d60c27dac36`), Iter 7 (`8887ec8c485`), Iter 6 (`a1598f9c803`), Iter 5 (`8bec85b9eb5`), Iter 4 (`282245fc07b`), Iter 3 (`8181b7b66f6`), Iter 2 (`737b5c82e7d`), Iter 1 (`7ccbe7f3868`), and Stage 6 (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`).  
**Methodology:** 100% matched to Iter 11/12 (`run_iter13_eval.py`) — quiet CPU 15 inside `bench.slice` (`bench-run.sh` wrapping outer driver so all children inherit `bench.slice`, gated on `<15%` host CPU via `/proc/stat`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact Stage 6 / Iter 1–12 schedules (`Core 8`: 3 rounds, `Other 8`: 2 rounds, `29 Kernels`: 2 rounds × 5 runs, per-benchmark `timeout=90`); non-multiplexed 2-pass `perf stat` across 10 canonical apps + `networkx_k_core` + `hexiom` (`TRACE=on`/`off`) + `-X method_dump=summary` Tier-2/PEA/leaf counts; `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) using the exact Stage 6 / Iter 1–12 calibrated symbol bucketizer; live JIT-M x86-64 disassembly (64B `_PyInterpreterFrame`, cross-unit `call rel32` classified as `call_dispatch_tstate`); `-X method_dump=cfg/inline` + byte-exact `fast_entry`/`fast_entry_tuple2`/`leaf_entry`/`call r11`/`call rel32` census; `perf annotate -M intel` on top 25 non-irreducible C hotspots + per-app focus hotspots + live JIT-M windows + targeted `coroutines`, `richards`, `deltablue`, & `chaos` `TRACE=on` kernel profiles.  
**Artifacts:** `apps_16.json`, `kernels_29.json`, `perf_stat.json`, `perf_buckets.json`, `cont_decomposition.json`, `jitm_patterns.json`, `inlining_census.json`, `hot_annotates.txt`, `annotated_asm.md`.

---

## Executive Headline

1. **LANDMARK DOUBLE BREAKTHROUGH — Core 8 BROKE `0.60×` (`0.5917×`, `1.69×` Faster!), ALL 16 Hit All-Time Best `0.6503×` (`1.54×` Faster, −1.81% bn vs Post-Hotfix Iter 12 `0.6623×`!), AND 29 Kernels Smashed to `0.4342×` (`2.30×` Faster, −1.81% bn, Breaking `0.50×` vs `golden87` at `0.4928×`!), With `TRACE=on` Solidly Beating `TRACE=off` (`0.9932×`)!**
   - **ALL 16 apps (`TRACE=on`):** **`0.6503×`** across the 14 baseline-comparable apps (**−1.81% base-norm / −1.18% raw vs post-hotfix Iter 12 `0.6623×`**, **−3.12% bn vs Iter 11 `0.6712×`**, **−5.27% bn vs Iter 10 `0.6865×`**, **−28.21% cumulative vs Stage 6 `0.906×`!**); **`0.6657×`** vs `golden87` across all 16 apps (**−0.99% G87-norm**, **16/16 beat `golden87`**, **13/14 beat `baseline`**, **10/14 improved base-norm**, **11/16 improved raw**, **10/16 improved G87-norm**!). **`TRACE=off` reached `0.6566×`**, and **`TRACE=on / TRACE=off` flipped to `0.9932×`** (`TRACE=on` beat `TRACE=off` on **11/16 apps!**).
   - **Core 8 apps:** **FIRST SUB-`0.60×` RESULT EVER — `0.5917×` (`1.69×` faster than CPython!, −2.63% bn / −1.97% raw vs Iter 12 `0.6077×`, −3.65% bn vs Iter 11 `0.614×`, −27.7% vs Stage 6!; `0.6447×` vs `golden87` −1.90% G87-norm; `TRACE=off` `0.6006×`; `on/off = 0.9863×` — `TRACE=on` beat `TRACE=off` on 6/8 Core 8 apps!)**. Broad wins across 7 of 8 apps: **`hexiom` CRUSHED −10.18% bn / −10.70% raw (`0.617× → 0.554×`, `on/off 1.107× → 0.997×`, `ins −6.0%`!)**, **`html5lib` −3.33% bn / −2.52% raw (`0.677× → 0.655×`)**, **`django_template` −2.33% bn (`0.649× → 0.634×`, `off 30.05 ms` −0.98% raw)**, **`tomli_loads` −1.80% bn / −2.07% raw (`0.389× → 0.382×` = `2.62×` faster!, `L1d −13.3%`, `ins −1.9%`!)**, **`mako` −1.70% bn / −1.93% raw (`0.425× → 0.418×`, `on/off = 0.890×`)**, **`dulwich_log` −0.35% bn / −2.04% raw (`0.797× → 0.794×`, `on/off = 0.988×`)**, **`sqlalchemy_declarative` −0.27% raw / −0.70% G87-norm (`0.977×` vs G87, `on/off = 0.994×`)**. *(Only Core 8 drag: `sympy_expand` `+1.70%` bn / `+1.44%` raw to `0.870×`, `off` flat `+0.29%`.)*
   - **Other 8 apps:** **`0.7147×`** vs baseline (**−0.98% bn / −0.38% raw vs Iter 12 `0.7217×`**, **−2.58% bn vs Iter 11 `0.734×`**, **−28.8% vs Stage 6!**; **`0.6873×`** vs `golden87`; `TRACE=off` `0.7178×`, **`on/off = 1.0002×`**). Standouts: **`pprint_pformat` CRUSHED to `0.505×` (`1.98×` faster — 0.5% from `0.50×`!, −2.96% bn / −1.99% raw, `_PyThreadState_PushFrameUnchecked 2.07% → 0.00%`, `ins −2.2%`, `L1i −14%`!)**, **`argparse_many_optionals` −2.53% bn / −1.94% raw (`1.052× → 1.026×`, `on/off 0.977×` — knocking on `<1.00×`!)**, **`docutils` −1.21% bn / −1.78% raw (`0.867× → 0.857×`, `on/off 0.977×`, `ins −1.4%`!)**, **`chameleon` −0.41% bn / −2.19% raw (`0.707× → 0.704×`, `on/off 0.965×`)**, **`sqlglot_optimize` flat `0.674×` (`off 41.26 ms` −1.61% raw = `0.640×`!, `ins −2.5%`, `L1i −10%`)**. *(Only Other 8 drag: `networkx_k_core` `+4.01%` raw / `+1.81%` G87-norm `0.834×` on `TRACE=on` while `TRACE=off` improved −0.39% to `1980 ms`, `on/off = 1.032×`.)*
   - **29 Canonical Kernels (`TRACE=on`):** **SMASHING NEW ALL-TIME BEST `0.4342×` (`2.30×` faster than CPython!, −1.81% bn / −2.10% raw vs Iter 12 `0.4421×`, −4.04% bn vs Iter 11 `0.4524×`, −17.3% vs Stage 6 `0.525×`!)** and **BROKE `0.50×` vs `golden87` at `0.4928×`!** **28 Kernels (excl. `unpack_sequence`)**: **`0.5119×` (`1.95×` faster!, −1.86% bn / −2.10% raw; `I13/G87 = 0.5838×`; `TRACE=off = 0.5562×`, `on/off = 0.9203×`!)**; **26 Kernels (excl. 3 `deepcopy*`)**: **`0.4213×` (−2.08% bn / −2.36% raw)**. **18/29 kernels improved base-norm (18/29 raw)!** Standouts: **`coroutines` CRUSHED −17.08% bn (`0.712× → 0.591×` ALL-TIME BEST!, `Mem/GC 24.63% → 6.16%`!)**, **`fannkuch` −7.86% bn (`0.720× → 0.663×`, `on/off 0.999×`)**, **`xml_etree_parse` −7.32% bn (`0.902× → 0.836×`)**, **`comprehensions` −5.36% bn (`0.676× → 0.640×`)**, **`float` −4.80% bn (`0.243× → 0.231×` ALL-TIME BEST!)**, **`json_loads` −4.59% bn (`0.847× → 0.808×`, `on/off 0.998×`)**, **`xml_etree_iterparse` −3.94% bn (`0.753×`)**, **`raytrace` −3.50% bn (`0.331×`)**, **`chaos` −3.34% bn (`0.435× → 0.420×` ALL-TIME BEST!)**, **`nqueens` −3.11% bn (`0.695×`)**, **`regex_compile` −2.87% bn (`0.664×`)**, **`deepcopy_memo` −2.13% bn (`0.406×`)**, **`richards` −1.37% bn (`0.241×`, `on/off 0.997×`)**. *(Drags: `logging_format +3.10%`, `logging_simple +3.04%`, `nbody +2.85%`, `deepcopy +2.59%`, `xml_etree_generate +2.42%`.)*

2. **Full Trajectory (`Stage 6 → Iteration 13`, Geomean vs Upstream CPython, Lower is Faster):**

| Suite | `S6` (`b4b7656`) | `I1` (`7ccbe7f`) | `I2` (`737b5c8`) | `I3` (`8181b7b`) | `I4` (`282245f`) | `I5` (`8bec85b`) | `I6` (`a1598f9`) | `I7` (`8887ec8`) | `I8` (`d60c27d`) | `I9` (`dcf06dc`) | `I10` (`abfbc69`) | `I11` (`5cb9af4`) | `I12` (`4f64114`* ) | **`I13` (`6145b94`)** | Cumul. vs `S6` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Core 8 Apps (7 base)** | 0.818× | 0.785× | 0.764× | 0.743× | 0.714× | 0.689× | 0.686× | 0.676× | 0.686× | 0.632× | 0.622× | 0.614× | 0.608× | **0.5917×** *(G87: 0.645×)* | **−27.7%** |
| **Other 8 Apps (7 base)** | 1.003× | 0.952× | 0.911× | 0.875× | 0.844× | 0.841× | 0.821× | 0.825× | 0.807× | 0.769× | 0.758× | 0.734× | 0.722× | **0.7147×** *(G87: 0.687×)* | **−28.8%** |
| **ALL 16 Apps (14 base)** | 0.906× | 0.864× | 0.834× | 0.806× | 0.776× | 0.761× | 0.7505× | 0.7469× | 0.7442× | 0.6970× | 0.6865× | 0.6712× | 0.6623× | **0.6503×** *(off: 0.6566×)* | **−28.2%** |
| **29 Canonical Kernels** | 0.525× | 0.511× | 0.516× | 0.495× | 0.480× | 0.480× | 0.474× | 0.483× | 0.4686× | 0.4628× | 0.4506× | 0.4524× | 0.4421×* | **0.4342×** *(2.30×!)* | **−17.3%** |
| **28 Kernels (excl. `unpack`)** | 0.623× | 0.606× | 0.613× | 0.586× | 0.568× | 0.568× | 0.560× | 0.571× | 0.5541× | 0.5463× | 0.5323× | 0.5342× | 0.5216×* | **0.5119×** *(1.95×!)* | **−17.8%** |

*\*Iter 12 16-app ratios are from sealed post-hotfix `4f64114eda0` (`apps_16.json`: `0.6623×` ALL 16; pre-hotfix `dd9141eb956` was `0.6674×`); Iter 12 29-kernel and `perf_*` baselines are from sealed `dd9141eb956`.*

3. **Per-Track Iteration 13 Verification (Tracks 13A–13D Directly Verified in Hardware, Census & `perf`):**
   - **Track 13A (`JIT-T` Shared Direct Close + Typed Freelist + Small-Gen Freelist + Real-World PEA, `4e6dce9456d`):**
     - **10-App `Mem/GC` plunged −0.62 pp to ALL-TIME LOW `10.17%` (`10.80% → 10.17%`)!**
     - **`JIT-T` `trace_code_bytes` contracted −32% to −80% across EVERY traced app:** `mako 94.0 → 42.5 KB` (−55%), `docutils 215.2 → 81.8 KB` (−62%), `sympy 141.1 → 82.2 KB` (−42%), `sqlalchemy 61.8 → 36.2 KB` (−41%), `sqlglot 46.7 → 24.1 KB` (−48%), `django 18.7 → 10.6 KB` (−44%), `networkx 26.1 → 14.4 KB` (−45%)!
     - **`unicode_dealloc` −40% (`0.314% → 0.189%`; `mako 1.44% → 0.60%` −58%, `sqlglot 0.46% → 0.00%`)**, **`_Py_Dealloc` −15% (`0.664% → 0.562%`, #6 → #8!)**, **`mi_heap_malloc` −16% (`1.041% → 0.875%`)**.
     - **Small-generator freelist:** **`coroutines` −17.08% bn (`0.712× → 0.591×` ALL-TIME BEST!)**, **`coroutines` `Mem/GC` PLUNGED −75% (`24.63% → 6.16%`)** as `_PyObject_GC_NewVar` (`5.21%`), `mi_free_ex` (`5.17%`), and `mi_heap_malloc` (`4.20%`) all dropped to **`0.00%`**!
     - **Real-world PEA DOUBLED (`22 → 44` sunk tuples across 8 canonical apps, +100%!; `21 → 41` methods; `22 → 46` across 10 apps, +109%!):** `docutils 13→21`, `sqlglot 1→8` (`9` in `perf_stat`), `sympy 6→10` (`11` in `perf_stat`), `sqlalchemy 2→5`, `tomli 0→1`, `mako 0→1` (`perf_stat`), plus `chaos` `GVector.__sub__` (`0.420×` ALL-TIME BEST, **−3.34% bn**!).
   - **Track 13B (Inline `frame.Allocate` + Unboxed `ForIter` Fusion + `deque.append` Fast Path, `76b3fb297ae`):**
     - **`_PyThreadState_PushFrameUnchecked` OBLITERATED −97% (`0.354% → 0.010%`, #21 → GONE!):** `pprint_pformat 2.07% → 0.00%` (−100%, wall time **−2.96% bn to `0.505×`**, `Calls 9.8% → 7.9%`, `L1i −14%`!), `tomli_loads 0.79% → 0.00%` (−100%, wall time **−1.80% bn to `0.382×`**, `L1d −13.3%`!), `argparse 0.16% → 0.00%`, `sympy 0.11% → 0.00%`, `dulwich 0.31% → 0.10%`!
     - Inside `JIT-M`, **`frame_header_rw` dropped −36% (`1.22% → 0.78%`)** and **`c_helper_call` dropped −37% (`1.23% → 0.77%` ALL-TIME LOW!)**.
     - `_PyRop_DictItemsStep` fell further **`0.038% → 0.017%`** (−55%), `dictiter_next_key_value` **`0.058% → 0.040%`**.
     - *Audit finding on `deque.append`:* Track 13B wired inline `deque.append` in `JIT-M` only; `mako` executes in `JIT-T` (`23.6%` vs `0.7%` `JIT-M`) and still spends **`6.28%`** (#7 across 10 apps!) in C `deque_append` — wiring `deque.append` into `JIT-T` is a top Iter 14 win!
   - **Track 13C (Zero-Frame Leaf `_PyType_LookupValueAndVersion` + Wider `FB_POLY` Attr/Class PIC, `3adec27b9e3`):**
     - **Verified verbatim in `hot_annotates.txt`:** `_PyType_LookupValueAndVersion` is now a clean 32-insn zero-frame Way-0 leaf (zero `push`, zero `sub rsp`, zero `memmove@plt`, tail-calling `type_lookup_value_and_version_slow` `0.036%`), cutting `sympy` `1.19% → 0.98%` (−18%), `dulwich` `0.50% → 0.31%` (−38%), `sqlglot` `0.40% → 0.23%` (−43%).
     - `_PyValue_GetAttr` dropped **`0.322% → 0.254%` (−21%)**, `_PyAttr_FrameClaimable` **`0.152% → 0.116%` (−24%)**, and per-app `Attr` fell on `django` (`4.0% → 3.4%`), `dulwich` (`3.1% → 2.5%`), `sqlglot` (`5.2% → 4.7%`), `pprint` (`2.5% → 2.2%`), while `JIT-M` guards fell **`33.87% → 32.12%` (−1.75 pp ALL-TIME LOW!)**.
     - *Audit finding:* `_PyObject_GenericGetAttrValue` (`0.50%` #10, `1.25%` `docutils`) still allocates a 5-register + 64B stack frame on Way-0 hits AND both it and `_PyType_LookupValueAndVersion` still stall `22.5%–53.8%` probing the `128 KiB` (`1024 × 4 × 32B`) L1 table!
   - **Track 13D (`fast_entry` Restore + Short-Trip Prefilter + Compile Diet, `6145b941815`):**
     - **Restored `TRACE=on/off` parity across the board (`16-app on/off 1.0000× → 0.9932×`, `11/16` apps faster with `TRACE=on`!):** **`hexiom` −10.18% bn (`0.617× → 0.554×`, `on/off 1.107× → 0.997×`, `roots 14→4`, `unlinked 11→3`, `Compile 21.9% → 15.7%`, `ins −6.0%`!)**, **`fannkuch` −7.86% bn (`on/off 1.075× → 0.999×`)**, **`json_loads` −4.59% bn (`on/off 1.049× → 0.998×`)**, **`comprehensions` −5.36% bn**, **`richards` `on/off 1.029× → 0.997×`**, **`docutils` `on/off 1.009× → 0.977×`**, **`argparse` `on/off 1.014× → 0.977×` (−2.53% bn!)**.
     - **Direct `call rel32` sites jumped +10.4% (`566 → 625` across 8 census apps; `1,388 → 1,510` +8.8% across 13 `perf record` runs; `hexiom 52 → 62` matching `hexiom_off`!)**.
     - **`_PyMethodOpt_DomBuild` SLASHED −33% (`0.520% → 0.347%`, #9 → #22!)**, pushing **10-app `Compile` `7.97% → 7.57%` (−0.40 pp; 9-app `7.40% → 6.78%`, −0.62 pp!)** — and **ALL 13/13 `perf stat` runs reduced total retired instructions!**

4. **Exact Distance to `0.50×` (`2.00×` Speed):** From **`0.6503×`** (`1.54×` speed) to **`0.500×`** now requires a **`−23.1%`** wall-time cut (down from `−24.5%` post-hotfix Iter 12, `−25.5%` Iter 11, `−27.2%` Iter 10, `−28.3%` Iter 9, and `−44.8%` Stage 6!). With the irreducible C-kernel floor at **`9.44%`** (`10.37%` incl. `deque_join_ascii_fast` `0.71%` + `unicode_join_values_ascii_fast` `0.22%`), **`~89.6%–90.6%`** remains addressable — eliminating **`~25.6%`** of remaining addressable overhead reaches `0.50×`.

---

## 1. Full 16-App Real-World Wall-Time Suite (Quiet CPU 15, Interleaved Rounds)

*(Core 8: median of 3 interleaved rounds; Other 8: median of 2 interleaved rounds — exact Stage 6 / Iter 1–12 methodology. Iter 12 reference is sealed post-hotfix `4f64114eda0`.)*

| App | Base (ms) | Gold87 (ms) | I13-off (ms) | I13-on (ms) | **I13 / Base** | I12 / Base | I11 / Base | S6 / Base | **I13 / G87** | **I13 / I12 (raw)** | **I13 / I12 (base-norm)** | **I13 / S6 (base-norm)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 113.03 | 111.08 | **110.46** | N/A | N/A | N/A | N/A | **0.977×** | **−0.3%** | N/A *(G87: −0.7%)* | N/A | **0.994×** |
| `dulwich_log` | 67.37 | 64.96 | 54.14 | **53.48** | **0.794×** | 0.797× | 0.829× | 1.015× | **0.823×** | **−2.0%** | **−0.4%** *(G87: −1.6%)* | **0.783×** | **0.988×** |
| `django_template` | 48.60 | 49.76 | **30.05** | 30.81 | **0.634×** | 0.649× | 0.684× | 0.930× | **0.619×** | +3.0% | **−2.3%** *(off: −1.0%)* | **0.682×** | 1.026× |
| `mako` | 13.59 | 12.31 | 6.37 | **5.67** | **0.418×** | 0.425× | 0.398× | 0.637× | **0.461×** | **−1.9%** | **−1.7%** *(off: −1.4%)* | **0.655×** | **0.890×** |
| `html5lib` | 67.19 | 64.80 | 44.22 | **43.99** | **0.655×** | 0.677× | 0.683× | 0.867× | **0.679×** | **−2.5%** | **−3.3%** *(G87: −3.6%)* | **0.755×** | **0.995×** |
| `tomli_loads` | 2255.77 | 2059.19 | 866.41 | **862.73** | **0.382×** | 0.389× | 0.407× | 0.605× | **0.419×** | **−2.1%** | **−1.8%** *(G87: −3.2%)* | **0.632×** | **0.996×** |
| `sympy_expand` | 455.39 | 501.09 | **392.34** | 396.40 | 0.870× | 0.856× | 0.884× | 1.058× | 0.791× | +1.4% | +1.7% *(off: +0.3%)* | **0.822×** | 1.010× |
| `hexiom` | 6.27 | 6.02 | 3.48 | **3.47** | **0.554×** | 0.617× | 0.594× | 0.734× | **0.577×** | **−10.7%** | **−10.2%** *(G87: −11.0%)* | **0.755×** | **0.997×** |
| **GEOMEAN (Core 8)** | | | | | **0.5917× (7)** | 0.6077× (7) | 0.614× (7) | 0.818× (7) | **0.6447× (8)** | **−2.0% (8)** | **−2.6% (7)** *(G87: −1.9%)* | **0.723× (7)** | **0.986× (8)** |
| `chameleon` | 12.08 | 14.07 | 8.80 | **8.50** | **0.704×** | 0.707× | 0.718× | 1.077× | **0.604×** | **−2.2%** | **−0.4%** *(G87: −1.3%)* | **0.653×** | **0.965×** |
| `docutils` | 2399.37 | 2726.95 | 2104.42 | **2055.12** | **0.857×** | 0.867× | 0.875× | 1.129× | **0.754×** | **−1.8%** | **−1.2%** *(G87: −1.3%)* | **0.758×** | **0.977×** |
| `sqlglot_optimize` | 64.45 | 68.28 | **41.26** | 43.41 | 0.674× | 0.673× | 0.732× | 0.942× | **0.636×** | **−0.2%** | +0.1% *(off: −1.6%!)* | **0.715×** | 1.052× |
| `pyflate` | 393.74 | 329.00 | 215.31 | **214.77** | 0.545× | 0.545× | 0.537× | 0.802× | **0.653×** | +0.5% | +0.1% *(G87: −0.9%)* | **0.680×** | **0.997×** |
| `pprint_pformat` | 2069.52 | 2299.91 | 1046.38 | **1045.06** | **0.505×** | 0.520× | 0.540× | 0.925× | **0.454×** | **−2.0%** | **−3.0%** *(G87: −0.5%)* | **0.546×** | **0.999×** |
| `argparse_many_optionals` | 0.69 | 0.77 | 0.72 | **0.70** | **1.026×** | 1.052× | 1.061× | 1.155× | **0.920×** | **−1.9%** | **−2.5%** *(G87: −0.8%)* | **0.888×** | **0.977×** |
| `bpe_tokeniser` | 4861.65 | 5332.22 | **4016.11** | 4036.66 | 0.830× | 0.829× | 0.810× | 1.042× | 0.757× | +0.8% | +0.1% | **0.797×** | 1.005× |
| `networkx_k_core` | N/A* | 2452.60 | **1980.25** | 2044.46 | N/A | N/A | N/A | N/A | 0.834× | +4.0% | N/A *(off: −0.4%, G87: +1.8%)* | N/A | 1.032× |
| **GEOMEAN (Other 8)** | | | | | **0.7147× (7)** | 0.7217× (7) | 0.734× (7) | 1.003× (7) | **0.6873× (8)** | **−0.4% (8)** | **−1.0% (7)** *(G87: −0.1%)* | **0.712× (7)** | 1.000× (8) |
| **GEOMEAN (ALL 16)** | | | | | **0.6503× (14)** | **0.6623× (14)** | **0.6712× (14)** | **0.906× (14)** | **0.6657× (16)** | **−1.2% (16)** | **−1.8% (14)** *(G87: −1.0%)* | **0.7179× (14)** | **0.9932× (16)** |

*\*`baseline-default` lacks `_sqlite3` / `_bz2` (all 16/16 run on `golden87` & `tj95-release`; **16/16 beat `golden87`**, **13/14 beat `baseline`**, and **11/16 run faster with `TRACE=on` than `TRACE=off`**).*

---

## 2. 29 Canonical Kernels (Quiet CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | **I13 / Base** | I12 / Base | I11 / Base | S6 / Base | **I13 / G87** | **I13 / I12 (raw)** | **I13 / I12 (base-norm)** | **I13 / S6 (base-norm)** | I13-off / Base | I13 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.4342× (2.30×)** | 0.4421× | 0.4524× | 0.525× | **0.4928×** | **−2.10%** | **−1.81%** | **0.828× (−17.3%)** | **0.6058×** | **0.717×** |
| **28 Kernels (excl. `unpack_sequence`)** | **0.5119× (1.95×)** | 0.5216× | 0.5342× | 0.623× | **0.5838×** | **−2.10%** | **−1.86%** | **0.822× (−17.8%)** | **0.5562×** | **0.920×** |
| **26 Kernels (excl. 3 `deepcopy*`)** | **0.4213× (2.37×)** | 0.4302× | 0.4339× | — | **0.4862×** | **−2.36%** | **−2.08%** | **0.845× (−15.5%)** | **0.6119×** | **0.689×** |

<details>
<summary>Per-kernel ratios vs baseline, golden87, Iter 12, and Iter 11 (all 29 kernels, sorted by I13/I12 base-norm)</summary>

| Kernel | **I13 / Base** | I12 / Base | I11 / Base | **I13 / I12 (bn)** | **I13 / I12 (raw)** | I13 / G87 | I13-off / Base | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `coroutines` | **0.591×** | 0.712× | 0.777× | **−17.1%** | **−16.8%** | **0.597×** | 0.592× | **0.998×** |
| `fannkuch` | **0.663×** | 0.720× | 0.677× | **−7.9%** | **−8.3%** | **0.716×** | 0.664× | **0.999×** |
| `xml_etree_parse` | **0.836×** | 0.902× | 0.834× | **−7.3%** | **−8.4%** | **0.928×** | 0.836× | 1.000× |
| `comprehensions` | **0.640×** | 0.676× | 0.682× | **−5.4%** | **−6.7%** | **0.596×** | **0.620×** | 1.031× |
| `float` | **0.231×** | 0.243× | 0.253× | **−4.8%** | **−4.3%** | **0.374×** | 0.362× | **0.638×** |
| `json_loads` | **0.808×** | 0.847× | 0.807× | **−4.6%** | **−3.9%** | **0.893×** | 0.810× | **0.998×** |
| `xml_etree_iterparse` | **0.753×** | 0.784× | 0.779× | **−3.9%** | **−4.1%** | **0.820×** | 0.772× | **0.975×** |
| `raytrace` | **0.331×** | 0.343× | 0.336× | **−3.5%** | **−3.3%** | **0.416×** | 0.331× | 1.000× |
| `chaos` | **0.420×** | 0.435× | 0.449× | **−3.3%** | **−1.2%** | **0.569×** | 0.422× | **0.996×** |
| `nqueens` | **0.695×** | 0.717× | 0.743× | **−3.1%** | **−2.9%** | **0.663×** | **0.693×** | 1.003× |
| `regex_compile` | **0.664×** | 0.684× | 0.691× | **−2.9%** | **−3.8%** | **0.697×** | 0.666× | **0.997×** |
| `deepcopy_memo` | **0.406×** | 0.415× | 0.559× | **−2.1%** | **−1.7%** | **0.397×** | 0.411× | **0.987×** |
| `richards` | **0.241×** | 0.245× | 0.240× | **−1.4%** | **−2.1%** | **0.418×** | 0.242× | **0.997×** |
| `generators` | **0.595×** | 0.602× | 0.632× | **−1.2%** | **−4.2%** | **0.718×** | **0.578×** | 1.029× |
| `json_dumps` | **0.843×** | 0.847× | 0.848× | **−0.5%** | **−0.2%** | **0.836×** | **0.790×** | 1.068× |
| `spectral_norm` | **0.055×** | 0.055× | 0.055× | **−0.4%** | **−0.8%** | **0.103×** | 0.192× | **0.284×** |
| `pickle` | **0.981×** | 0.985× | 0.983× | **−0.4%** | +0.0% | **0.957×** | 0.997× | **0.984×** |
| `unpack_sequence` | **0.004×** | 0.004× | 0.004× | **−0.3%** | **−0.3%** | **0.004×** | 6.625× | **0.001×** |
| `deltablue` | 0.498× | 0.496× | 0.503× | +0.4% | +1.7% | 0.517× | 0.722× | **0.689×** |
| `xml_etree_process` | 0.609× | 0.605× | 0.622× | +0.6% | +1.3% | 0.693× | **0.582×** | 1.047× |
| `go` | 0.604× | 0.600× | 0.630× | +0.6% | **−2.3%** | **0.687×** | 0.607× | **0.995×** |
| `deepcopy_reduce` | 0.664× | 0.656× | 0.694× | +1.2% | +1.1% | 0.680× | **0.647×** | 1.027× |
| `logging_silent` | 0.421× | 0.415× | 0.419× | +1.5% | +2.9% | 0.457× | **0.370×** | 1.139× |
| `unpickle` | 0.899× | 0.880× | 0.890× | +2.1% | +2.4% | 0.976× | 0.899× | **0.999×** |
| `xml_etree_generate` | 0.591× | 0.577× | 0.610× | +2.4% | +1.6% | 0.698× | **0.563×** | 1.049× |
| `deepcopy` | 0.664× | 0.647× | 0.708× | +2.6% | +3.1% | 0.632× | **0.644×** | 1.030× |
| `nbody` | 0.149× | 0.145× | 0.144× | +2.9% | +0.7% | 0.236× | 0.266× | **0.561×** |
| `logging_simple` | 0.725× | 0.704× | 0.713× | +3.0% | +3.0% | 0.719× | **0.718×** | 1.010× |
| `logging_format` | 0.742× | 0.719× | 0.730× | +3.1% | +1.0% | 0.738× | 0.747× | **0.992×** |

</details>

---

## 3. Post-Iter-13 Hardware Counters (`perf stat`, Quiet CPU 15), Compile Counts, THP & JIT Code Size

*(Non-multiplexed 2-pass `perf stat` + `-X method_dump=summary` counts + `smaps` THP. Default `_PyJIT_TIER1_WARMUP = 0` → `T1 = 0` on all 13 runs.)*

| App | **IPC (`I12 → I13`)** | **L1i MPKI (`I12 → I13`)** | L1d MPKI (`I12 → I13`) | iTLB MPKI (`I12 → I13`) | dTLB MPKI (`I12 → I13`) | BrMiss% (`I12 → I13`) | **Insns (`I12 → I13`)** | T2 (PEA `I12→I13` / Leaf) | **Live Hot / Cumul Hot (KB)** | THP Huge |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.624 → 1.622` | `4.09 → 4.44` | `23.24 → 23.48` | `0.152 → 0.166` | `0.283 → 0.320` | `1.73 → 1.73%` | `49.52 →` **`48.83G`** (**−1.4%**) | `544 (` **`13→21`** `/ 18)` | `3958 (+0.2%) / 4101` | **43008 KB** |
| `sqlglot_optimize` | `1.684 →` **`1.697`** | `3.89 →` **`3.51`** | `20.79 →` **`20.67`** | `0.077 → 0.085` | `0.235 →` **`0.209`** | `2.29 → 2.32%` | `3.21 →` **`3.13G`** (**−2.5%**) | `121 (` **`1→9`** `/ 1)` | `1189 (+0.4%) / 800` | **4096 KB** |
| `argparse_many_optionals` | `1.338 → 1.330` | `4.87 →` **`4.79`** | `27.14 → 27.53` | `0.258 → 0.285` | `0.377 → 0.389` | `3.68 → 3.68%` | `1.33 →` **`1.32G`** (**−1.2%**) | `71 (0→0 / 1)` | `730 (+0.4%) / 478` | **4096 KB** |
| `pprint_pformat` | `2.269 →` **`2.285`** | `4.83 →` **`4.17`** | `4.95 → 5.16` | `0.003 → 0.074` | `0.026 → 0.033` | `0.20 →` **`0.17%`** | `66.24 →` **`64.79G`** (**−2.2%**) | `18 (0→0 / 1)` | `376 (+0.3%) / 249` | **4096 KB** |
| `django_template` | `1.556 → 1.549` | `4.46 →` **`4.45`** | `25.44 →` **`25.30`** | `0.103 → 0.132` | `0.276 →` **`0.274`** | `2.41 → 2.42%` | `3.20 →` **`3.16G`** (**−1.5%**) | `65 (0→0 / 1)` | `813 (+0.1%) / 762` | **4096 KB** |
| `dulwich_log` | `1.203 →` **`1.222`** | `6.29 → 6.34` | `30.02 → 30.20` | `0.672 →` **`0.572`** | `0.382 →` **`0.380`** | `3.28 →` **`3.20%`** | `2.14 →` **`2.13G`** (**−0.4%**) | `62 (0→0 / 1)` | `528 (+0.4%) / 444` | **4096 KB** |
| `sqlalchemy_declarative` | `1.293 → 1.282` | `5.62 →` **`5.55`** | `26.48 → 26.89` | `0.246 → 0.287` | `0.562 → 0.582` | `3.76 → 3.82%` | `5.32 →` **`5.23G`** (**−1.8%**) | `199 (` **`2→5`** `/ 5)` | **`2236 (−0.4%) / 1725`** | **6144 KB** |
| `sympy_expand` | `1.589 →` **`1.597`** | `6.15 →` **`5.78`** | `22.94 →` **`22.80`** | `0.166 → 0.230` | `0.237 → 0.244` | `1.59 → 1.59%` | `17.38 →` **`17.25G`** (**−0.7%**) | `155 (` **`7→11`** `/ 5)` | `1387 (+2.0%) / 1303` | **4096 KB** |
| `tomli_loads` | `2.220 →` **`2.222`** | `4.36 → 4.50` | `13.32 →` **`11.54`** | `0.028 → 0.043` | `0.126 →` **`0.089`** | `0.48 →` **`0.45%`** | `35.17 →` **`34.49G`** (**−1.9%**) | `37 (` **`0→1`** `/ 1)` | `497 (+0.4%) / 395` | **4096 KB** |
| `mako` | `2.204 →` **`2.257`** | `1.11 → 1.14` | `11.52 → 11.57` | `0.050 →` **`0.043`** | `0.152 →` **`0.151`** | `1.37 → 1.38%` | `2.75 →` **`2.72G`** (**−0.8%**) | `36 (` **`0→1`** `/ 1)` | `639 (+0.2%) / 586` | **4096 KB** |
| *`networkx_k_core`* | `0.964 → 0.953` | `3.69 → 4.53` | `19.49 → 20.25` | `0.032 →` **`0.013`** | `2.207 → 2.219` | `0.84 → 0.86%` | `43.04 →` **`42.89G`** (**−0.4%**) | `72 (0→0 / 2)` | `784 (+0.4%) / 531` | **4096 KB** |
| *`hexiom` (`TRACE=on`)* | `1.757 →` **`1.770`** | `2.07 →` **`1.92`** | `15.51 → 15.92` | `0.067 →` **`0.063`** | `0.209 → 0.213` | `2.58 → 2.58%` | `1.20 →` **`1.13G`** (**−6.0%**) | `29 (0→0 / 2)` | `589 (+0.9%) / 405` | **4096 KB** |
| *`hexiom` (`TRACE=off`)* | `1.767 → 1.767` | `1.91 → 1.94` | `13.87 → 15.67` | `0.061 → 0.061` | `0.159 → 0.210` | `2.57 → 2.63%` | `1.16 →` **`1.12G`** (**−3.6%**) | `29 (0→0 / 2)` | **`585 (−0.5%) / 405`** | **4096 KB** |

**Key Hardware Takeaways:**
- **13-for-13 Retired Instruction Cut:** EVERY SINGLE ONE of the 13 `perf stat` runs retired fewer instructions (`hexiom −6.0%`, `hexiom_off −3.6%`, `sqlglot −2.5%`, `pprint −2.2%`, `tomli −1.9%`, `sqlalchemy −1.8%`, `django −1.5%`, `docutils −1.4%`, `argparse −1.2%`) while live hot code size stayed virtually flat (`+0.1%` to `+0.4%` across 11/13 runs) and `trace_code_bytes` shrank **−32% to −80%**!
- **Standout Microarchitectural Wins:** `pprint_pformat` (`IPC 2.269 → 2.285`, `L1i −14%`, `br 0.20% → 0.17%`), `tomli_loads` (`L1d 13.32 → 11.54` −13.3%, `dTLB 0.126 → 0.089` −29%), `sqlglot_optimize` (`IPC 1.684 → 1.697`, `L1i −10%`, `dTLB −11%`), `mako` (`IPC 2.204 → 2.257`), `dulwich_log` (`IPC 1.203 → 1.222`, `iTLB −15%`), `hexiom` (`IPC 1.757 → 1.770`, `L1i −7%`).

---

## 4. Inlining, `fast_entry` / `leaf_entry`, Direct `call rel32` & PEA Census (`-X method_dump=cfg/inline` + Live Byte Scan, 8 Apps + `tomli`/`mako`)

*(Calls deduplicated to the latest compiled unit per unique method; `FE` / `T2ret` / `LEAF` / `call r11` / direct `call rel32` measured by byte-exact scan of live `/proc/self/mem` across all mapped `py::jit:` units.)*

| Group / App | T2 Comp (`Uniq`) | Inlined Py Calls (`I12 → I13`) | Total Inl (`I12 → I13`) | `Prop` (`k=5`) | `GetI` (`k=6`) | `Poly` (arms) | **PEA (`I12→I13`)** | `FE` / `T2ret` | `leaf_entry` | `fast r11` | **`fast rel32` (`I12→I13`)** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `django_template` | `64 (57)` | `28.28% → 28.28%` | `101 → 101` | `2` | `15` | `1 (1)` | `0 → 0` | `45 / 2` | `1` | `8` | `33 →` **`34`** |
| `sqlalchemy_declarative` | `165 (146)` | `24.15% → 24.15%` | `156 → 156` | `8` | `20` | `5 (9)` | `2 →` **`5`** | `106 / 3` | `5` | `5` | `49 →` **`53`** |
| `dulwich_log` | `62 (58)` | `25.41% → 25.41%` | `63 → 63` | `6` | `10` | `0` | `0 → 0` | `56 / 8` | `1` | `4` | `47 →` **`51`** |
| `sqlglot_optimize` | `109 (82)` | `21.91% → 21.91%` | `78 → 78` | `18` | `5` | `1 (1)` | `1 →` **`8`** | `67 / 2` | `1` | `4` | `49 →` **`54`** |
| `docutils` | `544 (357)` | `22.88% → 22.80%` | `307 → 305` | `4` | `55` | `9 (10)` | `13 →` **`21`** | `336 / 21` | `16` *(sum: 18)* | `13` | `278 →` **`316`** |
| `sympy_expand` | `152 (120)` | `19.20% → 19.20%` | `112 → 112` | `35` | `10` | `6 (8)` | `6 →` **`10`** | `95 / 6` | `5` | `14` | `54 →` **`57`** |
| `pprint_pformat` | `17 (13)` | `22.37% → 22.37%` | `22 → 22` | `0` | `5` | `0` | `0 → 0` | `13 / 2` | `1` | `0` | `8 → 8` |
| `argparse_many_optionals` | `64 (60)` | `15.93% → 15.93%` | `35 → 35` | `1` | `5` | `0` | `0 → 0` | `53 / 3` | `1` | `2` | `48 →` **`52`** |
| **Stage 6 6-App Total** | `1096 (820)` | `23.33% → 23.30%` | `817 → 815` | `73` | `115` | `22 (29)` | **`22 → 44 (+100%)`** | `705 / 42` | `29` *(sum: 30)* | `48` | **`510 → 565 (+10.8%)`** |
| **All 8-App Total** | **`1177 (893)`** | `22.85% → 22.82%` | `874 → 872` | `74` | `125` | `22 (29)` | **`22 → 44 (+100%)`** | `771 / 47` | `31` *(sum: 32)* | `50` | **`566 → 625 (+10.4%)`** |
| *Extra: `tomli_loads`* | `37 (29)` | `36.31% → 36.31%` | `72 → 72` | `1` | `10` | `0` | `0 →` **`1`** | `31 / 9` | `1` | `0` | `41 →` **`52`** |
| *Extra: `mako`* | `26 (18)` | `41.99% → 41.99%` | `93 → 93` | `2` | `15` | `0` | `0 → 0` *(stat: 1)* | `16 / 1` | `1` | `0` | `7 →` **`8`** |

- **Key Census Findings:** Track 13A **DOUBLED real-world PEA sunk allocations (`22 → 44` across 8 apps, `22 → 45` in census / `23 → 48` in `perf_stat` across 10 apps!)**, while Track 13D's `fast_entry` restoration + `_PyMethodJit_SyncCallSites` lifted live-patched direct `call rel32` sites by **`+10.4%` (`566 → 625` across 8 apps; `1,388 → 1,510`, `+8.8%` across all 13 `perf record` runs!)** — including `docutils +38`, `tomli +11`, `hexiom +10` (`52 → 62` matching `hexiom_off`!), `sqlglot +5`, `sqlalchemy +4`, `dulwich +4`, `argparse +4`, `sympy +3`!

---

## 5. Post-Iter-13 `perf record -F 997 -e cycles:u` Cycle Buckets & Top 25 Non-Irreducible C Symbols

### 5.1 Per-App Cycle Profile (Iter 13, `TRACE=on`) & Evolution (`Stage 6 → Iter 13`)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | **`ir_tail_*` (`I12 → I13`)** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | **14.8%** | 0.4% | **15.2%** | 7.9% | 18.9% | **22.2%** | **10.9%** | **11.2%** | 14.4% | `7.48% → 9.15%` (+1.67) |
| `mako` | 0.7% | **23.6%** | **24.3%** | **0.4%** | **5.8%** | **45.2%** | **9.0%** | **7.2%** | 8.1% | `2.01% →` **`1.61%`** (−0.40) |
| `django_template` | 19.7% | **4.7%** | **24.4%** | **3.4%** | 18.5% | **18.3%** | 11.6% | **8.0%** | **15.9%** | `2.91% → 2.93%` (+0.02) |
| `dulwich_log` | 20.5% | 0.0% | 20.5% | **2.5%** | 12.8% | 26.2% | **12.3%** | 7.2% | 18.1% | `4.57% → 5.12%` (+0.55) |
| `tomli_loads` | 37.7% | 11.0% | 48.7% | 2.5% | **5.4%** | 23.3% | **9.4%** | 1.5% | 8.8% | `0.15% → 0.24%` (+0.09) |
| `sympy_expand` | **18.9%** | 0.7% | 19.6% | 11.2% | 18.1% | **23.5%** | **9.9%** | 4.9% | 13.3% | `2.63% →` **`2.47%`** (−0.16) |
| `docutils` | **21.5%** | 0.3% | **21.8%** | 7.9% | 11.7% | **29.2%** | **10.7%** | **4.5%** | **13.2%** | `3.96% →` **`3.91%`** (−0.05) |
| `sqlglot_optimize` | 20.9% | 0.1% | 21.0% | **4.7%** | 13.1% | 19.5% | **8.3%** | **15.8%** | 17.6% | `5.32% →` **`4.77%`** (−0.55) |
| `argparse_many_optionals` | **17.4%** | 0.4% | **17.8%** | 4.6% | 13.6% | 19.6% | **10.0%** | 14.7% | **19.9%** | `5.48% → 7.37%` (+1.89) |
| `pprint_pformat` | **45.6%** | 0.1% | **45.7%** | **2.2%** | **7.9%** | 24.1% | **9.6%** | 0.6% | 9.6% | `1.08% →` **`0.91%`** (−0.17) |
| **Iter 13 10-APP MEAN** | **21.76%** | **4.13%** | **25.89%** | **4.74%** | **12.59%** | **25.12%** | **10.17%** | **7.57%** | **13.89%** | **3.85%** |
| *Iter 12 10-APP MEAN* | *21.89%* | *3.65%* | *25.54%* | *4.70%* | *11.90%* | *24.71%* | *10.80%* | *7.97%* | *14.30%* | *3.56%* |
| *Iter 11 10-APP MEAN* | *20.76%* | *3.57%* | *24.33%* | *5.17%* | *12.16%* | *26.04%* | *11.30%* | *7.78%* | *13.22%* | *3.41%* |
| *Iter 10 10-APP MEAN* | *19.99%* | *4.30%* | *24.29%* | *4.96%* | *13.14%* | *25.42%* | *11.12%* | *7.91%* | *13.23%* | *4.48%* |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (I13 − I12, 10-app)** | −0.13 pp | **+0.48 pp** | **+0.35 pp** | +0.04 pp | +0.69 pp | +0.41 pp | **−0.62 pp** | **−0.40 pp** | **−0.42 pp** | +0.29 pp |
| **Iter 13 9-APP MEAN (excl. `argparse`)** | **22.24%** | **4.54%** | **26.78%** | **4.75%** | **12.47%** | **25.73%** | **10.19%** | **6.78%** | **13.22%** | **3.46%** |
| *Iter 12 9-APP MEAN (excl. `argparse`)* | *22.43%* | *4.03%* | *26.46%* | *4.75%* | *11.77%* | *25.49%* | *10.75%* | *7.40%* | *13.30%* | *3.35%* |
| **Delta (I13 − I12, 9-app)** | −0.18 pp | **+0.50 pp** | **+0.32 pp** | +0.00 pp | +0.70 pp | +0.24 pp | **−0.56 pp** | **−0.62 pp** | −0.08 pp | +0.11 pp |
| *Extra: `networkx_k_core`* | *19.6%* | *1.5%* | *21.1%* | *3.2%* | *2.8%* | *53.5%* | *5.8%* | *0.9%* | *13.5%* | *0.66% → 0.66%* |
| *Extra: `hexiom` (`TRACE=on`)* | ***25.4%*** | *0.0%* | ***25.4%*** | ***0.4%*** | *17.7%* | *16.5%* | *5.8%* | ***15.7%*** | *18.6%* | *3.54% → 5.31%* |
| *Extra: `hexiom` (`TRACE=off`)* | *19.4%* | *0.0%* | *19.4%* | *1.0%* | *14.9%* | *19.6%* | *4.4%* | *18.6%* | *22.2%* | *5.96% → 5.54%* |

- **Bucket Milestones:**
  - **`JIT Total` reached a NEW ALL-TIME HIGH `25.89%` (+0.35 pp; 9-app `26.78%`!)** — `tomli 48.7%`, `pprint 45.7%`, `django 24.4%`, `mako 24.3%` (+3.7 pp!), `docutils 21.8%`, `hexiom 25.4%` (+1.8 pp!).
  - **`Mem/GC` plunged −0.62 pp to a NEW ALL-TIME LOW `10.17%` (down −5.37 pp from Stage 6 `15.54%` — knocking on `<10%`!)** — `sqlglot 8.3%`, `mako 9.0%`, `tomli 9.4%`, `pprint 9.6%`, `sympy 9.9%`, `argparse 10.0%`!
  - **`Compile` dropped −0.40 pp (`7.97% → 7.57%`; 9-app −0.62 pp `7.40% → 6.78%`!)** — `hexiom −6.2 pp` (`21.9% → 15.7%`), `django −4.7 pp` (`12.7% → 8.0%`), `sqlalchemy −0.8 pp`, `sqlglot −0.6 pp`, `docutils −0.5 pp`!
  - **`Other` dropped −0.42 pp (`14.30% → 13.89%`)** and **`Attr` held steady below `5.0%` at `4.74%`**.
  - **Cont/Op Decomposition:** Irreducible C-kernel floor `9.44%` (down from `9.70%`), avoidable `Cont/Op` `15.68%` (`dict_hash_lookup 5.46%` −0.14 pp, `list_tuple_deque 3.11%` +0.54 pp driven by `mako` `deque_append 2.77% → 6.28%`, `vm_op_dispatch 2.60%`, `str_vm_ops 2.39%`, `type_isinstance 0.61%`, `set_hash_lookup 0.52%`).

### 5.2 Top 25 Non-Irreducible C Symbols (10-App Mean `% cycles:u`)

*(Excluding irreducible C kernels: `replace` `1.59%`, `unicode_replace` `1.07%`, `sre_ucs1_match` `0.87%`, `_PyUnicode_FromASCII` `0.27%`, `siphash13` `0.27%`, `_PyUnicode_JoinArray.part.0` `0.22%`, `list_sort_impl`, `_PyLong_ValueRepr`, `sre_search`, `inflate`.)*

| Rank | Symbol | Bucket | **Iter 13** | Iter 12 | Delta (I13−I12) | Apps ≥0.1% | Peak App & Notes |
| ---: | --- | --- | ---: | ---: | ---: | ---: | --- |
| 1 | **`mi_heap_malloc`** | `Mem/GC` | **0.88%** | 1.04% | **−0.17 pp** | 9 | `1.49%` `django` (**down −16%!** `55.1%` stalled on `[rdx]` load) |
| 2 | **`mi_free_ex`** | `Mem/GC` | **0.86%** | 0.88% | **−0.02 pp** | 10 | `2.09%` `mako` (`mako` down from `2.52%`; `33.4%` page flags) |
| 3 | **`tuple_dealloc`** | `Mem/GC` | **0.84%** | 0.73% | +0.11 pp | 9 | `1.38%` `sqlglot`, `1.35%` `sqlalchemy`, `1.14%` `pprint` |
| 4 | **`deduce_unreachable_vec.constprop.0`** | `Other` (GC) | **0.82%** | 0.70% | +0.12 pp | 9 | `2.86%` `docutils`; `9.67%` `networkx` |
| 5 | **`deque_join_ascii_fast`** | `Cont/Op` | **0.71%** | 0.63% | +0.08 pp | 1 | `7.09%` `mako` (near-irreducible join loop) |
| 6 | **`PyObject_Malloc`** | `Mem/GC` | **0.70%** | 0.67% | +0.04 pp | 8 | `2.66%` `mako` (`mako` down from `3.27%`; `52.5%` on `test rdx, rdx`) |
| 7 | **`deque_append`** | `Cont/Op` | **0.63%** | 0.28% | +0.35 pp | 1 | **`6.28%` `mako`** (**called from `JIT-T`! Track 13B only wired `JIT-M`!**) |
| 8 | **`_Py_Dealloc`** | `Mem/GC` | **0.56%** | 0.66% | **−0.10 pp** | 10 | `1.43%` `django` (**down −15%, #6 → #8 via Track 13A `JIT-T` close!**) |
| 9 | **`_PyEval_VectorValue`** | `Calls` | **0.51%** | 0.53% | **−0.02 pp** | 6 | `2.08%` `sympy` |
| 10 | **`_PyObject_GenericGetAttrValue`** | `Attr` | **0.50%** | 0.45% | +0.05 pp | 6 | `1.25%` `docutils` (**STILL 5-reg frame + `53.8%` 128 KiB L1 miss!**) |
| 11 | **`insertdict`** | `Cont/Op` | **0.50%** | 0.46% | +0.04 pp | 9 | `1.24%` `sympy`; `4.76%` `networkx` |
| 12 | **`_PyType_LookupValueAndVersion`** | `Attr` | **0.49%** | 0.51% | **−0.02 pp** | 8 | `1.00%` `django` (**zero-frame leaf verified!** `sympy 1.19% → 0.98%`) |
| 13 | **`_Py_dict_lookup`** | `Cont/Op` | **0.49%** | 0.48% | +0.01 pp | 9 | `1.14%` `sympy` |
| 14 | **`generic_getattr_value_slow`** | `Attr` | **0.46%** | 0.37% | +0.09 pp | 9 | `1.09%` `sympy` |
| 15 | **`_PyRegCfg_Compact`** | `Compile` | **0.43%** | 0.28% | +0.15 pp | 7 | `0.93%` `django` |
| 16 | **`_PyTraceAlloc_Allocate`** | `Compile` | **0.42%** | 0.36% | +0.07 pp | 7 | `1.42%` `argparse` |
| 17 | **`_PyCfg_LowerCode`** | `Compile` | **0.41%** | 0.28% | +0.12 pp | 7 | `1.10%` `argparse` |
| 18 | **`_PyIR_Assemble`** | `Compile` | **0.39%** | 0.26% | +0.13 pp | 7 | `0.83%` `sqlglot` |
| 19 | **`generic_getattr_value_nonfast_entry`** | `Attr` | **0.39%** | 0.38% | +0.01 pp | 7 | `0.89%` `sqlglot` |
| 20 | **`PyMem_Malloc`** | `Mem/GC` | **0.35%** | 0.37% | **−0.02 pp** | 9 | `0.77%` `argparse` |
| 21 | **`list_dealloc`** | `Mem/GC` | **0.35%** | 0.40% | **−0.05 pp** | 7 | `0.84%` `docutils` (**down −13%**) |
| 22 | **`_PyMethodOpt_DomBuild`** | `Compile` | **0.35%** | 0.52% | **−0.17 pp** | 8 | `0.87%` `argparse` (**SLASHED −33%, #9 → #22 via Track 13D!**) |
| 23 | **`_PyRop_CallNative`** | `Calls` | **0.34%** | 0.39% | **−0.05 pp** | 9 | `0.93%` `sqlalchemy` (**down −13%**) |
| 24 | **`_PyJitFacts_Add`** | `Other` (Comp) | **0.33%** | *(0.17%)* | +0.16 pp | 7 | **`1.14%` `sqlglot`** (**`69.4%` in `rep stosq` zero-fill on grow!**) |
| 25 | **`_PyObject_GenericSetAttrWithDictValue`** | `Attr` | **0.32%** | 0.17% | +0.15 pp | 6 | `1.61%` `argparse` |

*(Notable Iter 12 Top-25 symbols knocked OUT of Top 25 in Iter 13: **`_PyThreadState_PushFrameUnchecked`** `0.354% → 0.010%` −97%, **`unicode_dealloc`** `0.314% → 0.189%` −40%, **`_PyValue_GetAttr`** `0.322% → 0.254%` −21%, **`dictkeys_decref.part.0.constprop.0`** `0.331% → 0.282%` −15%, **`PyObject_GC_Del`** `0.325% → <0.25%`!)*

---

## 6. Top 5 Iteration 14 Levers Toward `0.50×` (`−23.1%` Remaining Wall-Time Cut)

1. **Compact L1 Type-Cache (`128 KiB → 64 KiB`, 16B/Way = 1 Cache Line/Set) + Zero-Frame Leaf `_PyObject_GenericGetAttrValue` (`Attr 4.74%` + Live `JIT-M` L1 Probes — Est. `−1.0% to −1.8%` 16-App):**
   - `hot_annotates.txt` proves `#10` `_PyObject_GenericGetAttrValue` (`0.50%`, `1.25%` `docutils`) STILL pushes 5 callee-saved registers + `sub rsp, 0x40` on every Way-0 hit AND stalls **`53.8%`** on `cmp eax, [r8]` probing the `128 KiB` (`shl reg, 0x7`) table; `#12` `_PyType_LookupValueAndVersion` (`0.49%`) stalls `22.5% + 38.9%` on the exact same `128 KiB` table; and live `JIT-M` (`pprint :: _safe_repr`, `16.1%` of app!) hits the same `shl rsi, 0x7` probe!
   - Packing each way from 32B → 16B (64B/set = 1 cache line, **64 KiB** total at identical `1024 × 4-way` capacity) + splitting `_PyObject_GenericGetAttrValue` into a zero-frame Way-0 leaf attacks `#10`, `#12`, `#14`, `#19`, and live `JIT-M` across `sympy`, `docutils`, `sqlalchemy`, `django`, `pprint`, and `sqlglot` simultaneously!
2. **Inline `tuple`/Small-`PyObject` Freelist Pop in `JIT-M`/`JIT-T` + PEA-3 Instance/List/Range Allocation Sinking (`Mem/GC 10.17%` + `deduce_unreachable_vec 0.82%` — Est. `−1.5% to −2.5%` 16-App):**
   - Top 4 non-irreducible C symbols remain `mi_heap_malloc` (`0.88%`, `55.1%` stalled on `[rdx]`), `mi_free_ex` (`0.86%`, `33.4%` page flags), `tuple_dealloc` (`0.84%`), and `deduce_unreachable_vec` (`0.82%`), plus `PyObject_Malloc` (`0.70%`, `52.5%` stalled on `page->free`) and `_Py_Dealloc` (`0.56%`).
   - Track 13A's PEA doubling (`22 → 44`) and small-generator freelist (`coroutines −17.1%`!) proved allocation elimination is the #1 high-ceiling lever. Extending PEA-3 to transient plain instances/lists/`range` iterators (`chaos` `_PyType_AllocNoTrack 2.18%`, `make_range_object 1.82%`, `range_iter 1.81%`, `sqlglot`/`sympy`/`docutils` tuples) + inline freelist pop for small tuples/instances in `JIT-M`/`JIT-T` + GC young-gen untrack directly hits `~4.7%` of all cycles!
3. **`JIT-T` Inline `collections.deque.append` + Tighter `TRACE=on` Parity for `sqlglot`/`networkx`/`django` (`deque_append 0.63%` #7 + `on/off` Stragglers — Est. `−0.7% to −1.2%` 16-App):**
   - Wiring Track 13B's 6-instruction inline `deque.append` fast path into **`JIT-T`** (`trace_x64_lower.c`) directly attacks `6.28%` of `mako` (`0.418× → ~0.39×`, recovering all-time best!), eliminating `#7` across 10 apps!
   - Auditing the last three `on/off > 1.02×` apps — `sqlglot_optimize` (`on/off 1.052×`, `off 41.26 ms` vs `on 43.41 ms`, `9` unlinked roots, `miss 30.9K`), `networkx_k_core` (`on/off 1.032×`, `off 1980 ms` vs `on 2044 ms`), and `django_template` (`on/off 1.026×`, `exits.interpret 2,548 → 5,473`) — locks in `TRACE=on <= TRACE=off` across virtually all 16 apps.
4. **Inline Fast `GenReturn` / `GenSend` + `Call.Exact`/`Call.BoundExact` Remaining `Calls` Wall (`Calls 12.59%`, `coroutines` 47.8% Generator C Helpers — Est. `−0.8% to −1.5%` 16-App, `−15%+` `coroutines`):**
   - Now that Track 13A wiped `Mem/GC` out of `coroutines` (`24.63% → 6.16%`), **47.8%** of `coroutines` is pure generator C-helper dispatch (`_PyMethodJit_GenReturn 12.12%` pushing 6 callee-saved regs, `_PyGen_NewCall 10.56%`, `_PyRop_NewGenerator 9.11%`, `_PyRop_Complete_Send_Complete 7.03%`, `_PyFrame_ClearGenerator 6.39%`), which also hits `sqlglot` (`_PyGen_NewCall 0.82%`), `django` (`_PyFrame_ClearGenerator 0.53%`), and `tomli` (`_PyMethodJit_GenReturn 0.71%`).
   - Combined with expanding `Call.Exact`/`Call.BoundExact` & `GetItem`/`Property` inlining (currently `22.8%` of Py calls; `_PyEval_VectorValue 0.51%` #9, `_PyRop_CallNative 0.34%` #23, `ir_tail_* 3.85%`), this directly attacks the second-largest addressable bucket (`Calls 12.59%`).
5. **Compile-Time Arena Diet (`_PyJitFacts_Add` `rep stosq` + `_PyRegCfg_Compact` + `_PyTraceAlloc_Allocate` + `_PyCfg_LowerCode` + `_PyIR_Assemble` = `1.98%` 10-App, `11%–16%` on `sqlglot`/`argparse`/`sqlalchemy`/`hexiom` — Est. `−0.5% to −1.0%` 16-App):**
   - `hot_annotates.txt` caught **`_PyJitFacts_Add`** (`0.33%` #24, `1.14%` `sqlglot`) spending **`69.35%`** inside `rep stosq` zero-filling dynamically grown fact tables! Pre-sizing or generation-stamping facts + trimming `_PyRegCfg_Compact` (`0.43%` #15), `_PyTraceAlloc_Allocate` (`0.42%` #16), `_PyCfg_LowerCode` (`0.41%` #17), and `_PyIR_Assemble` (`0.39%` #18) directly drops `Compile` (`7.57%`) on `argparse` (pushing it below `1.00×`!), `sqlglot`, `sqlalchemy`, `django`, and `hexiom`.
