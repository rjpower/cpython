# Iteration 11 (`5cb9af433b8`) Post-Landing Benchmark & Perf/Asm Evaluation

**Candidate Binary:** `tj95-release` @ `5cb9af433b8` (`pyjit-golden-20261209-iter11-4wayl1-borrowedfunc-tracepol-freelists`)  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), archived Iter 10 (`abfbc695afd` in `pyjit/results/iter10_16app_eval/`), Iter 9 (`dcf06dc5930`), Iter 8 (`d60c27dac36`), Iter 7 (`8887ec8c485`), Iter 6 (`a1598f9c803`), Iter 5 (`8bec85b9eb5`), Iter 4 (`282245fc07b`), Iter 3 (`8181b7b66f6`), Iter 2 (`737b5c82e7d`), Iter 1 (`7ccbe7f3868`), and Stage 6 (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`).  
**Methodology:** Quiet CPU 15 inside `bench.slice` (`bench-run.sh` wrapping outer driver so all children inherit `bench.slice` without stripping `PYTHON_TRACE`/`PYTHONPATH`, gated on `<15%` host CPU via `/proc/stat`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact Stage 6 / Iter 1–10 schedules (`Core 8`: 3 rounds, `Other 8`: 2 rounds, `29 Kernels`: 2 rounds × 5 runs, per-benchmark `timeout=90`); non-multiplexed 2-pass `perf stat` across 10 canonical apps + `networkx_k_core` + `hexiom` (`TRACE=on`/`off`) + `-X method_dump=summary` Tier-2/PEA/leaf counts; `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) using the exact Stage 6 / Iter 1–10 calibrated symbol bucketizer; live JIT-M x86-64 disassembly (64B `_PyInterpreterFrame`, cross-unit `call rel32` classified as `call_dispatch_tstate`); `-X method_dump=cfg/inline` + byte-exact `fast_entry`/`fast_entry_tuple2`/`leaf_entry`/`call r11`/`call rel32` census; `perf annotate -M intel` on top 25 non-irreducible C hotspots + per-app focus hotspots + live JIT-M windows + targeted `coroutines`, `richards`, `deltablue`, & `chaos` `TRACE=on` kernel profiles.  
**Artifacts:** `apps_16.json`, `kernels_29.json`, `perf_stat.json`, `perf_buckets.json`, `cont_decomposition.json`, `jitm_patterns.json`, `inlining_census.json`, `hot_annotates.txt`, `annotated_asm.md`.

---

## Executive Headline

1. **HUGE NEW ALL-TIME BEST ON THE 16-APP REAL-WORLD SUITE — Cut Another −2.22% Base-Norm / −2.90% Raw to `0.6712×` (`1.49×` Faster Than CPython; `0.6850×` vs `golden87` −2.54%!), 16/16 Beat `golden87`, AND `TRACE=on` Beats `TRACE=off` Again (`0.9991×`)!**
   - **ALL 16 apps (`TRACE=on`):** **`0.6712×`** across the 14 baseline-comparable apps (**−2.22% base-norm / −2.90% raw vs Iter 10 `0.6865×`**, **−3.70% vs Iter 9 `0.6970×`**, **−25.90% cumulative vs Stage 6 `0.906×`!**); **`0.6850×`** vs `golden87` across all 16 apps (**−2.54% G87-norm**, **16/16 beat `golden87`**, **13/16 improved raw & G87-norm**, **11/14 improved base-norm**!). **`TRACE=on` (`0.6712×`) reclaimed the lead over `TRACE=off` (`0.6734×`, `on/off = 0.9991×` vs Iter 10 `1.0022×`)** as Track 11C eliminated `97.7%` of `hexiom` linked side exits and `78.4%` of `docutils` exits-to-copy!
   - **Core 8 apps:** **`0.6141×`** vs baseline (**−1.18% base-norm / −2.52% raw vs Iter 10 `0.6215×`**, **−24.9% vs Stage 6**; **`0.6644×`** vs `golden87`, **−2.38% G87-norm**; `TRACE=off` `0.6234×`, **`on/off = 0.9888×`!**). Headline wins: **`mako` broke `0.40×` to `0.398×` (`2.51×` faster!, −3.62% bn / −3.60% raw, `5.62 → 5.42 ms`, `on/off = 0.865×`!)**, **`sympy_expand` broke `0.90×` to `0.884×` (−3.16% bn / −2.60% raw, `413.7 → 402.9 ms`, `call_bind_dict_destinations 1.41% → 0.66%`!)**, **`html5lib` −2.77% bn / −4.92% raw (`0.703× → 0.683×`, `on/off = 0.996×`!)**, **`hexiom` −5.34% raw / −6.57% G87-norm (`3.96 → 3.75 ms`, `0.594×`, `on/off 1.055× → 1.019×`!)**, **`dulwich_log` −2.73% raw / −2.15% G87-norm (`57.33 → 55.76 ms`, `0.829×`)**, **`sqlalchemy_declarative` −0.75% raw (`113.45 → 112.60 ms`, `0.994×` vs G87)**. (`tomli_loads` held flat at `0.407×` / `−0.05%` G87; `django_template` raw fell `−0.33%` to `31.27 ms`, `−0.03%` G87, `+1.58%` bn due to `−1.9%` baseline variance.)
   - **Other 8 apps:** **`0.7336×`** vs baseline (**−3.25% base-norm / −3.28% raw vs Iter 10 `0.7583×`**, **−26.9% vs Stage 6!**; **`0.7063×`** vs `golden87`, **−2.71% G87-norm**; `TRACE=off` `0.7275×`). Standouts: **`pprint_pformat` CRUSHED `0.55×` to `0.540×` (`1.85×` faster!, −8.64% bn / −8.44% raw, `1210.9 → 1108.6 ms`, `ir_tail_* 9.15% → 1.02%` −89%!, `Calls 20.0% → 11.7%`!, `JIT-M 35.9% → 42.1%`!)**, **`docutils` PLUNGED −7.37% bn / −7.40% raw (`2273.1 → 2104.9 ms`, `0.945× → 0.875×`!, `on/off 1.027× → 0.998×`, insns −4.1%!)**, **`bpe_tokeniser` PLUNGED −5.03% bn / −3.95% raw (`4123.7 → 3961.0 ms`, `0.853× → 0.810×`!, `on/off = 0.995×`)**, **`chameleon` −1.93% bn / −4.02% raw (`0.732× → 0.718×`, `on/off 1.022× → 0.993×`!)**, **`argparse_many_optionals` −1.25% bn / −1.50% raw (`1.074× → 1.061×`)**, **`pyflate` −2.31% raw / −3.31% G87-norm (`0.537×`, `on/off = 0.972×`)**. (Sole regression: **`sqlglot_optimize` `+2.07%` bn / `+1.69%` raw (`0.732×`)**, strictly `TRACE=on` drag — `TRACE=off` improved **−2.8% raw (`46.23 → 44.93 ms`)** while `on/off = 1.052×`!)
   - **29 Canonical Kernels (`TRACE=on`):** **`0.4524×`** (**−0.30% raw faster than Iter 10**, `+0.40%` bn / `+0.30%` G87-norm due to `−0.70%` baseline drift on 4 kernels, **−13.8% vs Stage 6 `0.525×`**); **28 Kernels (excl. `unpack_sequence`)**: **`0.5342×`** (**−0.31% raw**, `+0.37%` bn; `TRACE=off` `0.5743×`, **`on/off = 0.930×`** vs Iter 10 `0.934×`!). Headline kernel wins: **`regex_compile` −4.65% bn (`0.691×`)**, **`logging_format` −3.92% bn (`0.730×`)**, **`deepcopy_memo` −3.84% bn / −4.65% raw (`0.559×`)**, **`comprehensions` −3.82% bn (`0.682×`)**, **`generators` −2.93% bn / −3.25% raw (`0.632×`, recovered Iter 10 drift!)**, **`nqueens` −2.19% bn (`0.743×`)**, **`json_dumps` −1.82% bn (`0.848×`)**, **`richards` −1.46% bn / −2.88% raw / −4.66% G87-norm (`0.240×` all-time best!, `JIT-M = 81.23%`!)**, **`coroutines` −1.20% bn / −3.37% raw (`0.777×`)**, **`chaos` −0.99% bn / −3.12% raw (`0.449×`, `off 0.434×`)**, **`deltablue` −2.88% raw / −2.52% G87-norm (`on/off = 0.711×` vs `0.735×`!; `+6.65%` bn purely from `−8.94%` baseline variance!)**.
2. **Full Trajectory (`Stage 6 → Iteration 11`, Geomean vs Upstream CPython, Lower is Faster):**

| Suite | `S6` (`b4b7656`) | `I1` (`7ccbe7f`) | `I2` (`737b5c8`) | `I3` (`8181b7b`) | `I4` (`282245f`) | `I5` (`8bec85b`) | `I6` (`a1598f9`) | `I7` (`8887ec8`) | `I8` (`d60c27d`) | `I9` (`dcf06dc`) | `I10` (`abfbc69`) | **`I11` (`5cb9af4`)** | Cumul. vs `S6` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Core 8 Apps (7 base)** | 0.818× | 0.785× | 0.764× | 0.743× | 0.714× | 0.689× | 0.686× | 0.676× | 0.686× | 0.632× | 0.622× | **0.614×** *(G87: 0.664×)* | **−24.9%** |
| **Other 8 Apps (7 base)** | 1.003× | 0.952× | 0.911× | 0.875× | 0.844× | 0.841× | 0.821× | 0.825× | 0.807× | 0.769× | 0.758× | **0.734×** *(G87: 0.706×)* | **−26.9%** |
| **ALL 16 Apps (14 base)** | 0.906× | 0.864× | 0.834× | 0.806× | 0.776× | 0.761× | 0.7505× | 0.7469× | 0.7442× | 0.6970× | 0.6865× | **0.6712×** *(off: 0.6734×!)* | **−25.9%** |
| **29 Canonical Kernels** | 0.525× | 0.511× | 0.516× | 0.495× | 0.480× | 0.480× | 0.474× | 0.483× | 0.4686× | 0.4628× | 0.4506× | **0.4524×** *(raw: −0.30%)* | **−13.8%** |
| **28 Kernels (excl. `unpack`)** | 0.623× | 0.606× | 0.613× | 0.586× | 0.568× | 0.568× | 0.560× | 0.571× | 0.5541× | 0.5463× | 0.5323× | **0.5342×** *(raw: −0.31%)* | **−14.2%** |

3. **Per-Track Iteration 11 Verification (Tracks 11A–11D Directly in Hardware, Census & `perf`):**
   - **Track 11A (4-Way 128B L1 Type Cache + Class-Attr/SetAttr PIC, `d41bc128335`):**
     - *Secondary `Attr` helpers & `richards` slashed:* **`_PyValue_GetMethod` `0.293% → 0.178%` (−39%!, `docutils 1.18% → 0.22%` −81%!)**, **`_Py_type_getattro_impl` `0.226% → 0.151%` (−33%!, `docutils 0.92% → 0.45%`!)**, **`_PyValue_SetAttr` `0.078% → 0.044%` (−44%)**, **`_PyObject_GenericSetAttrWithDictValue` `0.264% → 0.232%` (−12%)**, **`_PyAttr_FrameClaimable` `0.184% → 0.127%` (−31%)**; `docutils` `Attr` fell **`8.9% → 8.0%`**, `django` **`6.2% → 5.4%`**, `9-app Attr` fell below 5% (**`5.07% → 4.98%`**), and **`richards` `Attr` fell to `1.33%` (`JIT-M = 81.23%`, `0.240×` all-time best!)**.
     - *Why 10-App `Attr` stayed `5.17%` (`+0.21 pp`, led by `argparse +2.9 pp` & `sympy +0.8 pp`) & L1d MPKI was mixed (down on 6/13, up on 7/13):* Assembly proves `1024 sets × 128B = 128 KiB` (4 × 32B ways spanning **two 64B cache lines**) is **2.67× larger than the 48 KiB L1d cache**, so ALL four Top-25 `Attr` symbols (`_PyType_LookupValueAndVersion` `0.56%`, `generic_getattr_value_slow` `0.50%`, `_PyObject_GenericGetAttrValue` `0.44%`, `generic_getattr_value_nonfast_entry` `0.40%`) STILL stall `40%–52%` on the way-0 L1d→L2 load (`cmp edi, [rax]`)! Packing **4 × 16B ways into one 64B line (`512 sets = 32 KiB`)** or emitting per-site inline polymorphic PIC in `JIT-M` directly cures this in Iter 12.
   - **Track 11B (`_PyFRAME_F_BORROWED_FUNC`, `ForIter.Generic`, `AttrWrite` miss-copy, callee-folded `eval_breaker`, `1e0ca24b764`):**
     - *Biggest `Calls`/`ir_tail_*` drop since Stage 6:* **`Calls` plunged −0.98 pp (`13.14% → 12.16%`; 9-app −1.25 pp `12.92% → 11.67%`)**, **`ir_tail_*` plunged −1.07 pp (`4.48% → 3.41%`, −23.9%!)**, and `JIT-M` rose **`+0.78 pp` (`19.99% → 20.76%`; 9-app `+1.06 pp` to `21.35%`)**!
     - **`pprint_pformat` CRUSHED `0.55×` to `0.540×` (−8.64% bn / −8.44% raw):** **`ir_tail_ForIter_Generic` `1.75% → 0.00%` (−100% across ALL 10 apps!)**, **`ir_tail_Call_Exact` `2.27% → 0.00%` (−100%!)**, **`_PyEval_call_take_loop` `1.78% → 0.00%` (−100%!)**, slashing `pprint` `ir_tail_*` **`9.15% → 1.02%` (−89%)**, `Calls` **`20.0% → 11.7%` (−8.3 pp)**, retired insns **−6.8%**, and lifting `JIT-M` **`35.9% → 42.1%` (+6.2 pp)**!
     - *Broad wins verified:* `docutils` **`−7.37%` bn (`0.875×`, `ir_tail_* 6.17% → 3.46%`)**, `bpe_tokeniser` **`−5.03%` bn (`0.810×`)**, `sympy_expand` **`−3.16%` bn (`0.884×`)**, `html5lib` **`−2.77%` bn (`0.683×`)**, `sqlalchemy` **`−0.75%` raw (`0.994×` G87)**, `richards` **`0.240×`**, `coroutines` **`−1.20%` bn / `−3.37%` raw (`0.777×`)**, `chaos` **`−0.99%` bn / `−3.12%` raw (`0.449×`)**, `sqlglot_optimize` `TRACE=off` **`−2.8%` raw (`44.93 ms`)**! Callee-folded `eval_breaker` cut `JIT-M` `call_dispatch_tstate` **−0.92 pp (`6.65% → 5.73%`)**, and `_PyFRAME_F_BORROWED_FUNC` (`test al, 0x40`) is verified live in `_PyRop_RetireFixed`.
   - **Track 11C (`trace_policy.c` probation-scoped linked-exit & 48 KiB budget, 1-tuple close stub, acyclic `mj_dom_build`, `cfe37c5bccf`):**
     - **`TRACE=on` (`0.6712×`) beats `TRACE=off` (`0.6734×`, `on/off = 0.9991×`) across ALL 16 apps again!**
     - **`hexiom` trace thrash cured:** `exits_linked` **`1,021,567 → 23,054` (−97.7%!)**, `exits_to_copy` **`68,284 → 2,724` (−96.0%!)**, `trace_code_bytes` **`49.4 → 19.6 KB` (−60.3%)**, `active_trees` **`8 → 3`**, slashing `hexiom` `on/off` **`1.055× → 1.019×`** (`3.96 → 3.75 ms`, **−5.34% raw / −6.57% G87-norm**!).
     - **`docutils` (`1.027× → 0.998×`, `exits_to_copy 98.3K → 21.3K` −78.4%, `trace_code_bytes` −41.3%), `chameleon` (`1.022× → 0.993×`), `html5lib` (`1.010× → 0.996×`), `django` (`1.005× → 0.992×`), `bpe_tokeniser` (`1.006× → 0.995×`), `mako` (`0.897× → 0.865×`), and `deltablue` (`0.735× → 0.711×`, −2.88% raw!)** all turned cleanly positive for `TRACE=on`! (`argparse` cut `roots 15→8` and `exits_to_copy −58%` while holding `1.031×`; only `sqlglot_optimize` `1.052×` remains a trace-compile outlier.)
     - **Acyclic `mj_dom_build`:** **`mj_dom_build` `0.442% → 0.395%` (−11%, #12 → #18; `argparse 1.10% → 0.43%` −61%!)** and **`mj_dom_step_ins` `0.326% → 0.234%` (−28%)**, pulling total `Compile` down **`7.91% → 7.78%`**.
   - **Track 11D (`PyFunction` freelist, `_PyCFunction_NewValue` non-GC skip, MiMalloc direct pop, frameless dict + `prefetcht2`, interned `call_bind_dict_destinations`, direct `_PyIR_Assemble`, `47a5caacf94`):**
     - **`_mi_page_malloc_zero` OBLITERATED −89% (`0.761% → 0.085%`!, KNOCKED CLEAN OUT OF TOP 25! `mako 1.44% → 0.00%`)**, **`mi_free_ex` −23% (`1.164% → 0.894%`, #1 → #3)**, **`mi_heap_malloc` −7% (`1.076% → 1.005%`)** — partially shifted into `PyObject_Malloc` (`0.17% → 0.54%`, #9, verified live with `prefetcht0 [rcx]`), yielding a net **−0.64 pp** drop across the four allocator symbols (`3.17% → 2.53%`)!
     - **`call_bind_dict_destinations` HALVED −54% (`0.158% → 0.073%`, `sympy_expand 1.41% → 0.66%` −53%!)**
     - **`_PyRop_CallNative` −22% (`0.474% → 0.370%`, #10 → #22; `django 1.09% → 0.52%` −52%!)**
     - **`_PyIR_Assemble` −18% (`0.396% → 0.324%`, #15 → #30 — KNOCKED OUT OF TOP 25!)**
     - **`dict_lookup_unicode_miss` −37% (`0.356% → 0.225%`, OUT OF TOP 25!; `sympy 0.76% → 0.28%` −63%!)** & **`dict_dealloc` −33% (`0.317% → 0.212%`, `django 1.04% → 0.30%`!)**
     - *Relative-share shift on freelist absorption:* `PyFunction_NewWithQualName` (`0.18% → 0.27%`) and `_PyCFunction_NewValue` (`0.16% → 0.21%`) absorbed allocation work out of `_mi_page_malloc_zero`/`mi_free_ex` while wall time dropped strongly across both `django` and `pprint`.
4. **Exact Distance to `0.50×` (`2.00×` Speed):** From **`0.6712×`** (`1.49×` speed) to **`0.500×`** now requires a **`−25.5%`** wall-time cut (down from `−27.2%` in Iter 10, `−28.3%` in Iter 9, and `−44.8%` in Stage 6!). With the irreducible C-kernel floor at **`9.40%`** (`10.24%` incl. `deque_join_ascii_fast` `0.59%` + `unicode_join_values_ascii_fast` `0.25%`), **`~89.8%–90.6%`** remains addressable — eliminating **`~28.2%`** of remaining addressable overhead reaches `0.50×`.

---

## 1. Full 16-App Real-World Wall-Time Suite (Quiet CPU 15, Interleaved Rounds)

*(Core 8: median of 3 interleaved rounds; Other 8: median of 2 interleaved rounds — exact Stage 6 / Iter 1–10 methodology.)*

| App | Base (ms) | Gold87 (ms) | I11-off (ms) | I11-on (ms) | **I11 / Base** | I10 / Base | I9 / Base | S6 / Base | **I11 / G87** | **I11 / I10 (raw)** | **I11 / I10 (base-norm)** | **I11 / S6 (base-norm)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 113.28 | **111.00** | 112.60 | N/A | N/A | N/A | N/A | **0.994×** | **−0.8%** | N/A *(G87: +0.3%)* | N/A | 1.014× |
| `dulwich_log` | 67.24 | 64.44 | **55.15** | 55.76 | **0.829×** | 0.830× | 0.839× | 1.015× | **0.865×** | **−2.7%** | **−0.1%** *(G87: −2.2%)* | **0.817×** | 1.011× |
| `django_template` | 45.69 | 49.80 | 31.54 | **31.27** | **0.684×** | 0.674× | 0.695× | 0.930× | **0.628×** | **−0.3%** | +1.6% *(G87: −0.0%)* | **0.736×** | **0.992×** |
| `mako` | 13.63 | 12.37 | 6.26 | **5.42** | **0.398×** | 0.412× | 0.407× | 0.637× | **0.438×** | **−3.6%** | **−3.6%** | **0.624×** | **0.865×** |
| `html5lib` | 66.69 | 64.53 | 45.73 | **45.55** | **0.683×** | 0.703× | 0.711× | 0.867× | **0.706×** | **−4.9%** | **−2.8%** | **0.788×** | **0.996×** |
| `tomli_loads` | 2260.70 | 2035.54 | **905.96** | 920.25 | **0.407×** | 0.405× | 0.419× | 0.605× | **0.452×** | +0.3% | +0.5% *(G87: −0.1%)* | **0.673×** | 1.016× |
| `sympy_expand` | 455.70 | 500.57 | **400.02** | 402.88 | **0.884×** | 0.913× | 0.908× | 1.058× | **0.805×** | **−2.6%** | **−3.2%** | **0.835×** | 1.007× |
| `hexiom` | 6.31 | 6.01 | **3.68** | 3.75 | **0.594×** | 0.597× | 0.629× | 0.734× | **0.625×** | **−5.3%** | **−0.6%** *(G87: −6.6%)* | **0.809×** | 1.019×† |
| **GEOMEAN (Core 8)** | | | | | **0.614× (7)** | 0.622× (7) | 0.632× (7) | 0.818× (7) | **0.664× (8)** | **−2.5% (8)** | **−1.2% (7)** | **0.751× (7)** | **0.989× (8)** |
| `chameleon` | 12.15 | 13.65 | 8.78 | **8.72** | **0.718×** | 0.732× | 0.723× | 1.077× | **0.639×** | **−4.0%** | **−1.9%** | **0.667×** | **0.993×** |
| `docutils` | 2405.58 | 2742.83 | 2108.46 | **2104.92** | **0.875×** | 0.945× | 0.940× | 1.129× | **0.767×** | **−7.4%** | **−7.4%** | **0.775×** | **0.998×** |
| `sqlglot_optimize` | 64.56 | 67.98 | **44.93** | 47.28 | **0.732×** | 0.718× | 0.734× | 0.942× | **0.695×** | +1.7% | +2.1% *(off: −2.8% raw!)* | **0.777×** | 1.052×‡ |
| `pyflate` | 395.11 | 329.39 | 218.18 | **212.01** | **0.537×** | 0.537× | 0.540× | 0.802× | **0.644×** | **−2.3%** | **−0.1%** *(G87: −3.3%)* | **0.669×** | **0.972×** |
| `pprint_pformat` | 2054.86 | 2285.90 | **1087.49** | 1108.60 | **0.540×** | 0.591× | 0.637× | 0.925× | **0.485×** | **−8.4%** | **−8.6%** | **0.583×** | 1.019× |
| `argparse_many_optionals` | 0.69 | 0.77 | **0.71** | 0.73 | **1.061×** | 1.074× | 1.063× | 1.155× | **0.944×** | **−1.5%** | **−1.3%** | **0.919×** | 1.031× |
| `bpe_tokeniser` | 4891.70 | 5346.47 | 3980.35 | **3960.97** | **0.810×** | 0.853× | 0.869× | 1.042× | **0.741×** | **−4.0%** | **−5.0%** | **0.777×** | **0.995×** |
| `networkx_k_core` | N/A* | 2399.64 | **1963.54** | 1998.17 | N/A | N/A | N/A | N/A | **0.833×** | +0.2% | N/A *(G87: +0.7%)* | N/A | 1.018× |
| **GEOMEAN (Other 8)** | | | | | **0.734× (7)** | 0.758× (7) | 0.769× (7) | 1.003× (7) | **0.706× (8)** | **−3.3% (8)** | **−3.3% (7)** | **0.731× (7)** | 1.010× (8) |
| **GEOMEAN (ALL 16)** | | | | | **0.6712× (14)** | **0.6865× (14)** | **0.6970× (14)** | **0.906× (14)** | **0.6850× (16)** | **−2.9% (16)** | **−2.2% (14)** | **0.7410× (14)** | **0.9991× (16)** |

*\*`baseline-default` lacks `_sqlite3` / `_bz2` (all 16/16 run on `golden87` & `tj95-release`; **16/16 beat `golden87`** and **13/14 beat `baseline`**). †Track 11C slashed `hexiom`'s `exits_linked` **−97.7% (`1,021,567 → 23,054`)** and `exits_to_copy` **−96.0% (`68,284 → 2,724`)**, cutting `hexiom` `on/off` from `1.055× → 1.019×` and flipping `docutils` (`1.027× → 0.998×`), `chameleon` (`1.022× → 0.993×`), `html5lib` (`1.010× → 0.996×`), `django` (`1.005× → 0.992×`), `bpe_tokeniser` (`1.006× → 0.995×`), and ALL 16 apps (`1.0022× → 0.9991×`) back in favor of `TRACE=on`! ‡`sqlglot_optimize` `TRACE=off` actually improved **−2.8% raw (`46.23 → 44.93 ms`)**, while `TRACE=on` (`1.052×`) paid `16` roots (`13` unlinked) and `+1.7 pp` `Compile`.*

---

## 2. 29 Canonical Kernels (Quiet CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | **I11 / Base** | I10 / Base | I9 / Base | S6 / Base | **I11 / G87** | **I11 / I10 (raw)** | **I11 / I10 (base-norm)** | **I11 / S6 (base-norm)** | I11-off / Base | I11 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.4524× (2.21×)** | 0.4506× | 0.4628× | 0.525× | **0.5167×** | **−0.30%** | +0.40%* | **0.862× (−13.8%)** | **0.6244×** | **0.725×** |
| **28 Kernels (excl. `unpack_sequence`)** | **0.5342× (1.87×)** | 0.5323× | 0.5463× | 0.623× | **0.6132×** | **−0.31%** | +0.37%* | **0.858× (−14.2%)** | **0.5743×** | **0.930×** |
| **26 Kernels (excl. 3 `deepcopy*`)** | **0.4339× (2.30×)** | 0.4319× | 0.4442× | — | **0.5031×** | **−0.31%** | +0.47%* | **0.870× (−13.0%)** | **0.6227×** | **0.697×** |

*\*Across the 29 kernels, `tj95_on` raw wall time improved **−0.30%** (`−0.31%` on 28 kernels) and `on/off` strengthened (`0.934× → 0.930×`), while `baseline-default` happened to measure `−0.70%` faster across 4 short kernels (`deltablue −8.94%`, `logging_silent −5.13%`, `spectral_norm −4.69%`, `go −4.20%`), accounting for the entire `+0.40%` base-normalized delta.*

<details>
<summary>Per-kernel ratios vs baseline, golden87, Iter 10, and Iter 9 (all 29 kernels, sorted by I11/I10 base-norm)</summary>

| Kernel | **I11 / Base** | I10 / Base | I9 / Base | I8 / Base | **I11 / I10 (bn)** | **I11 / I10 (raw)** | I11 / G87 | I11-off / Base | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `regex_compile` | **0.691×** | 0.725× | 0.729× | 0.752× | **−4.7%** | **−3.9%** | 0.737× | 0.675× | 1.024× |
| `logging_format` | **0.730×** | 0.759× | 0.741× | 0.763× | **−3.9%** | **−1.4%** | 0.753× | 0.732× | **0.997×** |
| `deepcopy_memo` | **0.559×** | 0.581× | 0.571× | 0.593× | **−3.8%** | **−4.7%** | 0.555× | 0.559× | 1.001× |
| `comprehensions` | **0.682×** | 0.709× | 0.748× | 0.747× | **−3.8%** | **−3.9%** | 0.652× | 0.615× | 1.109× |
| `generators` | **0.632×** | 0.651× | 0.615× | 0.610× | **−2.9%** | **−3.3%** | 0.764× | 0.625× | 1.012× |
| `nqueens` | **0.743×** | 0.760× | 0.777× | 0.781× | **−2.2%** | **−1.3%** | 0.717× | 0.743× | 1.000× |
| `json_dumps` | **0.848×** | 0.864× | 0.895× | 0.881× | **−1.8%** | **−1.4%** | 0.824× | 0.797× | 1.064× |
| `richards` | **0.240×** | 0.244× | 0.263× | 0.270× | **−1.5%**† | **−2.9%** | **0.405×** | 0.241× | **0.999×** |
| `float` | **0.253×** | 0.257× | 0.245× | 0.279× | **−1.2%** | +0.7% | 0.414× | 0.356× | **0.713×** |
| `coroutines` | **0.777×** | 0.786× | 0.867× | 0.752× | **−1.2%** | **−3.4%** | 0.783× | 0.763× | 1.018× |
| `nbody` | **0.144×** | 0.146× | 0.147× | 0.142× | **−1.0%** | +1.5% | 0.235× | 0.267× | **0.540×** |
| `chaos` | **0.449×** | 0.453× | 0.451× | 0.463× | **−1.0%** | **−3.1%** | 0.587× | **0.434×** | 1.035× |
| `xml_etree_parse` | **0.834×** | 0.839× | 0.847× | 0.832× | −0.7% | +1.2% | 0.946× | 0.829× | 1.005× |
| `pickle` | 0.983× | 0.982× | 0.985× | 1.045× | +0.0% | +0.3% | 0.978× | 0.974× | 1.009× |
| `unpickle` | 0.890× | 0.885× | 0.889× | 0.902× | +0.6% | +0.8% | 0.970× | 0.873× | 1.020× |
| `json_loads` | 0.807× | 0.798× | 0.801× | 0.856× | +1.2% | +1.7% | 0.918× | 0.801× | 1.008× |
| `unpack_sequence` | 0.004× | 0.004× | 0.004× | 0.004× | +1.2% | −0.1% | 0.004× | 6.485× | **0.001×** |
| `deepcopy` | 0.708× | 0.700× | 0.723× | 0.759× | +1.2% | +1.3% | 0.694× | 0.697× | 1.017× |
| `xml_etree_process` | 0.622× | 0.613× | 0.628× | 0.656× | +1.4% | +2.2% | 0.726× | 0.591× | 1.052× |
| `raytrace` | 0.336× | 0.330× | 0.347× | 0.353× | +1.8% | +1.1% | 0.426× | 0.332× | 1.012× |
| `deepcopy_reduce` | 0.694× | 0.681× | 0.699× | 0.718× | +2.0% | +2.9% | 0.717× | 0.672× | 1.033× |
| `fannkuch` | 0.677× | 0.663× | 0.700× | 0.666× | +2.0% | +2.3% | 0.731× | 0.697× | **0.971×** |
| `xml_etree_iterparse` | 0.779× | 0.762× | 0.774× | 0.762× | +2.2% | +2.9% | 0.855× | 0.796× | **0.978×** |
| `go` | 0.630× | 0.609× | 0.688× | 0.658× | +3.4%‡ | **−0.9%** | **0.675×** | 0.622× | 1.012× |
| `xml_etree_generate` | 0.610× | 0.589× | 0.617× | 0.632× | +3.6% | +4.5% | 0.731× | 0.580× | 1.052× |
| `logging_simple` | 0.713× | 0.680× | 0.710× | 0.727× | +4.8% | +1.9% | 0.721× | 0.722× | **0.986×** |
| `spectral_norm` | 0.055× | 0.053× | 0.053× | 0.055× | +5.1%‡ | +0.1% | **0.104×** | 0.191× | **0.289×** |
| `logging_silent` | 0.419× | 0.398× | 0.417× | 0.428× | +5.3%‡ | **−0.1%** | **0.452×** | 0.376× | 1.115× |
| `deltablue` | 0.503× | 0.471× | 0.516× | 0.538× | +6.7%‡ | **−2.9%** | **0.516×** | 0.707× | **0.711×** |

*†`richards` set a new all-time best (`0.240×`, −4.66% G87-norm, `JIT-M = 81.23%`, `Attr = 1.33%`). ‡On `deltablue` (−2.9% raw, −2.5% G87-norm, `on/off = 0.711×`), `go` (−0.9% raw, −3.8% G87-norm), `logging_silent` (−0.1% raw, −0.3% G87-norm), and `spectral_norm` (+0.1% raw, −0.7% G87-norm), `tj95_on` itself improved or held flat while `baseline-default` dropped `−4.2%` to `−8.9%` in this run.*

</details>

---

## 3. Post-Iter-11 Hardware Counters (`perf stat`, Quiet CPU 15), Compile Counts, THP & JIT Code Size

*(Non-multiplexed 2-pass `perf stat` + `-X method_dump=summary` counts + `smaps` THP. Default `_PyJIT_TIER1_WARMUP = 0` → `T1 = 0` on all 13 runs.)*

| App | **IPC (`I10 → I11`)** | L1i MPKI (`I10 → I11`) | L1d MPKI (`I10 → I11`) | iTLB MPKI (`I10 → I11`) | dTLB MPKI (`I10 → I11`) | BrMiss% (`I10 → I11`) | **Insns (`I10 → I11`)** | T2 (PEA / Leaf) | **Live Mem / Cumul Hot (KB, vs I10)** | THP Huge |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.565 →` **`1.615`** | `4.67 →` **`4.42`** | `23.55 → 23.57` | `0.286 →` **`0.217`** | `0.293 → 0.305` | `1.75 →` **`1.71%`** | `51.50 →` **`49.41G`** (**−4.1%**) | `555 (13 / 18)` | **`4268 (−2.3%) / 3984 (−0.3%)`** | **45056 KB** |
| `sqlglot_optimize` | `1.692 →` **`1.698`** | `4.05 →` **`3.98`** | `20.95 →` **`20.70`** | `0.070 → 0.100` | `0.211 → 0.212` | `2.23 → 2.27%` | `3.26 → 3.28G` (+0.5%) | `121 (1 / 1)` | `1640 (+1.3%) / 1165 (+1.5%)` | **4096 KB** |
| `argparse_many_optionals` | `1.338 → 1.338` | `4.78 → 4.96` | `26.87 → 27.28` | `0.304 →` **`0.259`** | `0.380 →` **`0.353`** | `3.67 → 3.71%` | `1.31 →` **`1.28G`** (−1.8%) | `71 (0 / 1)` | `1108 (+2.6%) / 698 (+1.0%)` | **4096 KB** |
| `pprint_pformat` | `2.134 →` **`2.185`** | `6.33 →` **`6.03`** | `4.82 → 4.85` | `0.020 → 0.091` | `0.080 →` **`0.020`** | `0.33 →` **`0.26%`** | `72.90 →` **`67.95G`** (**−6.8%**) | `18 (0 / 1)` | `392 (+1.3%) / 366 (+2.2%)` | **4096 KB** |
| `django_template` | `1.554 →` **`1.631`** | `4.47 → 5.00` | `25.43 →` **`24.72`** | `0.169 → 0.224` | `0.258 → 0.267` | `2.38 →` **`1.91%`** | `3.19 → 3.96G`* | `65 (0 / 1)` | `936 (+0.4%) / 796 (+1.2%)` | **4096 KB** |
| `dulwich_log` | `1.195 →` **`1.221`** | `6.48 →` **`6.41`** | `30.62 →` **`30.05`** | `0.495 →` **`0.457`** | `0.396 → 0.397` | `3.25 →` **`3.20%`** | `2.13 →` **`2.12G`** (−0.6%) | `62 (0 / 1)` | `801 (+1.6%) / 515 (+1.8%)` | **4096 KB** |
| `sqlalchemy_declarative` | `1.277 →` **`1.286`** | `5.60 → 5.70` | `26.58 →` **`26.16`** | `0.246 → 0.251` | `0.607 →` **`0.576`** | `3.80 → 3.81%` | `5.23 →` **`5.22G`** (−0.3%) | `200 (2 / 5)` | `3364 (+2.3%) / 2228 (+1.7%)` | **6144 KB** |
| `sympy_expand` | `1.568 →` **`1.580`** | `5.72 → 6.18` | `22.39 → 23.15` | `0.250 →` **`0.170`** | `0.256 →` **`0.238`** | `1.59 →` **`1.56%`** | `17.73 →` **`17.28G`** (**−2.5%**) | `157 (7 / 5)` | **`1786 (−4.0%)`** `/ 1341 (+1.9%)` | **4096 KB** |
| `tomli_loads` | `2.222 → 2.186` | `4.84 → 4.89` | `12.29 → 12.73` | `0.010 → 0.195` | `0.091 → 0.122` | `0.38 → 0.40%` | `35.80 →` **`35.50G`** (−0.8%) | `37 (0 / 1)` | `707 (+1.1%) / 483 (+1.2%)` | **4096 KB** |
| `mako` | `2.250 → 2.243` | `1.16 →` **`1.12`** | `11.58 →` **`11.34`** | `0.044 → 0.116` | `0.154 →` **`0.145`** | `1.35 →` **`1.34%`** | `2.70 →` **`2.69G`** (−0.4%) | `36 (0 / 1)` | `744 (+1.3%) / 619 (+1.2%)` | **4096 KB** |
| *`networkx_k_core`* | `0.954 → 0.952` | `3.85 → 4.93` | `19.66 → 20.15` | `0.123 →` **`0.097`** | `2.192 → 2.225` | `0.83 → 0.87%` | `43.42 →` **`42.90G`** (−1.2%) | `72 (0 / 2)` | `981 (+1.7%) / 768 (+1.8%)` | **4096 KB** |
| *`hexiom` (`TRACE=on`)* | `1.739 →` **`1.777`** | `2.29 →` **`1.98`** | `16.03 →` **`15.40`** | `0.069 → 0.073` | `0.220 →` **`0.208`** | `2.64 → 2.66%` | `1.15 → 1.19G` (+3.5%) | `26 (0 / 2)` | **`578 (−3.8%)`** `/ 575 (+8.1%)` | **4096 KB** |
| *`hexiom` (`TRACE=off`)* | `1.893 → 1.759` | `1.98 →` **`1.96`** | `15.43 →` **`15.33`** | `0.056 → 0.062` | `0.209 →` **`0.208`** | `2.27 → 2.61%` | `1.30 →` **`1.14G`** (−12.3%) | `26 (0 / 2)` | `566 (+1.2%) / 579 (+8.0%)` | **4096 KB** |

*\*`django_template` `perf stat` `instructions:u` stepped up (`3.19 → 3.96G`) strictly because `ho/run.py --min-time 0.1` auto-calibrated from 3 to 4 inner loops once per-iteration time dropped to `31.27 ms` (`IPC` rose `1.554 → 1.631` and `branch-miss%` fell `2.38% → 1.91%`).*

**Key Hardware Takeaways:**
- **Massive Instruction & IPC Gains Across Real Apps:** Retired instructions dropped on **10/13 runs** — led by **`pprint_pformat` −6.8%**, **`docutils` −4.1%**, **`sympy_expand` −2.5%**, **`argparse` −1.8%**, and **`networkx_k_core` −1.2%** — while **IPC rose on 8/13 runs** (`django +5.0%`, `docutils +3.2%`, `pprint +2.4%`, `hexiom +2.2%`, `dulwich +2.2%`, `sympy +0.8%`).
- **L1d MPKI Mixed (`6/13` down, `7/13` up):** `django −2.8%`, `dulwich −1.9%`, `sqlalchemy −1.6%`, `mako −2.1%`, `sqlglot −1.2%`, `hexiom −3.9%` improved, while `sympy +3.4%`, `tomli +3.6%`, `networkx +2.5%`, `argparse +1.5%` ticked up because Track 11A's 4-way 128B L1 type cache (`128 KiB` total) exceeds the 48 KiB L1d cache!

---

## 4. Inlining, `fast_entry` / `leaf_entry v2`, Direct `call rel32` & PEA Census (`-X method_dump=cfg/inline` + Live Byte Scan, 8 Apps + `tomli`/`mako`)

*(Calls deduplicated to the latest compiled unit per unique method; `FE` / `T2ret` / `LEAF` / `call r11` / direct `call rel32` measured by byte-exact scan of live `/proc/self/mem` across all mapped `py::jit:` units.)*

| Group / App | T2 Comp (`Uniq`) | Inlined Py Calls (`I10 → I11`) | `Prop` (`k=5`) | `Poly` (arms) | `Bin`/`GetI` (`k=4,6`) | PEA (`I10→I11`) | `FE` / `T2ret` | `leaf_entry` (`I10→I11`) | `fast r11` (`I10→I11`) | `fast rel32` (patched) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `django_template` | `64 (57)` | `26.80% → 26.80%` | `0` | `1 (1)` | `0 / 0` | `0 → 0` | `45 / 2` | `1 → 1` | `8 → 8` | `33` |
| `sqlalchemy_declarative` | `167 (147)` | `23.57% → 23.57%` | `7` | `5 (8)` | `0 / 0` | `2 → 2` | `107 / 3` | `5 → 5` | `13 → 13` | `50` |
| `dulwich_log` | `62 (58)` | `25.41% → 25.41%` | `6` | `0` | `0 / 0` | `0 → 0` | `56 / 8` | `1 → 1` | `4 → 4` | `47` |
| `sqlglot_optimize` | `109 (82)` | `21.91% → 21.91%` | `18` | `1 (1)` | `0 / 0` | `1 → 1` | `67 / 2` | `1 → 1` | `4 → 4` | `49` |
| `docutils` | `552 (363)` | `21.84% → 21.84%` | `3` | `10 (11)` | `0 / 0` | `13 → 13` | `343 / 21` | `16 → 16` *(sum: 18)* | `12 → 12` | `293` |
| `sympy_expand` | `152 (120)` | `18.97% → 18.97%` | `30` | `6 (8)` | `0 / 0` | `6 → 6` | `95 / 6` | `5 → 5` | `16 → 16` | `54` |
| `pprint_pformat` | `17 (13)` | `22.37% → 22.37%` | `0` | `0` | `0 / 0` | `0 → 0` | `13 / 2` | `1 → 1` | `0 → 0` | `8` |
| `argparse_many_optionals` | `64 (60)` | `13.56% →` **`14.04%`** | `1` | `0` | `0 / 0` | `0 → 0` | `53 / 3` | `1 → 1` | `2 → 2` | `52` |
| **Stage 6 6-App Total** | `1106 (827)` | `22.60% → 22.60%` | `64` | `23 (29)` | `0 / 0` | `22 → 22` | `713 / 42` | `29 → 29` *(sum: 30)* | `57 → 57` | `526` |
| **All 8-App Total** | **`1187 (900)`** | `22.05% →` **`22.07%`** | `65` | `23 (29)` | **`0 / 0`** | **`22 → 22`** | **`779 / 47`** | **`31 → 31`** *(sum: 32)* | **`59 → 59`** | **`586`** |
| *Extra: `tomli_loads`* | `37 (29)` | `36.31% → 36.31%` | `1` | `0` | `0 / 0` | `0 → 0` | `31 / 9` | `1 → 1` | `0 → 0` | `41` |
| *Extra: `mako`* | `26 (18)` | `40.68% → 40.68%` | `2` | `0` | `0 / 0` | `0 → 0` | `16 / 1` | `1 → 1` | `0 → 0` | `7` |

- **Key Census Findings:** Iteration 11 kept inlining, `leaf_entry` (`31` byte-scan / `32` summary), `fast_call_r11` (`59`), and `PEA-2` (`22` sites, `0` in 6/10 apps) intentionally invariant while focusing on runtime/lowerer/policy/allocator efficiency. **`123` un-inlined `GetItem.Getitem` sites**, **`88` remaining `GetAttr.Property` sites**, and **`PEA-2` (`22` sites)** remain wide-open Iteration 12 headroom!

---

## 5. Post-Iter-11 `perf record -F 997 -e cycles:u` Cycle Buckets & Top 25 Non-Irreducible C Symbols

### 5.1 Per-App Cycle Profile (Iter 11, `TRACE=on`) & Evolution (`Stage 6 → Iter 11`)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | **`ir_tail_*` (`I10 → I11`)** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | 13.5% | **1.0%** | **14.4%** | **7.3%** | 17.1% | **24.2%** | 12.1% | 11.8% | **13.5%** | `6.46% → 6.94%` (+0.48) |
| `mako` | 0.5% | 20.7% | 21.2% | **0.6%** | **5.0%** | 49.6% | **8.7%** | 7.7% | **7.3%** | `1.56% →` **`0.91%`** (−0.65) |
| `django_template` | **21.2%** | 1.5% | 22.7% | **5.4%** | 15.7% | 19.4% | **12.4%** | 9.4% | 14.8% | `1.93% → 1.98%` (+0.05) |
| `dulwich_log` | 19.8% | **0.4%** | **20.2%** | 2.0% | **11.1%** | **27.7%** | 13.1% | **7.1%** | 19.1% | `4.29% →` **`3.51%`** (−0.78) |
| `tomli_loads` | 37.9% | 8.6% | 46.5% | 2.4% | 5.0% | 24.4% | **10.2%** | 2.5% | **9.0%** | `0.22% → 0.36%` (+0.14) |
| `sympy_expand` | **18.0%** | 1.2% | **19.2%** | 11.8% | 16.4% | **22.8%** | 12.5% | **4.5%** | 13.0% | `2.28% → 2.87%` (+0.59) |
| `docutils` | **21.2%** | 1.0% | **22.3%** | **8.0%** | **10.8%** | 29.3% | **11.7%** | **5.0%** | 12.3% | `6.17% →` **`3.46%`** (**−2.71**) |
| `sqlglot_optimize` | 17.9% | 0.3% | 18.2% | 5.2% | **12.2%** | 21.0% | **11.1%** | 16.2% | **16.1%** | `5.37% → 5.84%` (+0.47) |
| `argparse_many_optionals` | 15.5% | 0.2% | 15.6% | 6.8% | 16.5% | 18.5% | 10.5% | **12.8%** | **19.1%** | `7.35% →` **`7.19%`** (−0.16) |
| `pprint_pformat` | **42.1%** | **0.8%** | **42.9%** | 2.2% | **11.7%** | **23.5%** | 10.8% | 0.8% | 8.0% | `9.15% →` **`1.02%`** (**−8.13**) |
| **Iter 11 10-APP MEAN** | **20.76%** | **3.57%** | **24.33%** | **5.17%** | **12.16%** | **26.04%** | **11.30%** | **7.78%** | **13.22%** | **3.41%** |
| *Iter 10 10-APP MEAN* | *19.99%* | *4.30%* | *24.29%* | *4.96%* | *13.14%* | *25.42%* | *11.12%* | *7.91%* | *13.23%* | *4.48%* |
| *Iter 9 10-APP MEAN* | *19.58%* | *3.92%* | *23.50%* | *5.09%* | *13.31%* | *25.04%* | *12.24%* | *7.53%* | *13.51%* | *4.55%* |
| *Iter 8 10-APP MEAN* | *18.77%* | *3.26%* | *22.04%* | *5.38%* | *14.22%* | *25.91%* | *11.53%* | *7.62%* | *13.31%* | *4.98%* |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (I11 − I10, 10-app)** | **+0.78 pp** | −0.73 pp | **+0.05 pp** | +0.21 pp | **−0.98 pp** | +0.62 pp | +0.19 pp | **−0.13 pp** | **−0.01 pp** | **−1.07 pp** |
| **Iter 11 9-APP MEAN (excl. `argparse`)** | **21.35%** | **3.95%** | **25.30%** | **4.98%** | **11.67%** | **26.89%** | **11.40%** | **7.22%** | **12.56%** | **2.99%** |
| *Iter 10 9-APP MEAN (excl. `argparse`)* | *20.29%* | *4.65%* | *24.94%* | *5.07%* | *12.92%* | *26.33%* | *11.35%* | *7.18%* | *12.33%* | *4.16%* |
| **Delta (I11 − I10, 9-app)** | **+1.06 pp** | −0.70 pp | **+0.36 pp** | **−0.09 pp** | **−1.25 pp** | +0.56 pp | +0.04 pp | +0.04 pp | +0.23 pp | **−1.17 pp** |
| *Extra: `networkx_k_core`* | *18.5%* | *1.7%* | *20.2%* | *3.2%* | *2.5%* | *54.3%* | *6.7%* | *1.0%* | *13.1%* | *0.64% → 0.56%* |
| *Extra: `hexiom` (`TRACE=on`)* | *18.4%* | *0.3%* | *18.7%* | *1.2%* | *17.5%* | *16.1%* | *3.0%* | *21.2%* | *22.2%* | *9.44% → 5.75%* |
| *Extra: `hexiom` (`TRACE=off`)* | *28.4%* | *0.0%* | *28.4%* | *0.8%* | *16.3%* | *15.4%* | *4.8%* | *17.7%* | *16.6%* | *8.77% → 5.64%* |

- **`Cont/Op` Decomposition (10-App Mean):** Irreducible C-kernel floor sits at **`9.40%`** (`10.24%` incl. `deque_join_ascii_fast` `0.59%` + `unicode_join_values_ascii_fast` `0.25%`). Avoidable `Cont/Op` rose slightly in *relative* share (`15.94% → 16.64%`, `+0.70 pp`) strictly because `Calls`/`ir_tail_*` shrank by `−0.98 pp / −1.07 pp` (`vm_op_dispatch` fell **−0.27 pp `2.95% → 2.68%`**, while `set_hash_lookup` `0.64% → 0.94%` on `pprint`, `dict_hash_lookup` `5.71% → 5.96%`, and `list_tuple_deque` `2.84% → 3.09%` on `mako` `deque_append` grew in relative weight).
- **`JIT-M` Hit an All-Time High (`20.76%` 10-App / `21.35%` 9-App; `+0.78 pp` / `+1.06 pp`!)** — **`tomli_loads` `46.5%`, `pprint_pformat` `42.9%` (+7.0 pp!), `django_template` `22.7%`, `docutils` `22.3%` (+3.4 pp!), `mako` `21.2%`** — while **`Calls` hit a new all-time low (`12.16%`, `ir_tail_*` `3.41%` — down −24% in a single iteration!)** and **`Compile` fell (`7.91% → 7.78%`)**.

### 5.2 Top 25 Non-Irreducible C Symbols (10-App Mean `% cycles:u`)

*(Excluding irreducible C kernels: `replace` `1.71%`, `unicode_replace` `1.15%`, `sre_ucs1_match` `0.88%`, `siphash13` `0.26%`, `_PyUnicode_FromASCII` `0.21%`, `_PyUnicode_JoinArray.part.0` `0.20%`, `_PyLong_ValueRepr` `0.16%`, `list_sort_impl` `0.14%`, `sre_search` `0.13%`, `inflate` `0.12%`.)*

| Rank | Symbol | Bucket | **Iter 11** | Iter 10 | Delta (I11−I10) | Apps ≥0.1% | Peak App & Notes |
| ---: | --- | --- | ---: | ---: | ---: | ---: | --- |
| 1 | **`_Py_Dealloc`** | `Mem/GC` | **1.22%** | 1.05% | +0.17 pp | 10 | `2.01%` `django` (**`52.6%` on `cmp ax, 0x20` + `18.4%` C-stack check + TLS!**) |
| 2 | **`mi_heap_malloc`** | `Mem/GC` | **1.00%** | 1.08% | **−0.07 pp** | 9 | `1.62%` `sqlglot` (**`60.6%` on `add [rax+0x20], 1`** stalled on `[rdx]`!) |
| 3 | **`mi_free_ex`** | `Mem/GC` | **0.89%** | 1.16% | **−0.27 pp** | 10 | `1.93%` `mako` (**down −23% from #1!**; `48.2%` page flags + `15.9%` `sub [rdi+0x20], 1`) |
| 4 | **`tuple_dealloc`** | `Mem/GC` | **0.82%** | 0.75% | +0.07 pp | 10 | `1.48%` `sqlglot`, `1.20%` `sympy` (`dictiter_pair` & non-sunk tuples) |
| 5 | **`deduce_unreachable_vec.constprop.0`** | `Other` (GC) | **0.80%** | 0.71% | +0.09 pp | 9 | `2.65%` `docutils`; `9.56%` `networkx` |
| 6 | **`deque_join_ascii_fast`** | `Cont/Op` | **0.59%** | 0.59% | +0.00 pp | 1 | **`5.92%` `mako`** (near-irreducible join loop) |
| 7 | **`deque_append`** | `Cont/Op` | **0.59%** | 0.38% | +0.21 pp | 1 | **`5.90%` `mako`** (`26.2%` post-INCREF branch + `22.8%` maxlen cmp!) |
| 8 | **`_PyType_LookupValueAndVersion`** | `Attr` | **0.56%** | 0.55% | +0.01 pp | 8 | `1.64%` `django` (**`40.2%` 128 KiB L1-cache miss + `41.1%` output store!**) |
| 9 | **`PyObject_Malloc`** | `Mem/GC` | **0.54%** | 0.17% | +0.37 pp* | 7 | `1.80%` `dulwich`, `1.52%` `mako` (*absorbed `_mi_page_malloc_zero` `0.76%→0.09%`!*) |
| 10 | **`_Py_dict_lookup`** | `Cont/Op` | **0.52%** | 0.53% | **−0.01 pp** | 9 | `1.18%` `sympy` (`19.8%` index load + `18.4%` key cmp + `10.8%` dk_kind) |
| 11 | **`generic_getattr_value_slow`** | `Attr` | **0.50%** | 0.42% | +0.08 pp | 8 | `1.15%` `sympy` (`django 1.26% → 0.90%` −29%) |
| 12 | **`list_dealloc`** | `Mem/GC` | **0.49%** | 0.35% | +0.14 pp | 9 | `1.01%` `docutils` |
| 13 | **`_PyEval_VectorValue`** | `Calls` | **0.47%** | 0.47% | +0.00 pp | 9 | `1.71%` `sympy` (down from `1.89%`) |
| 14 | **`insertdict`** | `Cont/Op` | **0.45%** | 0.37% | +0.07 pp | 10 | `1.38%` `sympy`; `4.68%` `networkx` |
| 15 | **`_PyObject_GenericGetAttrValue`** | `Attr` | **0.44%** | 0.38% | +0.06 pp | 8 | `1.27%` `docutils` (**`41.4%` 128 KiB L1-cache miss!**) |
| 16 | **`_PyRop_RetireFixed`** | `Calls` | **0.41%** | 0.35% | +0.06 pp | 6 | **`2.32%` `pprint`** (`24.1%` null check + `18.5%` DECREF; `_PyFRAME_F_BORROWED_FUNC` live!) |
| 17 | **`generic_getattr_value_nonfast_entry`** | `Attr` | **0.40%** | 0.42% | **−0.02 pp** | 8 | `0.87%` `sqlglot` (down from `0.97%`) |
| 18 | **`mj_dom_build`** | `Compile` | **0.40%** | 0.44% | **−0.05 pp** | 8 | `0.89%` `sqlglot` (**down from #12; `argparse 1.10% → 0.43%` −61%!**) |
| 19 | **`_PyTraceAlloc_Allocate`** | `Compile` | **0.39%** | 0.34% | +0.05 pp | 8 | `0.80%` `sqlalchemy` |
| 20 | **`generic_getattr_value`** | `Attr` | **0.38%** | 0.34% | +0.04 pp | 6 | `1.01%` `sympy` (**`51.6%` 128 KiB L1-cache miss!**) |
| 21 | **`_PyValue_GetAttr`** | `Attr` | **0.38%** | 0.29% | +0.09 pp | 8 | `0.89%` `sympy` (`29.7%` `PyUnicode_Type` check + `28.6%` `tp_getattro` dispatch!) |
| 22 | **`_PyRop_CallNative`** | `Calls` | **0.37%** | 0.47% | **−0.10 pp** | 10 | `1.15%` `sqlalchemy` (**down −22% from #10; `django 1.09% → 0.52%`!**) |
| 23 | **`dictkeys_decref.part.0.constprop.0`** | `Mem/GC` | **0.37%** | 0.26% | +0.11 pp | 8 | `0.79%` `sympy` |
| 24 | **`set_lookkey`** | `Cont/Op` | **0.37%** | 0.19% | +0.18 pp | 5 | **`2.05%` `pprint`** (non-ASCII/int `id()` set membership in `pprint`!) |
| 25 | **`_PyDict_GetValue`** | `Cont/Op` | **0.36%** | 0.32% | +0.05 pp | 7 | `1.14%` `argparse` |

*\*`PyObject_Malloc` (`0.17% → 0.54%`) absorbed `_mi_page_malloc_zero` (`0.76% → 0.09%`, −89%!) via Track 11D's direct MiMalloc pop; combined `mi_heap_malloc + _mi_page_malloc_zero + mi_free_ex + PyObject_Malloc` dropped **−0.64 pp (`3.17% → 2.53%`)**!*

*Notable Iteration 11 Eliminations (KNOCKED CLEAN OUT OF THE TOP 25!): **`ir_tail_ForIter_Generic` `0.27% → 0.00%` (−100%!, `pprint 1.75% → 0.00%`!)**, **`_mi_page_malloc_zero` `0.76% → 0.09%` (−89%!, #4 → GONE!)**, **`ir_tail_Call_Exact` `0.39% → 0.19%` (−51%!, #16 → GONE!, `pprint 2.27% → 0.00%`!)**, **`_PyEval_call_take_loop` `0.20% → 0.03%` (−87%!, `pprint 1.78% → 0.00%`!)**, **`dict_lookup_unicode_miss` `0.36% → 0.23%` (−37%!, #21 → GONE!)**, **`_PyIR_Assemble` `0.40% → 0.32%` (−18%!, #15 → #30!)**, **`_PyValue_Hash` `0.36% → 0.34%` (#20 → #28!)**, **`call_bind_dict_destinations` `sympy 1.41% → 0.66%` (−53%!)**, **`_PyValue_GetMethod` `0.29% → 0.18%` (−39%!, `docutils 1.18% → 0.22%`!)**, **`_Py_type_getattro_impl` `0.23% → 0.15%` (−33%!)**, **`dict_dealloc` `0.32% → 0.21%` (−33%!)**, **`mj_dom_step_ins` `0.33% → 0.23%` (−28%!)**.*

---

## 6. Big-Picture Strategic Assessment & Top 5 Evidence-Backed Iteration 12 Levers (`0.6712×` → `0.50×`)

With Iteration 11 cutting the 16-app geomean to **`0.6712×`** (`1.49×` faster than CPython, **−25.9%** since Stage 6) and restoring `TRACE=on < TRACE=off`, the profile reveals **five hard structural walls** that together account for **~52% of all remaining cycles** (and closing ~28% of addressable cycles reaches `0.50×`):

See [`annotated_asm.md`](annotated_asm.md) for full x86-64 disassembly of every hotspot below.

| Rank | Iteration 12 Lever (Structural Wall) | Assembly / Profile Evidence | Target Share | Est. 16-App / 29-K Impact |
| ---: | --- | --- | ---: | ---: |
| **1** | **Inline `r12`-Indexed Typed Close + Small-Object Slab/Freelist + Real PEA-2/3 Sinking (Alloc/RC/GC Wall)** | **ALL 5 of the Top 5** non-irreducible C symbols remain alloc/dealloc/GC (`4.73%` alone + `PyObject_Malloc` `0.54%` + `list_dealloc` `0.49%` + `dictkeys_decref` `0.37%`; **`Mem/GC + GC = 12.10%`**!). `_Py_Dealloc` (`1.22%`, #1) STILL stalls `52.6%` on `cmp ax, 0x20` + TLS + indirect `jmp rdx` on every generic JIT `CLOSE`, and **PEA-2 is still stuck at `22` sites (`0` in 6/10 apps!)**. Inlining `r12`-indexed typed close for known `tuple`/`str`/`list`/`dict` in `JIT-M`, unboxed `DictItemsStep` `(k, v)` iteration (eliminating `dictiter_pair` + `tuple_dealloc` on `sqlglot`), and expanding PEA to sink transient tuples/lists/point objects (`chaos`, `sympy`, `sqlglot`, `docutils`) directly attacks the #1 wall. | **`~12.10%`** (`Mem/GC` + GC) | **−3.0% to −5.0%** 16-app; **−3% to −5%** 29-K |
| **2** | **L1d-Resident Compact 4-Way Type Cache (`512 × 64B = 32 KiB`) + Per-Site Inline Polymorphic `GetAttr` PIC (Attr Wall)** | Track 11A's `1024 × 128B = 128 KiB` table overflows the 48 KiB L1d cache by **2.67×**, leaving ALL four Top-25 `Attr` symbols (`_PyType_LookupValueAndVersion` `0.56%`, `_PyObject_GenericGetAttrValue` `0.44%`, `generic_getattr_value` `0.38%`, `generic_getattr_value_nonfast_entry` `0.40%`) AND live `docutils` JIT-M (`Node._fast_findall` `6.9%`, `RSTState.runtime_init` `8.2%`) stalling `40%–52%` on the way-0 L1d→L2 load! Packing 4 × 16B compact ways into **one 64B cache line (`32 KiB` total)** + 2-entry per-site inline polymorphic PIC in `JIT-M` attacks the entire `Attr` bucket (`5.17%` 10-app; `sympy 11.8%`, `docutils 8.0%`, `sqlalchemy 7.3%`, `argparse 6.8%`). | **`~5.17%`** (`Attr`) + JIT-M stalls | **−1.8% to −3.0%** 16-app (`sympy`, `docutils`, `django`, `sqlalchemy`) |
| **3** | **Inline Hot Container Fast Paths in `JIT-M` (`deque.append`, Int `Set.Contains`, `isinstance`, `dict` lookup, `GetItem.Getitem` Inlining) (Cont/Op Wall)** | Avoidable `Cont/Op` is **`16.64%`** — the largest single avoidable C bucket! Surgical high-leverage wins exposed in Iter 11 asm: (a) inline 6-insn `deque.append` (`5.90%` of `mako`, #7 across all 10 apps!); (b) inline int `Set.Contains` (`set_lookkey 2.05%` + `set_contains_borrowed_slow 1.17%` = **`3.22%` of `pprint`**!); (c) inline `isinstance(x, Class|(A,B))` via `tp_mro_inline` (`2.24%` of `sqlglot`!); (d) inline `GetItem.Getitem` (`0 / 123` sites inlined!) + cached-hash `_PyValue_Hash` (`0.34%`, 9/10 apps). | **`~16.64%`** (Avoidable `Cont/Op`) | **−2.5% to −4.0%** 16-app (`mako`, `pprint`, `sqlglot`, `sympy`, `networkx`) |
| **4** | **Deeper Inlining + Inline Fixed-Arity Frame Teardown + Generator Freelist/Inline `GenReturn` (Calls Wall)** | Even after Track 11B's huge `−0.98 pp` `Calls` cut (`12.16%`, `ir_tail_*` `3.41%`), **`78%`** of Python calls are still un-inlined (`22.07%` inlined), `_PyRop_RetireFixed` (`2.32%` `pprint`) + `_PyThreadState_PushFrameUnchecked` (`1.69%` `pprint`) = `4.01%` of `pprint`, `_PyEval_VectorValue` (`1.71%` `sympy`), `_PyRop_CallNative` (`0.37%`, 10/10 apps), and generator C helpers account for `70%+` of `coroutines` (`0.777×`) & `generators` (`0.632×`). Inlining monomorphic `METH_O`/`METH_FASTCALL` C calls, inline fixed-arity frame teardown for `fast_entry`, and a small-generator freelist + inline `GenReturn` attack both suites directly. | **`~12.16%`** (`Calls`) | **−2.0% to −3.5%** 16-app; **−3% to −6%** 29-K (`coroutines`, `generators`, `deltablue`) |
| **5** | **Trace-Policy Short-Trip Early-Refusal (`sqlglot`/`argparse`) + Lazy/Deferred Tier-2 Optimization (`Compile` Wall)** | `Compile` is **`7.78%`** (`sqlglot 16.2%`, `argparse 12.8%`, `sqlalchemy 11.8%`, `django 9.4%`) and **`sqlglot_optimize` (`on/off = 1.052×`)** lost `+1.7%` solely to `16` compiled trace roots (`13` unlinked!). Refusing short-trip loops before trace compilation (raising min hot-loop trip ratio) + trimming `_PyTraceAlloc_Allocate` (`0.39%`, #19) / `mj_dom_build` (`0.40%`, #18) / `_PyRegCfg_Compact` (`0.35%`, #27) recovers `sqlglot` (`−5%`!), `argparse` (`−3%`), and `sqlalchemy` (`−1.4%`). | **`~7.78%`** (`Compile`) | **−1.0% to −1.8%** 16-app (`sqlglot`, `argparse`, `sqlalchemy`, `hexiom`) |
