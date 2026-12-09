# Iteration 9 (`dcf06dc5930`) Post-Landing Benchmark & Perf/Asm Evaluation

**Candidate Binary:** `tj95-release` @ `dcf06dc5930` (`pyjit-golden-20261209-iter9-leaf-dunder-pic-gc-runtime`; binary built from `099becdc468`, bit-for-bit identical in C/runtime — `dcf06dc5930` adds 4 lines to `Lib/test/test_gc_verify.py` only)  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), archived Iter 8 (`d60c27dac36` in `pyjit/results/iter8_16app_eval/`), Iter 7 (`8887ec8c485`), Iter 6 (`a1598f9c803`), Iter 5 (`8bec85b9eb5`), Iter 4 (`282245fc07b`), Iter 3 (`8181b7b66f6`), Iter 2 (`737b5c82e7d`), Iter 1 (`7ccbe7f3868`), and Stage 6 (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`).  
**Methodology:** Quiet CPU 15 inside `bench.slice` (`bench-run.sh` wrapping outer driver so all children inherit `bench.slice` without stripping `PYTHON_TRACE`/`PYTHONPATH`, gated on `<15%` host CPU via `/proc/stat`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact Stage 6 / Iter 1–8 schedules (`Core 8`: 3 rounds, `Other 8`: 2 rounds, `29 Kernels`: 2 rounds × 5 runs, per-benchmark `timeout=90`); non-multiplexed 2-pass `perf stat` across 10 canonical apps + `networkx_k_core` + `hexiom` (`TRACE=on`/`off`) + `-X method_dump=summary` Tier-2/PEA counts; `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) using the exact Stage 6 / Iter 1–8 calibrated symbol bucketizer; live JIT-M x86-64 disassembly (64B `_PyInterpreterFrame`); `-X method_dump=cfg/inline` + byte-exact `fast_entry`/`fast_entry_tuple2`/`leaf_entry` census; `perf annotate -M intel` on top 25 non-irreducible C hotspots + per-app focus hotspots + live JIT-M windows + targeted `coroutines`/`richards` kernel profiles.  
**Artifacts:** `apps_16.json`, `kernels_29.json`, `perf_stat.json`, `perf_buckets.json`, `cont_decomposition.json`, `jitm_patterns.json`, `inlining_census.json`, `hot_annotates.txt`, `annotated_asm.md`.

---

## Executive Headline

1. **SHATTERED THE `0.70×` BARRIER — Biggest Single-Iteration Win in Project History (`−6.34%` Base-Norm / `−5.88%` Raw Across 16 Real-World Apps to `0.6970×` = `1.43×` Faster Than CPython; 15/16 Apps Improved!) & New All-Time Best on 29 Kernels (`0.4628×` = `2.16×` Faster):**
   - **ALL 16 apps (`TRACE=on`):** **`0.6970×`** across the 14 baseline-comparable apps (**−6.34% base-norm / −5.88% raw vs Iter 8 `0.7442×`**, **−6.68% vs Iter 7 `0.7469×`**, **−23.05% cumulative vs Stage 6 `0.906×`**); **`0.7020×`** vs `golden87` across all 16 apps (**−6.81% G87-norm vs Iter 8 `0.7533×`**). **`TRACE=off`** ALSO broke `0.70×` at **`0.6978×`** (`on/off = 0.9990×`). **15/16 apps sped up vs Iter 8** (13/14 beat upstream CPython, 15/16 beat `golden87`!).
   - **Core 8 apps:** **`0.6322×`** vs baseline (**−7.84% base-norm / −7.21% raw vs Iter 8 `0.6859×`**, **`0.6782×`** vs `golden87` — **all-time best by nearly 8%!**). Every single Core 8 app won: **`mako` plunged −26.8% raw / −26.6% bn (`7.54 → 5.52 ms`, `0.407×` = `2.46×` faster than CPython!)**, **`django_template` −6.1% raw / −4.9% bn (`0.731× → 0.695×`, `ir_tail_* 4.21% → 2.24%`!)**, **`hexiom` −5.7% raw / −6.0% bn (`0.669× → 0.629×`; `TRACE=off` −6.0% to `3.76 ms`!)**, **`sympy_expand` −5.3% raw / −4.9% bn (`0.954× → 0.908×`, beating CPython by nearly 10%!)**, **`html5lib` −4.5% (`0.745× → 0.711×`)**, **`dulwich_log` −2.9% (`0.862× → 0.839×`)**, **`tomli_loads` −2.8% (`0.430× → 0.419×` = `2.39×` faster, `Calls 9.2% → 5.9%`!)**, **`sqlalchemy_declarative` −0.7% raw / −1.3% G87-norm (`115.7 → 114.8 ms`)**.
   - **Other 8 apps:** **`0.7685×`** vs baseline (**−4.82% base-norm / −4.53% raw vs Iter 8 `0.8074×`**, **`0.7265×`** vs `golden87` — **all-time best!**). Standouts: **`pprint_pformat` plunged −14.0% raw / −13.3% bn (`1516 → 1304 ms`, `0.637×`, insns −8.6%!)**, **`chameleon` plunged −11.5% raw / −11.4% bn (`9.90 → 8.76 ms`, `0.723×`!)**, **`docutils` −3.3% raw / −3.0% bn (`0.969× → 0.940×`)**, **`sqlglot_optimize` −3.2% raw / −3.0% bn (`0.757× → 0.734×`, `Attr 5.3% → 3.4%`!)**, **`networkx_k_core` −2.3% raw / −4.5% G87-norm (`2083 → 2036 ms`, `0.827×` vs G87)**, **`bpe_tokeniser` −1.4% (`0.883× → 0.869×`)**, **`argparse_many_optionals` −1.2% (`1.078× → 1.063×`, `0.923×` vs G87)**. Only `pyflate` drifted `+0.97%` bn (`0.535× → 0.540×`).
   - **29 Canonical Kernels (`TRACE=on`):** **`0.4628×`** (`2.16×` faster than CPython! **−1.24% base-norm / −1.09% raw vs Iter 8 `0.4686×`**, **−11.79% vs Stage 6 `0.525×`**); **28 Kernels (excl. `unpack_sequence`)**: **`0.5463×`** (`1.83×` faster, **−1.41% vs Iter 8**); **Method-JIT-Only `TRACE=off` (28 kernels)**: **`0.5895×`** (`1.70×` faster without tracing!). Standouts: **`float` −12.4% (`0.279× → 0.245×`)**, **`json_loads` −6.4% (`0.801×`)**, **`pickle` −5.7% (`1.045× → 0.985×`, beats CPython!)**, **`deepcopy` −4.9% (`0.723×`)**, **`spectral_norm` −4.7% (`0.053×`)**, **`xml_etree_process` −4.3%**, **`deltablue` −4.1% (`0.516×`)**, **`deepcopy_memo` −3.7% (`0.571×`)**, **`regex_compile` −3.1%**, **`logging_format` −2.9%**, **`richards` −2.8% bn / −4.2% raw (`0.270× → 0.263×`)**, **`chaos` −2.7% bn / −3.1% raw (`0.463× → 0.451×`)**, **`deepcopy_reduce` −2.7% (`0.699×`)**, **`raytrace` −1.9% (`0.347×`)** — tempered by **`coroutines` +15.2% (`0.752× → 0.867×`)**, **`fannkuch` +5.1%**, **`go` +4.5%**.
2. **Full Trajectory (`Stage 6 → Iteration 9`, Geomean vs Upstream CPython, Lower is Faster):**

| Suite | `S6` (`b4b7656`) | `I1` (`7ccbe7f`) | `I2` (`737b5c8`) | `I3` (`8181b7b`) | `I4` (`282245f`) | `I5` (`8bec85b`) | `I6` (`a1598f9`) | `I7` (`8887ec8`) | `I8` (`d60c27d`) | **`I9` (`dcf06dc`)** | Cumul. vs `S6` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Core 8 Apps (7 base)** | 0.818× | 0.785× | 0.764× | 0.743× | 0.714× | 0.689× | 0.686× | 0.676× | 0.686× | **0.632×** *(G87: 0.678×)* | **−22.7%** |
| **Other 8 Apps (7 base)** | 1.003× | 0.952× | 0.911× | 0.875× | 0.844× | 0.841× | 0.821× | 0.825× | 0.807× | **0.769×** *(G87: 0.727×)* | **−23.4%** |
| **ALL 16 Apps (14 base)** | 0.906× | 0.864× | 0.834× | 0.806× | 0.776× | 0.761× | 0.7505× | 0.7469× | 0.7442× | **0.6970×** *(all-time best!)* | **−23.1%** |
| **29 Canonical Kernels** | 0.525× | 0.511× | 0.516× | 0.495× | 0.480× | 0.480× | 0.474× | 0.483× | 0.4686× | **0.4628×** *(all-time best!)* | **−11.8%** |
| **28 Kernels (excl. `unpack`)** | 0.623× | 0.606× | 0.613× | 0.586× | 0.568× | 0.568× | 0.560× | 0.571× | 0.5541× | **0.5463×** *(all-time best!)* | **−12.3%** |

3. **Per-Track Iteration 9 Verification (Tracks 9A–9D Directly in Hardware, Census & `perf`):**
   - **Track 9A (Lean `fast_entry` + `leaf_entry` + Inline Planned Calls + Shared Cold Prologues, `a65153ff908`):**
     - *IPC & code-size recovery verified:* Completely reversed Iter 8's code-bloat IPC dip! Live `memory_in_use` dropped on **10/13 runs**, `.hot` bytes dropped on **11/13 runs** (up to **−5.0%** on `sympy`), and **IPC RECOVERED on 10/13 runs** (`mako 2.120→2.282`, `pprint 2.056→2.110`, `docutils 1.570→1.589`, `dulwich 1.188→1.204`, `argparse 1.319→1.334`, `networkx 0.930→0.943`, `hexiom` on/off, `sympy`, `django`). Inline planned calls slashed `tomli_loads` **`call_bind_general` `1.13% → 0.00%`** (`Calls 9.2% → 5.9%`, **`−2.8%` wall time!**) and cut 10-app `call_bind_simple`+`call_bind_simple_extra` **−67% (`0.49% → 0.16%`)**; `JIT-M` `call_dispatch_tstate` fell another **−0.48 pp (`6.22% → 5.74%`)** and `stack_spill_tpl` fell **−0.77 pp (`5.42% → 4.65%`)**.
     - *Gaps exposed:* **`leaf_entry` fired on only `16` unique units across 8 apps (`13` `leaf_call` `call r11` sites; `0` units in `django`, `sqlglot`, `tomli`, `mako`; `0` self-recursive `call rel32` sites)** because tiny eligible leaf callees are already inlined while non-inlined callees exceed strict leaf rules. AND sharing `shared_prologue` in `.cold` for cold external entries sent coroutine `yield` resumes into `.cold` (`4.98%` in `fibonacci.cold`), causing the **`coroutines` `+15.2%` regression**!
   - **Track 9B (Dunder/Property/GetItem Inlining + Depth-1 Leaf Loops + Expanded PEA-2, `25f621ff042`):**
     - *Property inlining & PEA-2 wins verified:* **`GetAttr.Property` (`kind=5`) fired `50` times across the 8 apps (`22` `sympy`, `18` `sqlglot`, `4` `sqlalchemy`, `3` `docutils`, `2` `dulwich`, `1` `argparse`) + `3` in `tomli`/`mako`!** Combined with **PEA-2 jumping +37.5% (`16 → 22` sites; `sympy 0 → 6`, `7` in `perf_stat`)**, `sympy_expand` dropped **−5.3% raw (`0.908×`)** and `sqlglot_optimize` dropped **−3.2% (`Attr 5.3% → 3.4%`)**; in 29 kernels, `float` plunged **−12.4%**, `deepcopy*` dropped another **−4.9%/−3.7%/−2.7%**, `deltablue` **−4.1%**, and `raytrace` **−1.9% (`0.347×`)**.
     - *Gaps exposed:* **`Binary.PyMethod`/`Add.PyMethod` (`kind=4`) and `GetItem.Getitem` (`kind=6`) fired `0` times across all 8+2 real-world apps** — even though **`123` `GetItem.Getitem` sites** remained un-inlined! And **PEA-2 still fires `0` times in 6 of 10 apps** (`django`/`dulwich`/`pprint`/`argparse`/`tomli`/`mako`).
   - **Track 9C (2-Way Inline Attr PIC + Container Guards + `mj_dom_build` & `_PyTraceAlloc_Allocate` Diet, `c21fca72041`):**
     - *Compile-time & PIC recovery verified:* **`mj_dom_build` dropped −34% (`0.47% → 0.31%`, knocked out of Top 25!)**, **`_PyTraceAlloc_Allocate` dropped −28% (`0.43% → 0.31%`, knocked out of Top 25!)**, `_PyMethodJit_EmitMethod` **−36% (`0.28% → 0.18%`)**, `_PyIR_Assemble` **−13% (`0.39% → 0.34%`)**! **`richards` recovered −4.2% raw / −2.8% bn (`0.270× → 0.263×`)** and **`chaos` recovered −3.1% raw / −2.7% bn (`0.463× → 0.451×`)** (both partially recovered, still `+9.2%` / `+3.4%` vs Iter 7 due to polymorphic `SetAttr`/`PushPolyExact` and `fast_mode=0` resume overhead).
   - **Track 9D (C/Runtime & GC Hotspot Optimizations, `2d9e6aeb3c5`):**
     - *Historic real-world sweep — every headline win held and exceeded projections!*
       - **`_PyValue_Str`:** **`0.40% → 0.04%` (−90%**, `mako 2.87% → 0.00%`, knocked clean out of Top 25!)
       - **`_PyUnicode_FormatValue`:** **`0.42% → 0.03%` (−93%**, `pprint 2.45% → 0.00%`, knocked clean out of Top 25!)
       - **`dequeiter_next_value`:** **`0.36% → 0.00%` (−100%!**) + **`unicode_join_values_ascii_fast` `0.52% → 0.16%` (−69%)** — fused into **`deque_join_ascii_fast` (`8.23%` `mako`)**, propelling **`mako` −26.8% (`0.407×`)**!
       - **`object_issubclass`:** **`0.15% → 0.00%` (−100%!**), `builtin_issubclass` `1.67% → 1.39%` `pprint` — propelling **`pprint_pformat` −14.0% (`0.637×`)** and **`chameleon` −11.5% (`0.723×`)**!
       - **`ir_tail_start_frame`:** **`0.36% → 0.11%` (−69%**, `sympy 1.45% → 0.34%`, knocked out of Top 25!) via direct C→JIT `eval_vector_jit_direct` (`0.16%`), while `_PyEval_VectorValue` itself stayed `0.53% → 0.55%` (still calling `_PyCode_GetExec` + pushing frame).
       - **`type_getattro_slow`:** **`0.18% → 0.03%` (−83%**, `sympy 0.92% → 0.17%`!).
       - **`networkx_k_core`:** `deduce_unreachable_vec` dropped **`9.90% → 9.22%`**, `insertdict` dropped **`6.53% → 4.82%` (−26%)**, and `dictiter_next_key_value` dropped **`5.51% → 4.96%` (−10%, stack canary 100% eliminated!)**, cutting `networkx` **−2.3% raw / −4.5% G87-norm (`0.827×`)** (10-app `deduce_unreachable_vec` rose `0.72% → 0.83%` in % share because the other buckets shrank faster in absolute time!).
4. **Exact Distance to `0.50×` (`2.00×` Speed):** From **`0.6970×`** to **`0.500×`** now requires only a **`−28.3%`** wall-time cut (down from `−32.8%` in Iter 8 and `−44.8%` in Stage 6!). With the irreducible C-kernel floor at **`8.79%`** (`9.78%` incl. `deque_join_ascii_fast` + `unicode_join_values_ascii_fast`), **`~90.2%–91.2%`** remains addressable — eliminating **`~31.0%`** of remaining addressable overhead reaches `0.50×`.

---

## 1. Full 16-App Real-World Wall-Time Suite (Quiet CPU 15, Interleaved Rounds)

*(Core 8: median of 3 interleaved rounds; Other 8: median of 2 interleaved rounds — exact Stage 6 / Iter 1–8 methodology.)*

| App | Base (ms) | Gold87 (ms) | I9-off (ms) | I9-on (ms) | **I9 / Base** | I8 / Base | I7 / Base | S6 / Base | **I9 / G87** | **I9 / I8 (raw)** | **I9 / I8 (base-norm)** | **I9 / S6 (base-norm)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 113.33 | 114.47 | 114.81 | N/A | N/A | N/A | N/A | **1.013×** | **−0.7%** | N/A *(G87: −1.3%)* | N/A | 1.003× |
| `dulwich_log` | 67.36 | 67.69 | 57.38 | 56.50 | **0.839×** | 0.862× | 0.860× | 1.015× | **0.835×** | **−2.9%** | **−2.7%** | **0.827×** | **0.985×** |
| `django_template` | 46.02 | 49.86 | 32.07 | 32.00 | **0.695×** | 0.731× | 0.703× | 0.930× | **0.642×** | **−6.1%** | **−4.9%** | **0.748×** | **0.998×** |
| `mako` | 13.56 | 12.31 | 6.32 | **5.52** | **0.407×** | 0.554× | 0.533× | 0.637× | **0.449×** | **−26.8%** | **−26.6%** | **0.639×** | **0.873×** |
| `html5lib` | 67.28 | 64.80 | 46.42 | 47.84 | **0.711×** | 0.745× | 0.734× | 0.867× | **0.738×** | **−4.5%** | **−4.5%** | **0.821×** | 1.031× |
| `tomli_loads` | 2254.50 | 2040.48 | **931.08** | 943.79 | **0.419×** | 0.430× | 0.430× | 0.605× | **0.463×** | **−2.8%** | **−2.7%** | **0.692×** | 1.014× |
| `sympy_expand` | 454.33 | 503.05 | 418.03 | **412.32** | **0.908×** | 0.954× | 0.939× | 1.058× | **0.820×** | **−5.3%** | **−4.9%** | **0.857×** | **0.986×** |
| `hexiom` | 6.27 | 6.00 | **3.76** | 3.94 | **0.629×** | 0.669× | 0.676× | 0.734× | **0.657×** | **−5.7%** | **−6.0%** | **0.857×** | 1.050×† |
| **GEOMEAN (Core 8)** | | | | | **0.632× (7)** | 0.686× (7) | 0.676× (7) | 0.818× (7) | **0.678× (8)** | **−7.2% (8)** | **−7.8% (7)** | **0.773× (7)** | **0.991× (8)** |
| `chameleon` | 12.13 | 14.10 | **8.51** | 8.76 | **0.723×** | 0.816× | 0.827× | 1.077× | **0.622×** | **−11.5%** | **−11.4%** | **0.671×** | 1.030× |
| `docutils` | 2412.00 | 2746.20 | **2235.67** | 2267.51 | **0.940×** | 0.969× | 0.984× | 1.129× | **0.826×** | **−3.3%** | **−3.0%** | **0.832×** | 1.014× |
| `sqlglot_optimize` | 64.48 | 68.48 | **46.42** | 47.31 | **0.734×** | 0.757× | 0.790× | 0.942× | **0.691×** | **−3.2%** | **−3.0%** | **0.779×** | 1.019× |
| `pyflate` | 395.92 | 327.16 | 216.90 | 213.87 | **0.540×** | 0.535× | 0.552× | 0.802× | **0.654×** | +1.8% | +1.0% | **0.674×** | **0.986×** |
| `pprint_pformat` | 2047.23 | 2325.34 | 1304.99 | **1303.71** | **0.637×** | 0.735× | 0.734× | 0.925× | **0.561×** | **−14.0%** | **−13.3%** | **0.688×** | **0.999×** |
| `argparse_many_optionals` | 0.68 | 0.79 | **0.71** | 0.73 | **1.063×** | 1.078× | 1.164× | 1.155× | **0.923×** | **−1.2%** | **−1.4%** | **0.920×** | 1.025× |
| `bpe_tokeniser` | 4852.40 | 5381.80 | 4271.38 | **4215.81** | **0.869×** | 0.883× | 0.860× | 1.042× | **0.783×** | **−1.4%** | **−1.6%** | **0.834×** | **0.987×** |
| `networkx_k_core` | N/A* | 2462.17 | 2041.09 | **2035.50** | N/A | N/A | N/A | N/A | **0.827×** | **−2.3%** | N/A *(G87: −4.5%)* | N/A | **0.997×** |
| **GEOMEAN (Other 8)** | | | | | **0.769× (7)** | 0.807× (7) | 0.825× (7) | 1.003× (7) | **0.727× (8)** | **−4.5% (8)** | **−4.8% (7)** | **0.766× (7)** | 1.007× (8) |
| **GEOMEAN (ALL 16)** | | | | | **0.6970× (14)** | **0.7442× (14)** | **0.7469× (14)** | **0.906× (14)** | **0.7020× (16)** | **−5.9% (16)** | **−6.3% (14)** | **0.7695× (14)** | **0.9990× (16)** |

*\*`baseline-default` lacks `_sqlite3` / `_bz2` (all 16/16 run on `golden87` & `tj95-release`; **15/16 beat `golden87`** and **13/14 beat `baseline`**). †`hexiom` improved **−5.7% `TRACE=on`** (`4.18 → 3.94 ms`) and **−6.0% `TRACE=off`** (`4.00 → 3.76 ms`), while `trace_policy.c` linked-exit accounting remains unchanged (`1.02M` linked side exits, `on/off = 1.050×`).*

---

## 2. 29 Canonical Kernels (Quiet CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | **I9 / Base** | I8 / Base | I7 / Base | S6 / Base | **I9 / G87** | **I9 / I8 (base-norm)** | **I9 / I7 (base-norm)** | **I9 / S6 (base-norm)** | I9-off / Base | I9 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.4628× (2.16×)** | 0.4686× | 0.4826× | 0.525× | **0.5270×** | **−1.2%** | **−4.1%** | **0.882× (−11.8%)** | **0.6404×** | 0.723× |
| **28 Kernels (excl. `unpack_sequence`)** | **0.5463× (1.83×)** | 0.5541× | 0.5710× | 0.623× | **0.6252×** | **−1.4%** | **−4.3%** | **0.878× (−12.3%)** | **0.5895×** | 0.927× |
| **26 Kernels (excl. 3 `deepcopy*`)** | **0.4442× (2.25×)** | 0.4484× | 0.4502× | — | **0.5136×** | **−1.0%** | **−1.3%** | **0.891× (−10.9%)** | **0.6394×** | 0.695× |

<details>
<summary>Per-kernel ratios vs baseline, golden87, Iter 8, and Iter 7 (all 29 kernels, sorted by I9/I8 base-norm)</summary>

| Kernel | **I9 / Base** | I8 / Base | I7 / Base | **I9 / I8 (bn)** | **I9 / I8 (raw)** | **I9 / I7 (bn)** | I9 / G87 | I9-off / Base | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `float` | **0.245×** | 0.279× | 0.274× | **−12.4%** | **−11.4%** | **−10.6%** | 0.400× | 0.358× | 0.684× |
| `json_loads` | **0.801×** | 0.856× | 0.833× | **−6.4%** | **−6.4%** | **−3.9%** | 0.878× | 0.798× | 1.004× |
| `pickle` | **0.985×** | 1.045× | 1.005× | **−5.7%** | **−5.2%** | **−2.0%** | 0.969× | 0.976× | 1.009× |
| `deepcopy` | **0.723×** | 0.759× | 0.919× | **−4.9%** | **−5.4%** | **−21.4%** | 0.709× | 0.713× | 1.013× |
| `spectral_norm` | **0.053×** | 0.055× | 0.056× | **−4.7%** | −0.6% | **−5.4%** | 0.106× | 0.182× | 0.290× |
| `xml_etree_process` | **0.628×** | 0.656× | 0.669× | **−4.3%** | **−2.5%** | **−6.2%** | 0.728× | 0.601× | 1.045× |
| `deltablue` | **0.516×** | 0.538× | 0.531× | **−4.1%** | **−4.2%** | **−2.8%** | 0.530× | 0.743× | 0.694× |
| `deepcopy_memo` | **0.571×** | 0.593× | 0.928× | **−3.7%** | **−3.5%** | **−38.4%** | 0.567× | 0.570× | 1.002× |
| `regex_compile` | **0.729×** | 0.752× | 0.743× | **−3.1%** | **−3.2%** | **−1.8%** | 0.756× | 0.709× | 1.028× |
| `logging_format` | **0.741×** | 0.763× | 0.807× | **−2.9%** | **−2.2%** | **−8.2%** | 0.756× | 0.735× | 1.008× |
| `richards` | **0.263×** | 0.270× | 0.241× | **−2.8%** | **−4.2%** | +9.2%† | 0.434× | 0.261× | 1.007× |
| `chaos` | **0.451×** | 0.463× | 0.436× | **−2.7%** | **−3.1%** | +3.4%† | 0.597× | 0.443× | 1.017× |
| `deepcopy_reduce` | **0.699×** | 0.718× | 0.801× | **−2.7%** | **−2.1%** | **−12.7%** | 0.712× | 0.672× | 1.039× |
| `logging_silent` | **0.417×** | 0.428× | 0.439× | **−2.4%** | **−1.1%** | **−5.0%** | 0.458× | 0.378× | 1.106× |
| `logging_simple` | **0.710×** | 0.727× | 0.740× | **−2.3%** | +0.3% | **−4.0%** | 0.714× | 0.710× | 1.001× |
| `xml_etree_generate` | **0.617×** | 0.632× | 0.642× | **−2.3%** | −0.9% | **−3.8%** | 0.731× | 0.582× | 1.060× |
| `raytrace` | **0.347×** | 0.353× | 0.347× | **−1.9%** | **−2.0%** | −0.2% | 0.435× | 0.352× | 0.984× |
| `unpickle` | **0.889×** | 0.902× | 0.889× | **−1.4%** | +0.6% | −0.1% | 0.959× | 0.893× | 0.996× |
| `nqueens` | **0.777×** | 0.781× | 0.817× | −0.5% | +0.3% | **−4.9%** | 0.745× | 0.779× | 0.998× |
| `comprehensions` | 0.748× | 0.747× | 0.737× | +0.2% | −0.0% | +1.5% | 0.699× | 0.669× | 1.119× |
| `generators` | 0.615× | 0.610× | 0.648× | +0.9% | +0.1% | **−5.0%** | 0.751× | 0.606× | 1.015× |
| `xml_etree_iterparse` | 0.774× | 0.762× | 0.786× | +1.5% | +1.8% | **−1.6%** | 0.841× | 0.781× | 0.990× |
| `json_dumps` | 0.895× | 0.881× | 0.904× | +1.6% | +0.2% | −0.9% | 0.885× | 0.835× | 1.073× |
| `xml_etree_parse` | 0.847× | 0.832× | 0.870× | +1.8% | +1.5% | **−2.7%** | 0.958× | 0.833× | 1.016× |
| `unpack_sequence` | 0.004× | 0.004× | 0.004× | +3.5% | +1.8% | +2.9% | 0.004× | 6.515× | 0.001× |
| `nbody` | 0.147× | 0.142× | 0.143× | +4.2% | +0.4% | +3.3% | 0.232× | 0.275× | 0.535× |
| `go` | 0.688× | 0.658× | 0.678× | +4.5% | +3.7% | +1.5% | 0.782× | 0.672× | 1.023× |
| `fannkuch` | 0.700× | 0.666× | 0.688× | +5.1% | +3.9% | +1.8% | 0.756× | 0.726× | 0.964× |
| `coroutines` | 0.867× | 0.752× | 0.761× | **+15.2%**‡ | +14.7% | +13.9% | 0.863× | 0.885× | 0.979× |

*†`richards` (−4.2% raw) and `chaos` (−3.1% raw) partially recovered via Track 9C 2-way inline Attr PIC (`Task.runTask.cold` dropped to `1.63%`), with remaining gap vs Iter 7 in `_PyObject_GenericSetAttrWithDictValue` (`3.26%`) + `_PyRop_PushPolyExact` (`2.33%`) + `_PyEval_JitDispatch` (`2.09%`). ‡`coroutines` regressed `+15.2%` because Track 9A's `_PyMethodTarget_EmitExternalEntries` routed non-hot external `yield` resume stubs through `shared_prologue` in `.cold` (`4.98%` of total cycles in `fibonacci.cold`!).*

</details>

---

## 3. Post-Iter-9 Hardware Counters (`perf stat`, Quiet CPU 15), Compile Counts, THP & JIT Code Size

*(Non-multiplexed 2-pass `perf stat` + `-X method_dump=summary` counts + `smaps` THP. Default `_PyJIT_TIER1_WARMUP = 0` → `T1 = 0` on all 13 runs.)*

| App | **IPC (`I8 → I9`)** | L1i MPKI (`I8 → I9`) | L1d MPKI (`I8 → I9`) | iTLB MPKI (`I8 → I9`) | dTLB MPKI (`I8 → I9`) | BrMiss% (`I8 → I9`) | **Insns (`I8 → I9`)** | T2 (PEA) | **Live Mem / Cumul Hot (KB, vs I8)** | THP Huge |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.570 →` **`1.589`** | `5.14 →` **`4.69`** | `23.38 →` **`23.19`** | `0.142 → 0.181` | `0.292 →` **`0.285`** | `1.69 → 1.71%` | `52.74 →` **`51.73G`** (**−1.9%**) | `567 (14)` | `4390 (+1.1%) / 4118 (+0.2%)` | **45056 KB** |
| `sqlglot_optimize` | `1.680 → 1.673` | `4.05 → 4.21` | `20.40 → 20.71` | `0.081 →` **`0.063`** | `0.210 → 0.227` | `2.20 → 2.23%` | `3.24 → 3.25G` (+0.1%) | `121 (1)` | `1623 (+2.5%) / 1148 (−0.1%)` | **4096 KB** |
| `argparse_many_optionals` | `1.319 →` **`1.334`** | `4.95 → 4.96` | `26.71 → 26.85` | `0.241 → 0.373` | `0.358 →` **`0.335`** | `3.71 →` **`3.68%`** | `1.31 → 1.31G` (+0.2%) | `69 (0)` | **`1082 (−0.9%) / 693 (−1.3%)`** | **4096 KB** |
| `pprint_pformat` | `2.056 →` **`2.110`** | `6.55 →` **`6.33`** | `5.76 → 6.68` | `0.007 → 0.071` | `0.088 →` **`0.078`** | `0.26 → 0.29%` | `83.60 →` **`76.41G`** (**−8.6%**) | `18 (0)` | **`384 (−2.4%) / 353 (−1.1%)`** | **4096 KB** |
| `django_template` | `1.546 →` **`1.552`** | `4.68 →` **`4.51`** | `26.92 →` **`26.14`** | `0.114 →` **`0.096`** | `0.242 → 0.349` | `2.34 → 2.35%` | `3.27 →` **`3.19G`** (**−2.5%**) | `65 (0)` | **`929 (−2.1%) / 784 (−1.3%)`** | **4096 KB** |
| `dulwich_log` | `1.188 →` **`1.204`** | `6.38 → 6.82` | `30.84 →` **`30.67`** | `0.650 →` **`0.494`** | `0.411 →` **`0.393`** | `3.25 →` **`3.17%`** | `2.16 →` **`2.14G`** (**−1.1%**) | `63 (0)` | **`788 (−1.7%) / 507 (−1.7%)`** | **4096 KB** |
| `sqlalchemy_declarative` | `1.274 → 1.272` | `5.98 →` **`5.93`** | `26.11 → 26.42` | `0.241 →` **`0.215`** | `0.594 →` **`0.571`** | `3.75 → 3.76%` | `5.27 →` **`5.22G`** (**−1.1%**) | `200 (2)` | **`3279 (−1.2%) / 2188 (−2.0%)`** | **6144 KB** |
| `sympy_expand` | `1.590 →` **`1.598`** | `6.54 →` **`6.14`** | `21.63 → 21.88` | `0.101 → 0.117` | `0.250 →` **`0.237`** | `1.50 →` **`1.47%`** | `18.41 →` **`17.90G`** (**−2.8%**) | `156` (**`7`**) | **`1863 (−1.6%) / 1301 (−5.0%)`** | **4096 KB** |
| `tomli_loads` | `2.243 → 2.222` | `4.94 →` **`4.81`** | `13.47 →` **`11.50`** | `0.028 →` **`0.006`** | `0.088 →` **`0.083`** | `0.37 → 0.47%` | `29.15 →` **`28.47G`** (**−2.3%**) | `37 (0)` | **`702 (−1.5%) / 478 (−1.1%)`** | **4096 KB** |
| `mako` | `2.120 →` **`2.282`** | `1.15 →` **`1.11`** | `11.58 →` **`11.24`** | `0.042 → 0.058` | `0.150 →` **`0.149`** | `1.33 → 1.37%` | `2.68 → 2.72G` (+1.4%) | `36 (0)` | `737 (+0.9%) / 613 (+0.6%)` | **4096 KB** |
| *`networkx_k_core`* | `0.930 →` **`0.943`** | `3.96 → 4.28` | `20.75 →` **`19.17`** | `0.016 → 0.034` | `2.259 →` **`2.169`** | `0.85 →` **`0.82%`** | `43.52 → 43.79G` (+0.6%) | `72 (0)` | **`964 (−1.8%) / 752 (−1.5%)`** | **4096 KB** |
| *`hexiom` (`TRACE=on`)* | `1.735 →` **`1.748`** | `2.21 →` **`2.19`** | `16.24 →` **`15.92`** | `0.067 →` **`0.062`** | `0.181 → 0.214` | `2.62 → 2.68%` | `1.16 →` **`1.16G`** (−0.1%) | `26 (0)` | **`611 (−1.0%) / 535 (−0.7%)`** | **4096 KB** |
| *`hexiom` (`TRACE=off`)* | `1.881 →` **`1.893`** | `1.92 → 1.98` | `15.45 →` **`15.36`** | `0.057 →` **`0.056`** | `0.198 → 0.263` | `2.19 → 2.27%` | `1.32 →` **`1.31G`** (**−1.3%**) | `26 (0)` | **`561 (−1.0%) / 535 (−0.7%)`** | **4096 KB** |

**Key Hardware Takeaways:**
- **Complete Reversal of Iter 8's IPC/Code-Size Tax:** Track 9A's lean `fast_entry` + shared cold prologues cut **live `memory_in_use` on 10/13 runs** and **cumulative `.hot` bytes on 11/13 runs** (up to `−5.0%` on `sympy`), lifting **IPC on 10/13 runs** (`mako +7.6%`, `pprint +2.6%`, `networkx +1.4%`, `dulwich +1.3%`, `docutils +1.2%`, `argparse +1.1%`), cutting **L1i MPKI on 8/13**, **L1d MPKI on 8/13** (`tomli −14.6%`, `networkx −7.6%`), and **retired instructions on 9/13** (`pprint −8.6%`, `sympy −2.8%`, `django −2.5%`, `tomli −2.3%`, `docutils −1.9%`).

---

## 4. Inlining, `fast_entry` / `leaf_entry`, Track 9B Dunder/Property & PEA Census (`-X method_dump=cfg/inline` + Live Byte Scan, 8 Apps + `tomli`/`mako`)

*(Calls deduplicated to the latest compiled unit per unique method; `FE` / `T2ret` / `LEAF` / `call r11` measured by byte-exact scan of live `/proc/self/mem` for every compiled `py::jit:` unit. `Inlined Py Calls` counts kinds `0..3 + poly` to stay apples-to-apples with Iter 8; `Prop Inl` counts Track 9B `kind=5`.)*

| Group / App | T2 Comp (`Uniq`) | Inlined Py Calls (`I8 → I9`) | **`Prop` (`k=5`)** | `Bin`/`GetI` (`k=4,6`) | **PEA Sunk (`I8→I9`)** | `fast_entry` | `T2ret` | **`leaf_entry`** | **`leaf` Calls** | `fast` `call r11` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `django_template` | `64 (57)` | `26.80% → 26.80%` | `0` | `0 / 0` | `0 → 0` | `45` | `2` | **`0`** | `1` | `65` |
| `sqlalchemy_declarative` | `167 (147)` | `22.99% → 22.99%` | **`4`** | `0 / 0` | `2 → 2` | `107` | `3` | **`2`** | `1` | `126` |
| `dulwich_log` | `63 (59)` | `25.27% → 25.27%` | **`2`** | `0 / 0` | `0 → 0` | `57` | `8` | **`1`** | `1` | `71` |
| `sqlglot_optimize` | `109 (82)` | `19.01% →` **`21.60%`** | **`18`** | `0 / 0` | `1 → 1` | `67` | `2` | **`0`** | `1` | `84` |
| `docutils` | `552 (364)` | `21.34% → 21.26%` | **`3`** | `0 / 0` | `13 → 13` | `345` | `21` | **`8`** | `6` | `430` |
| `sympy_expand` | `152 (121)` | `16.07% →` **`18.26%`** | **`22`** | `0 / 0` | `0 →` **`6`** | `96` | `7` | **`3`** | `1` | `108` |
| `pprint_pformat` | `17 (13)` | `22.37% → 22.37%` | `0` | `0 / 0` | `0 → 0` | `13` | `2` | **`1`** | `1` | `19` |
| `argparse_many_optionals` | `63 (60)` | `13.53% → 13.56%` | **`1`** | `0 / 0` | `0 → 0` | `53` | `3` | **`1`** | `1` | `76` |
| **Stage 6 6-App Total** | `1107 (830)` | `21.66% →` **`22.13%`** | **`49`** | `0 / 0` | `16 →` **`22`** | `717` | `43` | **`14`** | `11` | `884` |
| **All 8-App Total** | **`1187 (903)`** | `21.20% →` **`21.61%`** | **`50`** | **`0 / 0`** | `16 →` **`22`** (+38%) | **`783`** | **`48`** | **`16`** | **`13`** | **`979`** |
| *Extra: `tomli_loads`* | `35 (29)` | `34.76% → 34.76%` | **`1`** | `0 / 0` | `0 → 0` | `31` | `9` | `0` | `1` | `60` |
| *Extra: `mako`* | `26 (18)` | `41.01% → 40.68%` | **`2`** | `0 / 0` | `0 → 0` | `16` | `1` | `0` | `1` | `52` |

- **Key Census Findings:**
  1. **`GetAttr.Property` Inlining Was a Major Hit (`50` Sites Across 8 Apps + `3` Extra):** `sympy_expand` (`22` properties + `Call.Exact/Bound` lift `16.07% → 18.26%` + PEA `0 → 6`) and `sqlglot_optimize` (`18` properties + call-inlining lift `19.01% → 21.60%`) reaped huge wins (`−5.3%` and `−3.2%` wall time, `sqlglot` `Attr 5.3% → 3.4%`).
  2. **`Binary.PyMethod` / `Add.PyMethod` (`kind=4`) and `GetItem.Getitem` (`kind=6`) Fired `0` Times on All 8+2 Real Apps** — despite **`123` `GetItem.Getitem` sites** remaining un-inlined across the 8 apps (`88` remaining `GetAttr.Property`, `1` `Add.PyMethod`, `1` `Binary.PyMethod`). Investigating why `GetItem.Getitem` gates rejected all `123` real-app sites is an immediate Iter 10 win.
  3. **`leaf_entry` Barely Fired (`16` Units / `13` Callsites Across 8 Apps, `0` Self-Calls):** Eligible methods were `docutils` (`Container.process`, `HTMLTranslator.depart_Text/depart_field/visit_field`, `Node.__bool__`, `SimpleListChecker.pass_node`, `State.runtime_init`, `_nop`), `sympy` (`Basic.__sympy__`, `Parameter.kind`, `Zero.__bool__`), `sqlalchemy` (`BaseRow._get_by_int_impl`, `Connection.connection`), `dulwich` (`Repo.controldir`), `pprint` (`_safe_key.__lt__`), and `argparse` (`_identity`). Most tiny leaf functions are already inlined by `method_inline_call.c`, while non-inlined hot callees exceed `plan_leaf_entry`'s strict criteria.
  4. **PEA-2 Rose `16 → 22` (+37.5%, `sympy` `0 → 6`)**, but still fires `0` times in 6 of 10 apps — leaving `tuple_dealloc` (`#1`), `mi_heap_malloc` (`#2`), and `mi_free_ex` (`#3`) atop the profile.

---

## 5. Post-Iter-9 `perf record -F 997 -e cycles:u` Cycle Buckets & Top 25 Non-Irreducible C Symbols

### 5.1 Per-App Cycle Profile (Iter 9, `TRACE=on`) & Evolution (`Stage 6 → Iter 9`)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | **`ir_tail_*` (`I8 → I9`)** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | 13.2% | 1.0% | 14.2% | **7.8%** | **16.7%** | 22.7% | 12.7% | 12.1% | 13.9% | `6.70% → 7.00%` (+0.30) |
| `mako` | 0.3% | **21.9%** | **22.3%** | **0.4%** | 7.1% | **45.4%** | 9.1% | 6.9% | **8.9%** | `1.68% →` **`1.54%`** (−0.14) |
| `django_template` | **23.0%** | 1.0% | **24.0%** | 5.4% | **15.1%** | **18.2%** | 14.5% | **8.8%** | **14.3%** | `4.21% →` **`2.24%`** (**−1.97**) |
| `dulwich_log` | **21.2%** | 0.2% | **21.4%** | **1.6%** | **11.3%** | 28.2% | 13.3% | **7.3%** | **17.2%** | `4.25% →` **`4.16%`** (−0.09) |
| `tomli_loads` | 34.9% | **9.6%** | **44.4%** | 1.8% | **5.9%** | 23.7% | **12.1%** | 2.1% | 9.5% | `0.33% → 0.47%` (+0.14) |
| `sympy_expand` | 16.8% | **2.1%** | **18.9%** | **11.1%** | 16.2% | 24.8% | 12.3% | 5.4% | 12.4% | `3.40% →` **`2.20%`** (**−1.20**) |
| `docutils` | 18.4% | **1.3%** | **19.7%** | **8.7%** | 13.9% | **28.9%** | 12.6% | **5.0%** | 12.1% | `6.09% →` **`6.06%`** (−0.03) |
| `sqlglot_optimize` | 18.7% | 1.4% | 20.1% | **3.4%** | **12.9%** | **17.5%** | 14.7% | **12.8%** | 18.6% | `5.67% →` **`5.44%`** (−0.23) |
| `argparse_many_optionals` | **16.9%** | 0.8% | **17.7%** | 5.6% | **14.5%** | **17.3%** | **9.7%** | 14.1% | 20.9% | `8.76% →` **`7.08%`** (**−1.68**) |
| `pprint_pformat` | **32.3%** | 0.0% | **32.4%** | 5.2% | 19.5% | **23.8%** | 11.4% | 0.8% | 7.4% | `8.70% → 9.29%` (+0.59) |
| **Iter 9 10-APP MEAN** | **19.58%** | **3.92%** | **23.50%** | **5.09%** | **13.31%** | **25.04%** | **12.24%** | **7.53%** | **13.51%** | **4.55%** |
| *Iter 8 10-APP MEAN* | *18.77%* | *3.26%* | *22.04%* | *5.38%* | *14.22%* | *25.91%* | *11.53%* | *7.62%* | *13.31%* | *4.98%* |
| *Iter 7 10-APP MEAN* | *20.56%* | *0.67%* | *21.23%* | *5.47%* | *13.52%* | *26.22%* | *12.04%* | *7.97%* | *13.76%* | *5.08%* |
| *Iter 6 10-APP MEAN* | *17.57%* | *1.53%* | *19.10%* | *5.46%* | *13.69%* | *25.75%* | *13.00%* | *9.86%* | *13.28%* | *5.31%* |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (I9 − I8, 10-app)** | **+0.81 pp** | **+0.66 pp** | **+1.47 pp** | **−0.30 pp** | **−0.91 pp** | **−0.87 pp** | +0.71 pp | **−0.09 pp** | +0.20 pp | **−0.43 pp** |
| **Iter 9 9-APP MEAN (excl. `argparse`)** | **19.88%** | **4.27%** | **24.15%** | **5.03%** | **13.18%** | **25.90%** | **12.52%** | **6.80%** | **12.70%** | **4.27%** |
| *Iter 8 9-APP MEAN (excl. `argparse`)* | *19.24%* | *3.57%* | *22.82%* | *5.48%* | *13.71%* | *26.65%* | *11.67%* | *7.09%* | *12.60%* | *4.56%* |
| **Delta (I9 − I8, 9-app)** | **+0.64 pp** | **+0.70 pp** | **+1.33 pp** | **−0.45 pp** | **−0.53 pp** | **−0.75 pp** | +0.85 pp | **−0.29 pp** | +0.10 pp | **−0.29 pp** |
| *Extra: `networkx_k_core`* | *16.7%* | *2.9%* | *19.6%* | *3.4%* | *2.7%* | *54.2%* | *6.8%* | *1.0%* | *13.0%* | *0.96% → 0.77%* |
| *Extra: `hexiom` (`TRACE=on`)* | *13.1%* | *0.9%* | *14.0%* | *1.3%* | *19.6%* | *17.4%* | *3.7%* | *21.1%* | *23.0%* | *7.46% → 8.15%* |
| *Extra: `hexiom` (`TRACE=off`)* | *28.7%* | *0.0%* | *28.7%* | *1.3%* | *15.0%* | *16.6%* | *6.8%* | *16.1%* | *15.5%* | *7.24% → 5.88%* |

- **`Cont/Op` Decomposition (10-App Mean):** Irreducible C-kernel floor = **`8.79%`** (`8.77%` in I8; **`9.78%`** incl. `deque_join_ascii_fast` `0.82%` + `unicode_join_values_ascii_fast` `0.16%`). **Avoidable `Cont/Op` plunged −0.89 pp (`17.14% → 16.24%` — new all-time low!):** `str_vm_ops` **`2.93% → 2.33%` (−0.61 pp!)**, `list_tuple_deque` **`3.24% → 3.00%` (−0.24 pp!)**, `type_isinstance` **`0.96% → 0.73%` (−0.23 pp!)**, `vm_op_dispatch` **`2.84% → 2.75%`**, `set_hash_lookup` **`0.90% → 0.86%`**, `int_float_ops` **`0.16% → 0.13%`**, while `dict_hash_lookup` (`5.30% → 5.59%`, +0.29 pp relative share as other categories shrank) is now by far the #1 avoidable container subcategory!
- **`JIT Tot` Hit an All-Time High (`23.50%` 10-App, `24.15%` 9-App; `+1.47 pp` vs Iter 8!)**, while **`Calls` dropped −0.91 pp (`14.22% → 13.31%`)**, **`Cont/Op` dropped −0.87 pp (`25.91% → 25.04%`)**, **`Attr` dropped −0.30 pp (`5.38% → 5.09%`)**, and **`ir_tail_*` dropped −0.43 pp (`4.98% → 4.55%`)**! Because those buckets fell faster in wall time, untouched `Mem/GC` rose `+0.71 pp` in relative share (`11.53% → 12.24%`), making alloc/dealloc/GC the clearest #1 C-runtime target for Iteration 10.

### 5.2 Top 25 Non-Irreducible C Symbols (10-App Mean `% cycles:u`)

*(Excluding irreducible C kernels: `replace` `1.45%`, `unicode_replace` `0.98%`, `sre_ucs1_match` `0.77%`, `_PyUnicode_FromASCII` `0.39%`, `_PyLong_ValueRepr` `0.26%`, `siphash13` `0.20%`, `inflate` `0.19%`, `sre_search` `0.18%`, `_PyUnicode_JoinArray` `0.15%`.)*

| Rank | Symbol | Bucket | **Iter 9** | Iter 8 | Delta (I9−I8) | Apps ≥0.1% | Peak App & Notes |
| ---: | --- | --- | ---: | ---: | ---: | ---: | --- |
| 1 | **`tuple_dealloc`** | `Mem/GC` | **1.22%** | 0.95% | +0.27 pp | 9 | `2.03%` `pprint`, `1.92%` `sympy`, `1.66%` `tomli` (`9.5%–19.8%` `endbr64` + `11.1%` TLS cap!) |
| 2 | **`mi_heap_malloc`** | `Mem/GC` | **1.09%** | 1.14% | **−0.05 pp** | 10 | `2.64%` `sqlglot` (**`63.9%` on `add [rax+0x20], 1`** stalled on `[rdx]`!) |
| 3 | **`mi_free_ex`** | `Mem/GC` | **0.97%** | 1.09% | **−0.11 pp** | 10 | `1.30%` `tomli` (`29.7%` page flags + `24.2%` page math + `16.5%` segment sub) |
| 4 | **`deduce_unreachable_vec.constprop.0`** | `Other` (GC) | **0.83%** | 0.72% | +0.11 pp | 9 | `2.66%` `docutils`; **`networkx` fell `9.90% → 9.22%`** via Track 9D! |
| 5 | **`deque_join_ascii_fast`** | `Cont/Op` | **0.82%** | new | +0.82 pp | 1 | **`8.23%` `mako`** (Track 9D fused join — replaced `10.45%` of `mako` helpers, cutting `mako` −26.8%!) |
| 6 | **`_PyObject_MiMalloc`** | `Mem/GC` | **0.62%** | 0.66% | **−0.04 pp** | 9 | `2.46%` `mako` (`41.7%` on `add [rax+0x20], 1` + `33.3%` `test rdx, rdx`) |
| 7 | **`_PyEval_VectorValue`** | `Calls` | **0.55%** | 0.53% | +0.02 pp | 7 | `1.87%` `sympy` (`15.9%` argc cmp + `_PyCode_GetExec` + frame push) |
| 8 | **`generic_getattr_value`** | `Attr` | **0.49%** | 0.36% | +0.14 pp | 6 | `1.94%` `django`, `1.44%` `sympy` (**`48.3%–52.2%` L1 type-cache way-0 miss!**) |
| 9 | **`_Py_type_getattro_impl`** | `Attr` | **0.48%** | 0.36% | +0.12 pp | 6 | `2.29%` `pprint`, `1.27%` `sympy` (`22.1%` L1 way-0 miss; absorbed `type_getattro_slow`!) |
| 10 | **`list_dealloc`** | `Mem/GC` | **0.47%** | 0.51% | **−0.04 pp** | 9 | `1.05%` `docutils` (`6.4%` `endbr64` + `4.7%` elem decref) |
| 11 | **`_Py_Dealloc`** | `Mem/GC` | **0.47%** | 0.40% | +0.07 pp | 10 | `0.85%` `django` (`25.6%` `endbr64` + **`33.3%` global tracemalloc ptr** + `24.8%` `jmp py_dealloc_gc`) |
| 12 | **`py_dealloc_gc`** | `Mem/GC` | **0.46%** | 0.31% | +0.14 pp | 10 | `0.80%` `django` (**`72.9%` on TLS trashcan depth check `cmp eax, 0xf`!**) |
| 13 | **`_PyType_LookupValueAndVersion`** | `Attr` | **0.43%** | 0.43% | +0.00 pp | 9 | `1.30%` `sympy` (`26.5%` L1 way-0 miss + `37.2%` output store) |
| 14 | **`ir_tail_Call_Exact`** | `Calls` | **0.43%** | 0.46% | **−0.03 pp** | 7 | **`2.45%` `pprint_pformat`** (interpreter fallback on unlowered `Call.Exact`) |
| 15 | **`insertdict`** | `Cont/Op` | **0.42%** | 0.35% | +0.07 pp | 8 | `1.05%` `sympy` (down from `1.42%`); **`networkx` fell `6.53% → 4.82%` (−26%!)** |
| 16 | **`_Py_dict_lookup`** | `Cont/Op` | **0.41%** | 0.51% | **−0.10 pp** | 8 | `1.20%` `sympy` (`21.1%` key cmp + `17.7%` dict keys load) |
| 17 | **`_PyObject_GenericGetAttrValue`** | `Attr` | **0.40%** | 0.50% | **−0.10 pp** | 8 | `1.16%` `docutils` (**`54.8%` L1 type-cache way-0 miss!**) |
| 18 | **`_PyRop_RetireFixed`** | `Calls` | **0.40%** | 0.42% | **−0.02 pp** | 5 | **`2.03%` `pprint_pformat`** (SIMD null-scan over all frame slots) |
| 19 | **`_PyRop_CallNative`** | `Calls` | **0.40%** | 0.34% | +0.06 pp | 8 | `1.14%` `sqlalchemy` (`12.2%` arg unpack + `PyCFunction`/`PyMethodDescr` dispatch) |
| 20 | **`deque_append`** | `Cont/Op` | **0.39%** | 0.47% | **−0.08 pp** | 1 | **`3.85%` `mako`** (down from `4.65%`; `26.8%` maxlen cmp + `21.9%` INCREF!) |
| 21 | **`dict_dealloc`** | `Mem/GC` | **0.37%** | 0.30% | +0.07 pp | 8 | `1.15%` `django` (**`31.4%` calling out-of-line `PyObject_GC_UnTrack`** + `18.5%` TLS cap!) |
| 22 | **`ir_tail_Return_Empty`** | `Calls` | **0.36%** | 0.34% | +0.02 pp | 6 | `1.73%` `argparse` (interpreter return path) |
| 23 | **`_PyRegCfg_Compact`** | `Compile` | **0.36%** | 0.31% | +0.06 pp | 7 | `1.00%` `dulwich` (**#1 compiler symbol! `4.8 KB` stack frame + canary + `PyMem_Malloc`!**) |
| 24 | **`unicode_dealloc`** | `Mem/GC` | **0.36%** | 0.26% | +0.10 pp | 8 | `1.62%` `mako` (**STILL carries stack canary `fs:0x28`!** + `38.3%` freelist cap!) |
| 25 | **`generic_getattr_value_slow`** | `Attr` | **0.34%** | 0.33% | +0.01 pp | 8 | `0.88%` `sympy` (`23.1%` descriptor `tp_descr_get` check) |

*Notable Iteration 9 Eliminations (KNOCKED CLEAN OUT OF THE TOP 25!): **`_PyUnicode_FormatValue` `0.42% → 0.03%` (−93%!)**, **`_PyValue_Str` `0.40% → 0.04%` (−90%!)**, **`dequeiter_next_value` `0.36% → 0.00%` (−100%!)**, **`object_issubclass` `0.15% → 0.00%` (−100%!)**, **`type_getattro_slow` `0.18% → 0.03%` (−83%!, `sympy 0.92%→0.17%`)**, **`ir_tail_start_frame` `0.36% → 0.11%` (−69%!, `sympy 1.45%→0.34%`)**, **`unicode_join_values_ascii_fast` `0.52% → 0.16%` (−69%!)**, **`call_bind_simple`+`extra` `0.49% → 0.16%` (−67%!)**, **`_PyMethodJit_EmitMethod` `0.28% → 0.18%` (−36%)**, **`mj_dom_build` `0.47% → 0.31%` (−34%!)**, **`_PyTraceAlloc_Allocate` `0.43% → 0.31%` (−28%!)**, **`call_bind_general` `0.42% → 0.32%` (−24%!, `tomli 1.13%→0.00%`!)**, **`generic_getattr_value_nonfast_entry` `0.36% → 0.30%` (−17%)**, **`_PyIR_Assemble` `0.39% → 0.34%` (−13%)**.*

---

## 6. Top 5 Evidence-Backed Iteration 10 Levers (Path from `0.697×` → `0.50×`)

See [`annotated_asm.md`](annotated_asm.md) for full x86-64 disassembly of every hotspot below.

| Rank | Iteration 10 Lever | Assembly / Profile Evidence | Target Share | Est. 16-App / 29-K Impact |
| ---: | --- | --- | ---: | ---: |
| **1** | **Direct Typed Dealloc + Inline `r12` Freelist Push + Kill `dict_dealloc`/`unicode_dealloc` Tax + Boundary PEA** | **6 of Top 12 & 8 of Top 25** non-irreducible C symbols are alloc/dealloc/GC: `tuple_dealloc` (`1.22%`, #1), `mi_heap_malloc` (`1.09%`, #2, `63.9%` stalled on `[rdx]`), `mi_free_ex` (`0.97%`, #3), `deduce_unreachable_vec` (`0.83%`, #4), `_PyObject_MiMalloc` (`0.62%`, #6), `list_dealloc` (`0.47%`, #10), `_Py_Dealloc` (`0.47%`, #11, `25.6%` `endbr64` + `33.3%` tracemalloc check), `py_dealloc_gc` (`0.46%`, #12, **`72.9%` on TLS trashcan depth check!**), `dict_dealloc` (`0.37%`, #21, **`31.4%` calling out-of-line `PyObject_GC_UnTrack`!**), `unicode_dealloc` (`0.36%`, #24, **still carries stack canary `fs:0x28`!**). Direct typed dealloc / inline `r12` freelist push in JIT cold-close stubs + inlining GC untrack in `dict_dealloc` + splitting cold interned path out of `unicode_dealloc` + expanding PEA-2 past `22` sites (0 in 6/10 apps!) attacks the #1 remaining C-runtime wall directly. | **`~13.07%`** (`Mem/GC` + GC traversal) | **−4.0% to −6.0%** |
| **2** | **Close Remaining `Calls`/`ir_tail_*` Gaps + Relax `leaf_entry`/Direct `call rel32` + Cure `coroutines` `.cold` Regression** | `Calls` (`13.31%`, `ir_tail_*` `4.55%`) is led by: (a) **`pprint` `ir_tail_*` `9.29%`** (`ir_tail_Call_Exact` `2.45%`, `ir_tail_ForIter_Generic` `1.79%`, `ir_tail_LocalRead_Bound_TL` `1.05%`) + `_PyRop_RetireFixed` (`2.03%`) + `_PyEval_call_take_loop` (`1.33%`) + `_PyCFunction_NewValue` (`1.30%`); (b) **`_PyEval_VectorValue` (`0.55%`, #7; `1.87%` `sympy`) + `eval_vector_jit_direct` (`0.16%`)**; (c) **`call_bind_dict_destinations` (`1.25%` `sympy`, stack canary + linear scan!) + `call_bind_tuple` (`1.17%` `django`)**; (d) **`mako::_PyRop_frame_Materialize` (`2.34%`)**; (e) **`leaf_entry` fired on only `16` units / `13` sites** and `fast_entry` still pays `19.6%` post-`call r11` bail/drain checks (`sqlglot::_norm_args`); (f) **keeping generator/coroutine `yield` resume entries in `.hot`** immediately cures `coroutines` `+15.2%` (`4.98%` in `fibonacci.cold`!). | **`~13.31%`** (`Calls` + `coroutines`) | **−3.5% to −5.5% 16-app; −2% 29-kernel** |
| **3** | **Avoidable `Cont/Op` (`16.24%`): Inline `dict` Probe-0/Iter, `deque.append`, `Set.Contains` Bitmap, `issubclass`, & Unlock `GetItem.Getitem` Inlining** | `dict_hash_lookup` (`5.59%` 10-app; **`32.5%` of `networkx_k_core`**!) leads all avoidable `Cont/Op`: `insertdict` (`0.42%`, #15), `_Py_dict_lookup` (`0.41%`, #16), `dict_lookup_unicode_miss` (`0.34%`, #26; `5.06%` `networkx` `83.7%` hash-load stall), `_PyDict_TryGetFastBorrow` (`13.52%` `networkx`), `dictiter_next_key_value` (`4.96%` `networkx`, **`76.5%` on ONE `ob_refcnt` load!**). Plus: inline 6-insn **`deque.append`** (`3.85%` `mako`) + hoist loop-invariant const in `deque_join_ascii_fast` (`8.23%` `mako`); inline 6-insn ASCII bitmap **`_PySet_Contains`** (`2.16%` `#1` non-JIT on `tomli_loads`, `51.1%` `shr` + `10.0%` `ret`!); inline exact-type **`issubclass`** (`1.39%` `pprint`); and unlock the **`123` un-inlined `GetItem.Getitem` sites** (`0` fired in Iter 9!). | **`~11.5%`** (top avoidable `Cont/Op`) | **−3.0% to −5.0%** |
| **4** | **4-Way Compact 64B-Cacheline L1 Type Cache + Class-Attr PIC + Polymorphic `SetAttr` (`Attr` `5.09%` + `richards` Recovery)** | Four Top-25 `Attr` symbols all stall on the **exact same 2-way L1 type-cache tag miss**: `generic_getattr_value` (`0.49%`, #8, **`48.3%–52.2%` way-0 miss!**), `_Py_type_getattro_impl` (`0.48%`, #9, **`22.1%` miss; `2.29%` `pprint`!**), `_PyType_LookupValueAndVersion` (`0.43%`, #13, **`26.5%` miss!**), `_PyObject_GenericGetAttrValue` (`0.40%`, #17, **`54.8%` miss!**). Packing 4×16B ways into a single 64B cacheline (doubling associativity with zero extra cachelines fetched) + inline `GetAttr.TypeAttr` PIC (`pprint`!) + lowering `SetAttr.PolyShape` (`richards` `_PyObject_GenericSetAttrWithDictValue` `3.26%` + `_PyValue_SetAttr` `1.16%`) attacks `Attr` AND finishes recovering `richards`! | **`~5.09%`** (`Attr` + `richards`) | **−1.5% to −2.5%** |
| **5** | **Slim `_PyRegCfg_Compact` (`Compile` `7.53%`) + Fix `hexiom` Linked-Exit Accounting (`trace_policy.c`)** | With `mj_dom_build` (−34%) & `_PyTraceAlloc_Allocate` (−28%) knocked out of the Top 25, **`_PyRegCfg_Compact` (`0.36%`, #23; `1.00%` `dulwich`) is now #1 in `Compile`**, allocating a **`4.8 KB` stack frame + stack canary + `PyMem_Free`/`PyMem_Malloc`** on every function! Reusable per-interp scratch buffers eliminate that tax across `argparse` (`14.1%`), `sqlglot` (`12.8%`), `sqlalchemy` (`12.1%`), and `django` (`8.8%`). Meanwhile `trace_policy.c` STILL excludes **`1,021,567` linked side exits** from `window_exits` on `hexiom` (`on/off = 1.050×`) — counting `exits_total` recovers **`~5%` on `hexiom`** (`0.629× → ~0.598×`) and trims trace-exit drag on `chameleon` (`1.030×`) & `html5lib` (`1.031×`). | **`~7.53%`** (`Compile` + trace thrash) | **−1.0% to −2.0%** |

**Combined Iteration 10 Projection:** **`0.697× → ~0.59–0.62×`** (with Core 8 dropping below **`~0.56×`**, Other 8 below **`~0.68×`**, and 29 Kernels dropping to **`~0.44×`**!).
