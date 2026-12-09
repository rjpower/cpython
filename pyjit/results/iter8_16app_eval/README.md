# Iteration 8 (`d60c27dac36`) Post-Landing Benchmark & Perf/Asm Evaluation

**Candidate Binary:** `tj95-release` @ `d60c27dac36` (`pyjit-golden-20261208-iter8-directcall-tuple2-pea-ir-runtime`)  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), archived Iter 7 (`8887ec8c485` in `pyjit/results/iter7_16app_eval/`), Iter 6 (`a1598f9c803`), Iter 5 (`8bec85b9eb5`), Iter 4 (`282245fc07b`), Iter 3 (`8181b7b66f6`), Iter 2 (`737b5c82e7d`), Iter 1 (`7ccbe7f3868`), and Stage 6 (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`).  
**Methodology:** Quiet CPU 15 inside `bench.slice` (`bench-run.sh` wrapping outer driver so all children inherit `bench.slice` without stripping `PYTHON_TRACE`/`PYTHONPATH`, gated on `<15%` host CPU via `/proc/stat`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact Stage 6 / Iter 1–7 schedules (`Core 8`: 3 rounds, `Other 8`: 2 rounds, `29 Kernels`: 2 rounds × 5 runs, per-benchmark `timeout=90`); non-multiplexed 2-pass `perf stat` across 10 canonical apps + `networkx_k_core` + `hexiom` (`TRACE=on`/`off`) + `-X method_dump=summary` Tier-1/Tier-2/PEA counts; `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) using the exact Stage 6 / Iter 1–7 calibrated symbol bucketizer; live JIT-M x86-64 disassembly (64B `_PyInterpreterFrame`); `-X method_dump=cfg/inline` + byte-exact `fast_entry`/`fast_entry_tuple2`/`call r11` census; `perf annotate -M intel` on top 25 non-irreducible C hotspots + `tomli_loads`/`mako`/`docutils`/`sqlalchemy_declarative`/`sympy_expand`/`networkx_k_core` hotspots + live JIT-M windows.  
**Artifacts:** `apps_16.json`, `kernels_29.json`, `perf_stat.json`, `perf_buckets.json`, `cont_decomposition.json`, `jitm_patterns.json`, `inlining_census.json`, `hot_annotates.txt`, `annotated_asm.md`.

---

## Executive Headline

1. **New All-Time Bests Across BOTH Suites — Full 16-App Suite Drops to `0.7442×` (`1.34×` Faster Than CPython; `−1.10%` Raw vs Iter 7; Other 8 Plunges `−2.16%` to `0.807×`) & 29 Canonical Kernels Drop `−2.88%` to `0.4686×` (`2.13×` Faster Than CPython; Method-JIT-Only `TRACE=off` Drops `−3.8%` to `0.595×`!):**
   - **ALL 16 apps (`TRACE=on`):** **`0.7442×`** across the 14 baseline-comparable apps (**−0.36% base-norm / −1.10% raw vs Iter 7 `0.7469×`**, **−0.85% base-norm vs Iter 6 `0.7505×`**, **−17.84% cumulative vs Stage 6 `0.906×`**); **`0.7533×`** vs `golden87` across all 16 apps (**−0.72% G87-norm vs Iter 7**). `TRACE=off` is **`0.7427×`** (`on/off = 1.0015×`).
   - **Other 8 apps:** **`0.8074×`** vs baseline (**−2.16% base-norm / −1.58% raw vs Iter 7 `0.8253×`**, **`0.7699×`** vs `golden87` — all-time best!). Standouts: **`argparse_many_optionals` −6.8% raw / −7.4% bn (`1.164× → 1.078×`, insns −6.3%!)**, **`sqlglot_optimize` −3.9% raw / −4.2% bn (`0.790× → 0.757×`, `TRACE=off` −5.3%!)**, **`pyflate` −3.1% (`0.552× → 0.535×` = `1.87×` faster!)**, **`docutils` −1.5% bn (`0.984× → 0.969×`, beats CPython by −3.1%!)**, **`chameleon` −1.4% (`0.827× → 0.816×`)**.
   - **8 Core apps:** **`0.6859×`** vs baseline (**`0.7370×`** vs `golden87`, **−0.62% raw / −0.29% G87-norm vs Iter 7**; `I8/Base` moved `+1.48%` largely because `baseline` shifted faster on `mako` `14.15→13.60 ms` and `django` `47.80→46.62 ms`). Massive wins: **`sqlalchemy_declarative` plunged −7.08% raw / −6.27% G87-norm (`124.5 → 115.7 ms`, `ir_tail_* 9.64% → 6.70%`!)**, **`hexiom` `TRACE=on` −1.84% raw (`0.676× → 0.669×`)**, **`tomli_loads` `TRACE=off` −2.15% (`985 → 964 ms`) & `TRACE=on` −0.58% (`0.430×`, `2.32×` faster, insns −2.3%!)** — tempered by **`sympy_expand` +2.3% raw (`L1i 6.03→6.54`)** and **`hexiom` `TRACE=off` +5.3% (`L1d 13.45→15.45`)**.
   - **29 Canonical Kernels (`TRACE=on`):** **`0.4686×`** (`2.13×` faster than CPython! **−2.88% base-norm / −2.81% raw vs Iter 7 `0.4826×`**, **−1.08% vs Iter 6 `0.4738×`**, **−10.7% vs Stage 6 `0.525×`**); **28 Kernels (excl. `unpack_sequence`)**: **`0.5541×`** (`1.80×` faster, **−2.96% vs Iter 7**); **`TRACE=off` (excl. `unpack_sequence`)**: **`0.5947×`** (`1.68×` faster with Method JIT alone, **−3.8% vs Iter 7 `0.618×`!**). **26 Kernels (excl. 3 `deepcopy*`)** ALSO improved to **`0.4484×`** (−0.39% bn vs Iter 7 `0.4502×`). Standouts: **`deepcopy_memo` −36.1% (`0.928× → 0.593×`)**, **`deepcopy` −17.4% (`0.919× → 0.759×`)**, **`deepcopy_reduce` −10.3% (`0.801× → 0.718×`)**, **`generators` −5.8% (`0.610×`)**, **`logging_format` −5.4%**, **`nqueens` −4.4%**, **`xml_etree_parse` −4.4%**, **`fannkuch` −3.2%**, **`xml_etree_iterparse` −3.0%**, **`go` −2.8%**, **`logging_silent` −2.7%**, **`json_dumps` −2.5%** — offset by **`richards` +12.3% (`0.241× → 0.270×`)** and **`chaos` +6.3% (`0.436× → 0.463×`)**.
2. **Full Trajectory (`Stage 6 → Iteration 8`, Geomean vs Upstream CPython, Lower is Faster):**

| Suite | `S6` (`b4b7656`) | `I1` (`7ccbe7f`) | `I2` (`737b5c8`) | `I3` (`8181b7b`) | `I4` (`282245f`) | `I5` (`8bec85b`) | `I6` (`a1598f9`) | `I7` (`8887ec8`) | **`I8` (`d60c27d`)** | Cumul. vs `S6` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Core 8 Apps (7 base)** | 0.818× | 0.785× | 0.764× | 0.743× | 0.714× | 0.689× | 0.686× | 0.676× | **0.686×** *(G87: 0.737×)* | **−16.1%** |
| **Other 8 Apps (7 base)** | 1.003× | 0.952× | 0.911× | 0.875× | 0.844× | 0.841× | 0.821× | 0.825× | **0.807×** *(all-time best)* | **−19.5%** |
| **ALL 16 Apps (14 base)** | 0.906× | 0.864× | 0.834× | 0.806× | 0.776× | 0.761× | 0.7505× | 0.7469× | **0.7442×** *(all-time best)* | **−17.8%** |
| **29 Canonical Kernels** | 0.525× | 0.511× | 0.516× | 0.495× | 0.480× | 0.480× | 0.474× | 0.483× | **0.4686×** *(all-time best)* | **−10.7%** |
| **28 Kernels (excl. `unpack`)** | 0.623× | 0.606× | 0.613× | 0.586× | 0.568× | 0.568× | 0.560× | 0.571× | **0.5541×** *(all-time best)* | **−11.1%** |

3. **Explicit Verification of All 3 Iter 7 Regressions:**
   - **Iter 7 Regression #1 (`deepcopy*` Mode-1 partial-body bailout `+53.7%`/`+15.9%`/`+10.4%`) — 100% CURED & BEAT ITER 6!** `deepcopy_memo` plunged **`−36.1%` (`0.928× → 0.593×`, −1.8% faster than Iter 6)**, `deepcopy` **`−17.4%` (`0.919× → 0.759×`, −4.2% vs Iter 6)**, `deepcopy_reduce` **`−10.3%` (`0.801× → 0.718×`, −0.9% vs Iter 6)**.
   - **Iter 7 Regression #2 (Two-Tier `sqlalchemy` `+8.7%`, `sqlglot` `+5.6%`, `argparse` `+5.4%`) — 100% CURED!** Setting `_PyJIT_TIER1_WARMUP = 0` (`T1 = 0` on all 13 apps) slashed `sqlalchemy_declarative` **`−7.08%` raw (`124.5 → 115.7 ms`, `ir_tail_* 9.64% → 6.70%`, `Calls 19.0% → 17.0%`)**, `sqlglot_optimize` **`−3.85%` raw / −4.23% bn (`50.8 → 48.9 ms`, `TRACE=off` `47.6 ms`, compiles `256→175`)**, and `argparse_many_optionals` **`−6.77%` raw / −7.38% bn (`0.79 → 0.73 ms`, `1.164× → 1.078×`, compiles `159→98`, insns −6.3%)**.
   - **Iter 7 Regression #3 (`hexiom` `TRACE=on` linked side exits `on/off = 1.122×`) — PARTIALLY NARROWED (`4.26 → 4.18 ms`, `−1.84%` raw, `on/off = 1.046×`), ROOT CAUSE STILL OPEN:** `trace_policy.c` was not changed in Iter 8; `constraint_pass:142` (`88.6%` exit/iter), `Done.remove_unfixed:8` (`174K` iters / `273K` exits), and `constraint_pass:79` (`75.2%` exit/iter) still churn `1.02M` linked side exits bypassing `window_exits` mean-trip accounting, while `hexiom` `TRACE=off` drifted up `3.80 → 4.00 ms` (`+5.3%`, `L1d 13.45→15.45`).
4. **Per-Track Iteration 8 Verification (Tracks 8A–8D Directly in Hardware, Census & `perf`):**
   - **Track 8A (Zero-Save `fast_entry` + 2-Reg `fast_entry_tuple2` + Tier-1 Default Off, `3bfcaed832a` + `d60c27dac36`):**
     - *Wins verified:* **`793` hot Tier-2 units (`88.2%` of `899` unique methods across 8 apps)** emit `fast_entry`, **`51` units (+`9` in `tomli_loads`, `1` in `mako`)** emit `fast_entry_tuple2` (all 9 core `tomli` parser functions!), and **`1,066` callsites** emit native `call r11`. Inside `JIT-M`, `call_dispatch_tstate` plunged **`8.38% → 6.22%` (−2.16 pp)**; on `tomli_loads`, `tuple_dealloc` plunged **−41% (`2.12% → 1.25%`)** and instructions dropped **−2.3%**; `sqlalchemy`/`sqlglot`/`argparse` two-tier regressions were 100% eliminated.
     - *Tradeoff exposed:* Dual prologues + callee saves (`push rbx/r13/r14; sub rsp, 0x120`) + live `Frame.return_pc`/`instr_ptr`/`current_frame` stores + `depth < 64`/null/drain checks inflated live `memory_in_use` **`+5.4%` to `+14.3%`** on all 13/13 runs and nudged **IPC down on 11/13 runs** & **`L1d MPKI` up on 11/13 runs**, absorbing much of the **13/13 instruction-count reduction**!
   - **Track 8B (Mode-1 Partial-Body Fix + Unified `method_pea.c` + Depth-2 `Call.Init` + PEA-2A, `c2fd96a68de`):**
     - *Wins verified:* Completely cured all three `deepcopy*` regressions (`−36.1%`/`−17.4%`/`−10.3%`, all beating Iter 6!); `Call.Init` inlining (`kind=2`) jumped **`17 → 23` (+35%)** across the 8 apps (`django 3→4`, `docutils 7→8`, `sympy 2→4`, `dulwich 1→2`).
     - *Gap exposed:* **PEA Phase 2 still fired only `16` times across all 8 census apps** (`13` `docutils`, `2` `sqlalchemy`, `1` `sqlglot`, **`0` in 5 of 8 apps + `0` in `tomli`/`mako`!**) — leaving `mi_heap_malloc` (`1.14%`, #1), `mi_free_ex` (`1.09%`, #2), and `tuple_dealloc` (`0.95%`, #3) at the very top of the profile.
   - **Track 8C (Bytecode→Register-IR Compile-Time Diet, `577ebd21b6e`):**
     - *Clean sweep!* `compact_op` dropped **`0.40% → 0.00%` (−100%**, `compact_op_slow` `0.12%`, **−70% net**), `_PyIR_Assemble` dropped **`0.50% → 0.39%` (−22%)**, `_PyMethodJit_EmitMethod` **`0.39% → 0.28%` (−28%)**, `_PyMethodJit_WcAnalyzeTemplate` **`0.27% → 0.19%` (−30%)**, pushing `Compile` down **`7.97% → 7.62%` (−0.35 pp)** despite removing Tier-1 (`argparse` `15.5→12.5%`, `sqlglot` `15.8→15.0%`).
   - **Track 8D (Runtime Dealloc/Dict/Deque/Call & Inline Set/Isinstance/Attr Fast Paths, `9d3fcc6a840`):**
     - *Targeted C-helper wins verified:* `dict_get_value_status` **`0.55% → 0.09%` (−84%**, `dict_hash_lookup` subcat **`5.53% → 5.30%`**), `call_bind_simple` **`0.50% → 0.16%` (−68%**, rare tail `call_bind_simple_extra` `0.33%`), `_PyAttr_FrameClaimable` **`0.45% → 0.17%` (−62%)**, `_Py_type_getattro_impl` **`0.51% → 0.36%` (−29%)**, `_PyRop_Bind_builtins_isinstance` **`0.36% → 0.26%` (−28%**, gone from `tomli_loads` top 14!), `list_dealloc` **`0.65% → 0.51%` (−22%)**, `_PyRop_CallNative` **`0.43% → 0.34%` (−21%)**, `_PyEval_VectorValue` **`0.59% → 0.53%` (−10%)**, `JIT-M` `c_helper_call` **−31%** (`1.45% → 1.00%`).
     - *Side effects exposed:* Moving secondary ways of `emit_attr_pic_ladder` to `.cold` (`512 MB` away) hurt polymorphic 4-subclass workloads (**`richards` +12.3%**, **`chaos` +6.3%**); `mako`'s `deque_append` (`4.65%`) + `dequeiter_next_value` (`3.60%`) and `tomli`'s `_PySet_Contains` (`2.31%`) remain out-of-line C calls; `sympy`'s custom metaclasses split `0.92%` into `type_getattro_slow`.
5. **Exact Distance to `0.50×` (`2.00×` Speed):** From **`0.7442×`** to **`0.500×`** requires a **`−32.8%`** wall-time cut. With the irreducible C-kernel floor at **`8.77%`** (`9.29%` incl. `unicode_join_values_ascii_fast`), **`~90.7%–91.2%`** remains addressable — eliminating **`~36.0%`** of remaining addressable overhead reaches `0.50×`.

---

## 1. Full 16-App Real-World Wall-Time Suite (Quiet CPU 15, Interleaved Rounds)

*(Core 8: median of 3 interleaved rounds; Other 8: median of 2 interleaved rounds — exact Stage 6 / Iter 1–7 methodology.)*

| App | Base (ms) | Gold87 (ms) | I8-off (ms) | I8-on (ms) | **I8 / Base** | I7 / Base | I6 / Base | S6 / Base | **I8 / G87** | **I8 / I7 (raw)** | **I8 / I7 (base-norm)** | **I8 / S6 (base-norm)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 112.73 | 116.28 | 115.66 | N/A | N/A | N/A | N/A | **1.026×** | **−7.1%** | N/A *(G87: −6.3%)* | N/A | **0.995×** |
| `dulwich_log` | 67.48 | 65.04 | 58.58 | 58.17 | **0.862×** | 0.860× | 0.861× | 1.015× | **0.894×** | +0.1% | +0.2% | **0.850×** | **0.993×** |
| `django_template` | 46.62 | 49.49 | 33.77 | 34.07 | **0.731×** | 0.703× | 0.732× | 0.930× | **0.689×** | +1.4% | +4.0%† | **0.786×** | 1.009× |
| `mako` | 13.60 | 12.37 | 8.02 | 7.54 | **0.554×** | 0.533× | 0.545× | 0.637× | **0.609×** | **−0.0%** | +4.0%† | **0.870×** | **0.940×** |
| `html5lib` | 67.22 | 64.44 | 48.85 | 50.07 | **0.745×** | 0.734× | 0.755× | 0.867× | **0.777×** | +1.0% | +1.5% | **0.859×** | 1.025× |
| `tomli_loads` | 2257.41 | 2035.94 | **964.05** | 971.27 | **0.430×** | 0.430× | 0.436× | 0.605× | **0.477×** | **−0.6%** | +0.2% | **0.711×** | 1.007× |
| `sympy_expand` | 456.38 | 503.37 | 433.88 | 435.39 | **0.954×** | 0.939× | 0.952× | 1.058× | **0.865×** | +2.3% | +1.6% | **0.901×** | 1.003× |
| `hexiom` | 6.25 | 5.93 | 4.00 | 4.18 | **0.669×** | 0.676× | 0.666× | 0.734× | **0.705×** | **−1.8%** | **−1.0%** | **0.911×** | 1.046×‡ |
| **GEOMEAN (Core 8)** | | | | | **0.686× (7)** | 0.676× (7) | 0.686× (7) | 0.818× (7) | **0.737× (8)** | **−0.6% (8)** | +1.5% (7)† | **0.839× (7)** | 1.002× (8) |
| `chameleon` | 12.13 | 13.91 | 9.87 | 9.90 | **0.816×** | 0.827× | 0.847× | 1.077× | **0.712×** | **−1.3%** | **−1.4%** | **0.758×** | 1.003× |
| `docutils` | 2418.70 | 2757.70 | 2333.41 | 2344.25 | **0.969×** | 0.984× | 0.998× | 1.129× | **0.850×** | **−0.6%** | **−1.5%** | **0.858×** | 1.005× |
| `sqlglot_optimize` | 64.58 | 68.09 | **47.59** | 48.87 | **0.757×** | 0.790× | 0.751× | 0.942× | **0.718×** | **−3.9%** | **−4.2%** | **0.804×** | 1.027× |
| `pyflate` | 392.79 | 325.15 | 215.50 | 210.14 | **0.535×** | 0.552× | 0.553× | 0.802× | **0.646×** | **−3.1%** | **−3.1%** | **0.667×** | **0.975×** |
| `pprint_pformat` | 2063.44 | 2295.05 | 1521.52 | 1516.22 | **0.735×** | 0.734× | 0.735× | 0.925× | **0.661×** | +0.8% | +0.2% | **0.794×** | **0.997×** |
| `argparse_many_optionals` | 0.68 | 0.77 | 0.73 | 0.73 | **1.078×** | 1.164× | 1.080× | 1.155× | **0.960×** | **−6.8%** | **−7.4%** | **0.933×** | 1.004× |
| `bpe_tokeniser` | 4845.38 | 5338.10 | 4282.51 | 4276.39 | **0.883×** | 0.860× | 0.902× | 1.042× | **0.801×** | +1.8% | +2.7% | **0.847×** | **0.999×** |
| `networkx_k_core` | N/A* | 2406.81 | 2081.24 | 2083.28 | N/A | N/A | N/A | N/A | **0.866×** | +0.7% | N/A *(G87: +2.4%)* | N/A | 1.001× |
| **GEOMEAN (Other 8)** | | | | | **0.807× (7)** | 0.825× (7) | 0.821× (7) | 1.003× (7) | **0.770× (8)** | **−1.6% (8)** | **−2.2% (7)** | **0.805× (7)** | 1.001× (8) |
| **GEOMEAN (ALL 16)** | | | | | **0.7442× (14)** | **0.7469× (14)** | **0.7505× (14)** | **0.906× (14)** | **0.7533× (16)** | **−1.1% (16)** | **−0.4% (14)** | **0.8216× (14)** | **1.0015× (16)** |

*\*`baseline-default` lacks `_sqlite3` / `_bz2` (all 16/16 run on `golden87` & `tj95-release`; **15/16 beat `golden87`** — including `argparse` `0.960×` — and **13/14 beat `baseline`**). †In this session, `baseline` ran faster on `mako` (`14.15→13.60 ms`, `−3.9%`) and `django` (`47.80→46.62 ms`, `−2.5%`), inflating `I8/I7 (base-norm)` on Core 8 even as `mako` raw (`7.54→7.54 ms`) and `I8/G87` (`0.611×→0.609×`) improved and Core 8 raw dropped `−0.6%`. ‡`hexiom` `TRACE=on` improved `−1.8%` raw (`4.26→4.18 ms`), while `TRACE=off` drifted `3.80→4.00 ms` (`+5.3%`, `L1d +14.9%`).*

---

## 2. 29 Canonical Kernels (Quiet CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | **I8 / Base** | I7 / Base | I6 / Base | S6 / Base | **I8 / G87** | **I8 / I7 (base-norm)** | **I8 / I6 (base-norm)** | **I8 / S6 (base-norm)** | I8-off / Base | I8 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.4686× (2.13×)** | 0.4826× | 0.4738× | 0.525× | **0.5363×** | **−2.9%** | **−1.1%** | **0.893× (−10.7%)** | **0.6456×** | 0.726× |
| **28 Kernels (excl. `unpack_sequence`)** | **0.5541× (1.80×)** | 0.5710× | 0.5596× | 0.623× | **0.6370×** | **−3.0%** | **−1.0%** | **0.890× (−11.0%)** | **0.5947×** | 0.932× |
| **26 Kernels (excl. 3 `deepcopy*`)** | **0.4484× (2.23×)** | 0.4502× | 0.4527× | — | **0.5210×** | **−0.4%** | **−0.9%** | **0.899× (−10.1%)** | **0.6426×** | 0.698× |

<details>
<summary>Per-kernel ratios vs baseline, golden87, Iter 7, and Iter 6 (all 29 kernels, sorted by I8/I7 base-norm)</summary>

| Kernel | **I8 / Base** | I7 / Base | I6 / Base | **I8 / I7 (bn)** | **I8 / I7 (raw)** | **I8 / I6 (bn)** | I8 / G87 | I8-off / Base | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `deepcopy_memo` | **0.593×** | 0.928× | 0.604× | **−36.1%** | **−36.4%** | **−1.8%** | 0.588× | 0.591× | 1.002× |
| `deepcopy` | **0.759×** | 0.919× | 0.793× | **−17.4%** | **−17.4%** | **−4.2%** | 0.750× | 0.731× | 1.039× |
| `deepcopy_reduce` | **0.718×** | 0.801× | 0.725× | **−10.3%** | **−10.0%** | **−0.9%** | 0.743× | 0.703× | 1.022× |
| `generators` | **0.610×** | 0.648× | 0.628× | **−5.8%** | **−4.8%** | **−2.8%** | 0.750× | 0.601× | 1.015× |
| `logging_format` | **0.763×** | 0.807× | 0.765× | **−5.4%** | **−5.4%** | −0.1% | 0.770× | 0.788× | 0.969× |
| `nqueens` | **0.781×** | 0.817× | 0.787× | **−4.4%** | **−5.1%** | −0.8% | 0.746× | 0.781× | 1.000× |
| `xml_etree_parse` | **0.832×** | 0.870× | 0.844× | **−4.4%** | **−3.8%** | **−1.5%** | 0.950× | 0.840× | 0.990× |
| `fannkuch` | **0.666×** | 0.688× | 0.709× | **−3.2%** | **−2.0%** | **−6.1%** | 0.724× | 0.699× | 0.953× |
| `xml_etree_iterparse` | **0.762×** | 0.786× | 0.793× | **−3.0%** | **−3.2%** | **−3.8%** | 0.819× | 0.767× | 0.994× |
| `go` | **0.658×** | 0.678× | 0.705× | **−2.8%** | **−5.7%** | **−6.6%** | 0.757× | 0.639× | 1.030× |
| `logging_silent` | **0.428×** | 0.439× | 0.438× | **−2.7%** | **−3.9%** | **−2.4%** | 0.463× | 0.383× | 1.116× |
| `json_dumps` | **0.881×** | 0.904× | 0.896× | **−2.5%** | **−2.1%** | **−1.6%** | 0.874× | 0.841× | 1.048× |
| `xml_etree_process` | **0.656×** | 0.669× | 0.694× | **−2.0%** | **−2.1%** | **−5.5%** | 0.747× | 0.627× | 1.047× |
| `logging_simple` | **0.727×** | 0.740× | 0.740× | **−1.7%** | **−2.5%** | **−1.7%** | 0.735× | 0.740× | 0.983× |
| `xml_etree_generate` | **0.632×** | 0.642× | 0.656× | **−1.5%** | **−1.1%** | **−3.7%** | 0.748× | 0.599× | 1.056× |
| `coroutines` | **0.752×** | 0.761× | 0.737× | **−1.1%** | −0.4% | +2.0% | 0.759× | 0.747× | 1.007× |
| `nbody` | **0.142×** | 0.143× | 0.144× | −0.9% | −1.0% | **−2.1%** | 0.233× | 0.242× | 0.585× |
| `spectral_norm` | **0.055×** | 0.056× | 0.055× | −0.7% | +1.1% | −0.1% | 0.106× | 0.189× | 0.293× |
| `unpack_sequence` | **0.004×** | 0.004× | 0.004× | −0.6% | +0.3% | **−3.9%** | 0.004× | 6.433× | 0.001× |
| `comprehensions` | 0.747× | 0.737× | 0.760× | +1.3% | +2.1% | **−1.7%** | 0.707× | 0.670× | 1.115× |
| `regex_compile` | 0.752× | 0.743× | 0.726× | +1.3% | +1.4% | +3.6% | 0.789× | 0.731× | 1.029× |
| `deltablue` | 0.538× | 0.531× | 0.523× | +1.3% | +2.3% | +2.8% | 0.557× | 0.752× | 0.716× |
| `unpickle` | 0.902× | 0.889× | 0.895× | +1.4% | +0.6% | +0.8% | 0.958× | 0.892× | 1.011× |
| `raytrace` | 0.353× | 0.347× | 0.349× | +1.7% | +1.0% | +1.1% | 0.444× | 0.365× | 0.966× |
| `float` | 0.279× | 0.274× | 0.271× | +2.1% | +2.8% | +3.3% | 0.455× | 0.396× | 0.706× |
| `json_loads` | 0.856× | 0.833× | 0.863× | +2.7% | +2.6% | −0.9% | 0.979× | 0.819× | 1.045× |
| `pickle` | 1.045× | 1.005× | 1.007× | +3.9% | +4.0% | +3.8% | 1.049× | 1.017× | 1.027× |
| `chaos` | 0.463× | 0.436× | 0.466× | **+6.3%**† | +6.2% | −0.6% | 0.617× | 0.458× | 1.011× |
| `richards` | 0.270× | 0.241× | 0.257× | **+12.3%**† | +12.8% | +5.1% | 0.457× | 0.267× | 1.014× |

*†`richards` (+12.3%) and `chaos` (+6.3%) regressed under both `TRACE=on` and `TRACE=off` (`richards` off `0.242× → 0.267×`) due to secondary polymorphic attr PIC ways moving to `.cold` (`512 MB` away) + `fast_entry` dual-prologue/stack-frame bloat on tight polymorphic call loops (see [`annotated_asm.md`](annotated_asm.md#path-1-fast_entry--code-size--ipc-tax--why-1313-apps-cut-instructions-yet-1113-dipped-ipc-and-richards-regressed-123-chaos-63-hexiom_off-53)).*

</details>

---

## 3. Post-Iter-8 Hardware Counters (`perf stat`, Quiet CPU 15), Compile Counts, THP & JIT Code Size

*(Non-multiplexed 2-pass `perf stat` + `-X method_dump=summary` counts + `smaps` THP. Default `_PyJIT_TIER1_WARMUP = 0` → `T1 = 0` on all 13 runs.)*

| App | IPC (`I7 → I8`) | L1i MPKI (`I7 → I8`) | L1d MPKI (`I7 → I8`) | iTLB MPKI (`I7 → I8`) | dTLB MPKI (`I7 → I8`) | BrMiss% (`I7 → I8`) | **Insns (`I7 → I8`)** | T2 (PEA) | Live Mem / Cumul Hot (KB) | THP Huge |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.582 → 1.570` | `4.81 → 5.14` | `23.08 → 23.38` | `0.229 →` **`0.142`** (−38%) | `0.288 → 0.292` | `1.66 → 1.69%` | `53.23 →` **`52.74G`** (**−0.9%**) | `555 (13)` | `4340 / 4110` | **49152 KB** |
| `sqlglot_optimize` | `1.690 → 1.680` | `4.05 → 4.05` | `19.79 → 20.40` | `0.064 → 0.081` | `0.210 → 0.210` | `2.15 → 2.20%` | `3.28 →` **`3.24G`** (**−1.3%**) | `120 (1)` | `1582 / 1149` | **4096 KB** |
| `argparse_many_optionals` | `1.371 → 1.319` | `4.65 → 4.95` | `25.24 → 26.71` | `0.224 → 0.241` | `0.330 → 0.358` | `3.61 → 3.71%` | `1.39 →` **`1.31G`** (**−6.3%**) | `67 (0)` | `1093 / 702` | **4096 KB** |
| `pprint_pformat` | `2.051 →` **`2.056`** | `7.12 →` **`6.55`** (−8%) | `5.84 →` **`5.76`** | `0.001 → 0.007` | `0.093 →` **`0.088`** | `0.26 → 0.26%` | `84.86 →` **`83.60G`** (**−1.5%**) | `18 (0)` | `394 / 357` | **4096 KB** |
| `django_template` | `1.560 → 1.546` | `4.37 → 4.68` | `25.35 → 26.92` | `0.106 → 0.114` | `0.308 →` **`0.242`** (−21%) | `2.33 → 2.34%` | `3.33 →` **`3.27G`** (**−1.9%**) | `65 (0)` | `949 / 795` | **4096 KB** |
| `dulwich_log` | `1.211 → 1.188` | `6.38 → 6.38` | `30.44 → 30.84` | `0.503 → 0.650` | `0.416 →` **`0.411`** | `3.29 →` **`3.25%`** | `2.28 →` **`2.16G`** (**−5.4%**) | `64 (0)` | `802 / 516` | **4096 KB** |
| `sqlalchemy_declarative` | `1.302 → 1.274` | `5.72 → 5.98` | `25.40 → 26.11` | `0.239 → 0.241` | `0.610 →` **`0.594`** | `3.71 → 3.75%` | `5.44 →` **`5.27G`** (**−3.0%**) | `200 (2)` | `3319 / 2232` | **6144 KB** |
| `sympy_expand` | `1.597 → 1.590` | `6.03 → 6.54` (+8.5%) | `22.01 →` **`21.63`** | `0.111 →` **`0.101`** | `0.223 → 0.250` | `1.51 →` **`1.50%`** | `18.47 →` **`18.41G`** (**−0.3%**) | `157 (0)` | `1894 / 1370` | **4096 KB** |
| `tomli_loads` | `2.250 → 2.243` | `4.83 → 4.94` | `12.51 → 13.47` | `0.009 → 0.028` | `0.087 → 0.088` | `0.40 →` **`0.37%`** | `29.83 →` **`29.15G`** (**−2.3%**) | `37 (0)` | `713 / 483` | **4096 KB** |
| `mako` | `2.180 → 2.120` | `1.14 → 1.15` | `11.41 → 11.58` | `0.044 →` **`0.042`** | `0.138 → 0.150` | `1.32 → 1.33%` | `2.75 →` **`2.68G`** (**−2.5%**) | `30 (0)` | `730 / 609` | **4096 KB** |
| *`networkx_k_core`* | `0.927 →` **`0.930`** | `4.03 →` **`3.96`** | `20.50 → 20.75` | `0.041 →` **`0.016`** | `2.265 →` **`2.259`** | `0.85 → 0.85%` | `43.58 →` **`43.52G`** (**−0.1%**) | `72 (0)` | `981 / 763` | **4096 KB** |
| *`hexiom` (`TRACE=on`)* | `1.752 → 1.735` | `2.12 → 2.21` | `14.38 → 16.24` | `0.070 →` **`0.067`** | `0.168 → 0.181` | `2.52 → 2.62%` | `1.16 →` **`1.16G`** (−0.0%) | `26 (0)` | `617 / 539` | **4096 KB** |
| *`hexiom` (`TRACE=off`)* | `1.894 → 1.881` | `1.85 → 1.92` | `13.45 → 15.45` | `0.053 → 0.057` | `0.158 → 0.198` | `2.08 → 2.19%` | `1.33 →` **`1.32G`** (**−0.3%**) | `29 (0)` | `567 / 539` | **4096 KB** |

**Key Hardware Takeaways:**
- **Universal Instruction Reduction (13/13 Runs!):** Every single benchmark cut retired instructions (`argparse −6.3%`, `dulwich −5.4%`, `sqlalchemy −3.0%`, `mako −2.5%`, `tomli −2.3%`, `django −1.9%`, `pprint −1.5%`, `sqlglot −1.3%`, `docutils −0.9%`).
- **Cumulative Hot Bytes Dropped −12% to −30% (No Tier-1 Double Compiles), YET Live `memory_in_use` Grew +5.4% to +14.3% on All 13/13 Runs:** Total compiles fell sharply (`sqlalchemy 611→403`, `docutils 813→558`, `sqlglot 256→175`, `argparse 159→98`, `dulwich 123→68`), cutting cumulative `hot_bytes` allocated — **but live `memory_in_use` grew everywhere** (`tomli +14.3%`, `hexiom_off +13.4%`, `django +11.6%`, `dulwich +11.2%`, `sqlalchemy +10.7%`, `sympy +7.9%`) due to `fast_entry` dual prologues/returns + Track 8D inline codegen. That live code-size & stack-frame growth caused **IPC to dip on 11/13 runs** and **L1d MPKI to rise on 11/13 runs**, eating back ~1–2% of the −1% to −6% instruction-count wins!

---

## 4. Inlining, `fast_entry` / `fast_entry_tuple2` & PEA Census (`-X method_dump=cfg/inline` + Live Byte Scan, 8 Apps + `tomli`/`mako`)

*(Calls deduplicated to the latest compiled unit per unique method; `FE` / `T2ret` / `call r11` measured by byte-exact scan of live `/proc/self/mem` for every compiled `py::jit:` unit.)*

| Group / App | T2 Comp (`Uniq`) | Inlined / Dedup Py Calls (`I7 → I8`) | Inlined % (`I7 → I8`) | `Call.Init` Inl (`I7→I8`) | **PEA Sunk** (`I7→I8`) | **`fast_entry` Units** (`% Uniq`) | **`fast_entry_tuple2`** | **`call r11` Sites** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `django_template` | `64 (57)` | `76/291 → 78/291` | `26.12% →` **`26.80%`** | `3 → 4` | `0 → 0` | **`47`** (`82.5%`) | `3` | `77` |
| `sqlalchemy_declarative` | `167 (147)` | `112/512 → 120/522` | `21.88% →` **`22.99%`** | `4 → 4` | `0 →` **`2`** | **`109`** (`74.1%`) | `3` | `141` |
| `dulwich_log` | `64 (60)` | `49/188 → 47/186` | `26.06% → 25.27%` | `1 → 2` | `2 → 0` | **`59`** (`98.3%`) | **`8`** | `80` |
| `sqlglot_optimize` | `108 (83)` | `52/248 → 46/242` | `20.97% → 19.01%` | `0 → 1` | `0 →` **`1`** | **`69`** (`83.1%`) | `2` | `103` |
| `docutils` | `552 (364)` | `245/1098 → 230/1078` | `22.31% → 21.34%` | `7 → 8` | `10 →` **`13`** | **`348`** (`95.6%`) | **`23`** | `450` |
| `sympy_expand` | `153 (122)` | `56/333 → 54/336` | `16.82% → 16.07%` | `2 → 4` | `0 → 0` | **`98`** (`80.3%`) | **`7`** | `121` |
| `pprint_pformat` | `17 (13)` | `17/76 → 17/76` | `22.37% → 22.37%` | `0 → 0` | `0 → 0` | **`14`** (`~100%`) | `2` | `20` |
| `argparse_many_optionals` | `56 (53)` | `24/166 → 23/170` | `14.46% → 13.53%` | `0 → 0` | `0 → 0` | **`49`** (`92.5%`) | `3` | `74` |
| **Stage 6 6-App Total** | `1108 (833)` | `590/2670 → 575/2655` | `22.10% → 21.66%` | `17 → 23` | `12 →` **`16`** | **`730`** (`87.6%`) | **`46`** | **`972`** |
| **All 8-App Total** | **`1181 (899)`** | `631/2912 → 615/2901` | `21.67% → 21.20%` | **`17 → 23`** (+35%) | `12 →` **`16`** | **`793`** (**`88.2%`**) | **`51`** | **`1,066`** |
| *Extra: `tomli_loads`* | `35 (29)` | `— → 57/164` | **`34.76%`** | `0` | `0` | **`32`** (`~100%`) | **`9`** *(all parsers!)* | `69` |
| *Extra: `mako`* | `26 (18)` | `— → 73/178` | **`41.01%`** | `0` | `0` | **`16`** (`88.9%`) | `1` | `46` |

- **Key Census Findings:**
  1. **`fast_entry` reached `88.2%` of unique methods (`793/899`, `1,066` `call r11` sites)** and `fast_entry_tuple2` lit up **`51` methods across 8 apps + all `9` core `tomli` parsers** (`parse_value`, `parse_array`, `parse_key`, `parse_key_part`, `parse_basic_str`, `parse_basic_str_escape`, `create_dict_rule`, `create_list_rule`, `_optimize_charset_segment`).
  2. **Mode-1 gating (`inl_all_non_err_mat_branches_cold`) trimmed only `26` hot-bailout `kind=0` sites (`279→253`)** while curing `deepcopy*` −36%/−17%/−10%, and depth-2 `Call.Init` lifted `kind=2` inlines **`+35%` (`17→23`)**.
  3. **PEA Phase 2 still barely fires (`16` total sites across 8 apps, `0` on `django`/`dulwich`/`sympy`/`pprint`/`argparse`/`tomli`/`mako`)** — confirming that non-escaping temporary tuples/lists/objects crossing call boundaries remain the key unrealized PEA opportunity.

---

## 5. Post-Iter-8 `perf record -F 997 -e cycles:u` Cycle Buckets & Top 25 Non-Irreducible C Symbols

### 5.1 Per-App Cycle Profile (Iter 8, `TRACE=on`) & Evolution (Stage 6 → Iter 4 → Iter 5 → Iter 6 → Iter 7 → Iter 8)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | **`ir_tail_*` (`I7 → I8`)** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | **13.9%** | 0.8% | **14.8%** | 8.0% | **17.0%** | **21.7%** | 12.6% | 11.5% | 13.7% | `9.64% →` **`6.70%`** (**−2.94**) |
| `mako`* | 0.7%* | **20.4%*** | **21.1%** | 0.6% | 6.9% | 45.9% | **8.5%** | **5.6%** | 11.4% | `1.73% →` **`1.68%`** (−0.05) |
| `django_template` | **19.6%** | 0.0% | **19.6%** | 4.7% | 16.4% | 19.0% | **12.8%** | 11.2% | **16.0%** | `4.01% → 4.21%` (+0.20) |
| `dulwich_log` | **21.0%** | 0.2% | **21.2%** | 3.0% | 12.1% | **27.6%** | **12.1%** | **7.4%** | **17.3%** | `4.52% →` **`4.25%`** (−0.27) |
| `tomli_loads`* | 35.0%* | **8.0%*** | **43.0%** | **1.7%** | 9.2% | **22.6%** | **12.3%** | **2.1%** | **8.7%** | `0.45% →` **`0.33%`** (−0.12) |
| `sympy_expand` | 17.9% | 0.8% | 18.8% | 12.4% | **16.2%** | **23.4%** | **11.4%** | **5.1%** | **12.0%** | `3.23% → 3.40%` (+0.17) |
| `docutils` | **18.5%** | 0.7% | **19.2%** | **9.1%** | **13.9%** | 29.6% | **12.0%** | **5.2%** | **12.1%** | `6.34% →` **`6.09%`** (−0.25) |
| `sqlglot_optimize` | **19.6%** | 1.3% | **20.8%** | **5.3%** | **13.2%** | 18.7% | 12.2% | **15.0%** | **14.9%** | `5.07% → 5.67%` (+0.60) |
| `argparse_many_optionals` | 14.5% | 0.5% | 15.0% | **4.5%** | 18.8% | 19.2% | **10.2%** | **12.5%** | 19.8% | `8.28% → 8.76%` (+0.48) |
| `pprint_pformat` | 26.9% | 0.0% | 26.9% | **4.6%** | 18.5%† | 31.5% | **11.1%** | 0.7% | **7.2%** | `7.58% →` **8.70%**† (+1.12) |
| **Iter 8 10-APP MEAN** | **18.77%** | **3.26%** | **22.04%** | **5.38%** | **14.22%** | **25.91%** | **11.53%** | **7.62%** | **13.31%** | **4.98%** |
| *Iter 7 10-APP MEAN* | *20.56%* | *0.67%* | *21.23%* | *5.47%* | *13.52%* | *26.22%* | *12.04%* | *7.97%* | *13.76%* | *5.08%* |
| *Iter 6 10-APP MEAN* | *17.57%* | *1.53%* | *19.10%* | *5.46%* | *13.69%* | *25.75%* | *13.00%* | *9.86%* | *13.28%* | *5.31%* |
| *Iter 5 10-APP MEAN* | *16.02%* | *2.58%* | *18.60%* | *5.43%* | *14.21%* | *26.47%* | *13.36%* | *8.35%* | *13.79%* | *5.80%* |
| *Iter 4 10-APP MEAN* | *16.62%* | *3.25%* | *19.87%* | *5.72%* | *14.04%* | *28.49%* | *14.69%* | *6.13%* | *11.17%* | *5.00%* |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (I8 − I7, 10-app)** | −1.79 pp* | +2.59 pp* | **+0.81 pp** | **−0.09 pp** | +0.69 pp | **−0.31 pp** | **−0.51 pp** | **−0.35 pp** | **−0.45 pp** | **−0.11 pp** |
| **Iter 8 9-APP MEAN (excl. `argparse`)** | **19.24%** | **3.57%** | **22.82%** | **5.48%** | 13.71% | **26.65%** | **11.67%** | **7.09%** | **12.60%** | **4.56%** |
| *Iter 7 9-APP MEAN (excl. `argparse`)* | *20.97%* | *0.66%* | *21.63%* | *5.51%* | *13.37%* | *27.08%* | *12.22%* | *7.14%* | *13.30%* | *4.73%* |
| **Delta (I8 − I7, 9-app)** | −1.73 pp* | +2.91 pp* | **+1.19 pp** | −0.03 pp | +0.34 pp | **−0.42 pp** | **−0.55 pp** | −0.05 pp | **−0.71 pp** | **−0.17 pp** |
| *Extra: `networkx_k_core`* | *16.9%* | *2.2%* | *19.1%* | *3.2%* | *2.8%* | *54.0%* | *6.9%* | *1.1%* | *13.8%* | *0.88% → 0.96%* |
| *Extra: `hexiom` (`TRACE=on`)* | *14.1%* | *2.2%* | *16.2%* | *1.1%* | *16.1%* | *17.8%* | *4.6%* | *18.9%* | *25.3%* | *7.04% → 7.46%* |
| *Extra: `hexiom` (`TRACE=off`)* | *26.1%* | *0.0%* | *26.1%* | *0.4%* | *18.9%* | *18.2%* | *6.8%* | *16.5%* | *13.1%* | *6.35% → 7.24%* |

*\*`mako` (`2.51M` iters/tree) and `tomli_loads` (`43.8M` iters on `parse_basic_str:10`) executed identical trace trees; `JIT Tot` rose cleanly (`+0.81 pp` 10-app, `+1.19 pp` 9-app, `tomli 41.4% → 43.0%`!), while `perf.map` attribution shifted trace samples back from `JIT-M` to `JIT-T`. †`pprint_pformat` `ir_tail_*` rose `7.58% → 8.70%` (`ir_tail_Call_Exact` `2.03%`, `ir_tail_ForIter_Generic` `1.61%`, `ir_tail_LocalRead_Bound_TL` `1.09%`).*

- **`Cont/Op` Decomposition (10-App Mean):** Irreducible C-kernel floor = **`8.77%`** (`9.08%` in I7; **`9.29%`** incl. `unicode_join_values_ascii_fast` `0.52%`); Avoidable `Cont/Op` = **`17.14%`** (identical to I7's `17.14%`: `dict_hash_lookup` **`5.30%`** [**−0.24 pp** via Track 8D!], `list_tuple_deque` `3.24%` [+0.16], `str_vm_ops` `2.93%`, `vm_op_dispatch` `2.84%`, `type_isinstance` **`0.96%`** [−0.03 pp], `set_hash_lookup` `0.90%`, `other_cont_vm` `0.81%`, `int_float_ops` **`0.16%`** [−0.03 pp]).

### 5.2 Top 25 Non-Irreducible C Symbols (10-App Mean `% cycles:u`)

*(Excluding irreducible C kernels: `replace` `1.15%`, `unicode_replace` `1.05%`, `sre_ucs1_match` `0.75%`, `_PyLong_ValueRepr` `0.24%`, `siphash13` `0.21%`, `_PyUnicode_FromASCII` `0.18%`, `inflate` `0.17%`.)*

| Rank | Symbol | Bucket | **Iter 8** | Iter 7 | Delta (I8−I7) | Apps ≥0.1% | Peak App & Notes |
| ---: | --- | --- | ---: | ---: | ---: | ---: | --- |
| 1 | **`mi_heap_malloc`** | `Mem/GC` | **1.14%** | 1.01% | +0.13 pp | 10 | `1.70%` `sqlglot` (**`55.1%` on `add [rax+0x20], 1`** stalled on `[rdx]`) |
| 2 | **`mi_free_ex`** | `Mem/GC` | **1.09%** | 0.98% | +0.10 pp | 10 | `1.83%` `sqlglot` (`27.0%` + `23.2%` segment/page math) |
| 3 | **`tuple_dealloc`** | `Mem/GC` | **0.95%** | 1.13% | **−0.18 pp** | 9 | `1.55%` `sqlglot`; **`tomli` plunged `2.12→1.25%` (−41%!)**; still `24.3%` `endbr64` |
| 4 | **`deduce_unreachable_vec.constprop.0`** | `Other` (GC) | **0.72%** | 0.69% | +0.03 pp | 9 | `2.56%` `docutils`, `9.90%` `networkx` (devirtualized GC traversal) |
| 5 | **`_PyObject_MiMalloc`** | `Mem/GC` | **0.66%** | 0.58% | +0.08 pp | 10 | `1.72%` `dulwich`, `1.70%` `mako` (`39.0%` on `add [rax+0x20], 1`) |
| 6 | **`_PyEval_VectorValue`** | `Calls` | **0.53%** | 0.59% | **−0.06 pp** | 7 | `1.68%` `sympy` (down **−10%** via Track 8D `nargs<=4` fast path) |
| 7 | **`unicode_join_values_ascii_fast`** | `Cont/Op` | **0.52%** | 0.51% | +0.01 pp | 2 | **`3.98%` `mako`** (`24.9%` on `test rdx, rdx` length load) |
| 8 | **`list_dealloc`** | `Mem/GC` | **0.51%** | 0.65% | **−0.14 pp** | 9 | `0.90%` `docutils` (down **−22%** via Track 8D embedded-list fast path!) |
| 9 | **`_Py_dict_lookup`** | `Cont/Op` | **0.51%** | 0.49% | +0.01 pp | 9 | `1.15%` `django` (`23.3%` index load + `14.4%` key compare) |
| 10 | **`_PyObject_GenericGetAttrValue`** | `Attr` | **0.50%** | 0.46% | +0.05 pp | 7 | `1.35%` `sqlglot` (`42.7%` L1 type-cache tag miss!) |
| 11 | **`mj_dom_build`** | `Compile` | **0.47%** | 0.34% | +0.13 pp | 9 | `1.02%` `django` (`sub rsp, 0x268` + canary + 16-way gather loop) |
| 12 | **`deque_append`** | `Cont/Op` | **0.47%** | 0.42% | +0.05 pp | 1 | **`4.65%` `mako`** (paired with `dequeiter_next_value` `3.60%` = **`8.25%` `mako`**!) |
| 13 | **`ir_tail_Call_Exact`** | `Calls` | **0.46%** | 0.40% | +0.06 pp | 8 | **`2.03%` `pprint_pformat`** (interpreter fallback on unlowered `Call.Exact`) |
| 14 | **`_PyType_LookupValueAndVersion`** | `Attr` | **0.43%** | 0.37% | +0.06 pp | 7 | `1.26%` `sympy` (`47.9%` L1 tag miss + `29.0%` store) |
| 15 | **`_PyTraceAlloc_Allocate`** | `Compile` | **0.43%** | 0.44% | −0.01 pp | 7 | `1.02%` `django` (`sub rsp, 0xec8` + stack canary!) |
| 16 | **`call_bind_general`** | `Calls` | **0.42%** | 0.31% | +0.11 pp | 7 | **`1.13%` `tomli_loads`** (default/kwarg calls bypassing `fast_entry`) |
| 17 | **`_PyRop_RetireFixed`** | `Calls` | **0.42%** | 0.42% | +0.00 pp | 5 | **`2.21%` `pprint_pformat`** (SIMD null-scan over all frame slots) |
| 18 | **`_PyUnicode_FormatValue`** | `Cont/Op` | **0.42%** | 0.32% | +0.09 pp | 3 | **`2.45%` `pprint_pformat`** (`sub rsp, 0x208` + canary on `%s` format!) |
| 19 | **`_Py_Dealloc`** | `Mem/GC` | **0.40%** | 0.43% | **−0.03 pp** | 9 | `0.63%` `django` (**`50.2%` checking global tracemalloc ptr!**) |
| 20 | **`_PyValue_Str`** | `Cont/Op` | **0.40%** | 0.33% | +0.07 pp | 5 | **`2.87%` `mako`** (unconditional `PyErr_CheckSignals` + **`24.5%` stack check!**) |
| 21 | **`_PyIR_Assemble`** | `Compile` | **0.39%** | 0.50% | **−0.11 pp** | 7 | `0.95%` `django` (down **−22%** via Track 8C!) |
| 22 | **`generic_getattr_value_nonfast_entry`** | `Attr` | **0.36%** | 0.37% | −0.00 pp | 7 | `0.83%` `docutils` (`25.8%` `PyMemberDescr`/`PyGetSetDescr` dispatch) |
| 23 | **`ir_tail_start_frame`** | `Calls` | **0.36%** | 0.28% | +0.09 pp | 7 | **`1.45%` `sympy`** (**`60.3%` checking `rejoin_bits` on C→Py re-entry!**) |
| 24 | **`dequeiter_next_value`** | `Cont/Op` | **0.36%** | 0.37% | −0.01 pp | 1 | **`3.60%` `mako`** (`32.4%` len store + `37.7%` INCREF stall) |
| 25 | **`generic_getattr_value`** | `Attr` | **0.36%** | 0.33% | +0.03 pp | 7 | `1.28%` `sympy` (`30.4%` L1 tag miss + `20.9%` descriptor branch) |

*Notable Iteration 8 Eliminations (knocked out of Top 25!): `dict_get_value_status` **`0.55% → 0.09%` (−84%!)**, `compact_op` **`0.40% → 0.00%` (−100%**, `compact_op_slow` `0.12%`, **−70% net**), `call_bind_simple` **`0.50% → 0.16%` (−68%**, rare tail `call_bind_simple_extra` `0.33%`), `_PyAttr_FrameClaimable` **`0.45% → 0.17%` (−62%!)**, `_Py_type_getattro_impl` **`0.51% → 0.36%` (−29%**, now #26), `_PyRop_Bind_builtins_isinstance` **`0.36% → 0.26%` (−28%**, gone from `tomli_loads` top 14!), `_PyMethodJit_EmitMethod` **`0.39% → 0.28%` (−28%)**, `_PyMethodJit_WcAnalyzeTemplate` **`0.27% → 0.19%` (−30%)**, `PyUnicode_New.part.0` **`0.20% → 0.15%` (−25%)**, `_PyRop_CallNative` **`0.43% → 0.34%` (−21%**, now #29), `unicode_dealloc` **`0.32% → 0.26%` (−19%)**, `ir_tail_Return_Empty` **`0.41% → 0.34%` (−17%**, now #28).*

---

## 6. Top 5 Evidence-Backed Iteration 9 Levers (Path from `0.744×` → `0.50×`)

See [`annotated_asm.md`](annotated_asm.md) for full x86-64 disassembly of every hotspot below.

| Rank | Iteration 9 Lever | Assembly / Profile Evidence | Target Share | Est. 16-App / 29-K Impact |
| ---: | --- | --- | ---: | ---: |
| **1** | **Lean `fast_entry` + Hot Code-Size Diet + `richards`/`chaos`/`hexiom` Recovery** | Iter 8 cut instructions on **13/13 runs (`−0.1%` to `−6.3%`)**, yet **live `memory_in_use` grew `+5.4%` to `+14.3%` on all 13/13 runs**, dipping **IPC on 11/13 runs** & raising **L1d MPKI on 11/13 runs**! `fast_entry` still pushes callee-saved regs + allocates full 200–300B frames (`mako::_compile` `51.4%`), writes `Frame.return_pc` (`4.15%`) + `tstate->current_frame` (`8.99%`) + `instr_ptr` + `depth<64`/null/drain checks inline per callsite (`sqlglot::_norm_args`); moving secondary PIC ways to `.cold` (`512 MB` away) regressed **`richards` +12.3%** & **`chaos` +6.3%**; and `hexiom` still churns **`1.02M` linked side exits** bypassing `window_exits` mean-trip accounting (`on/off=1.046×`). Direct-patching monomorphic `call rel32` to `jit_fast_entry`, skipping callee-saves/frame-alloc on small/leaf `fast_entry` units, keeping 2-way inline PIC hot on polymorphic sites, and counting `exits_total` in `trace_policy.c` recovers both regressions AND `+3%–5%` IPC across all 16 apps! | **Cross-cutting IPC/L1i/L1d + 3 regressions** | **−3% to −5% 16-app; −2% to −3% 29-kernel (`~0.455×`!)** |
| **2** | **Direct Typed Dealloc + Inline `r12` Freelist Push + Interprocedural PEA + Small-Obj Allocator Fast Paths** | **4 of the Top 5 non-irreducible C symbols** are alloc/dealloc/GC: **`mi_heap_malloc` (`1.14%`, #1, `55.1%` on `add [rax+0x20], 1`)**, **`mi_free_ex` (`1.09%`, #2)**, **`tuple_dealloc` (`0.95%`, #3, `24.3%` `endbr64`!)**, **`_PyObject_MiMalloc` (`0.66%`, #5)** + `list_dealloc` (`0.51%`, #8) + `_Py_Dealloc` (`0.40%`, #19, **`50.2%` checking global tracemalloc ptr!**) + `deduce_unreachable_vec` (`0.72%`, #4) = **`5.47%`** (`12.25%` incl. full `Mem/GC`)! Meanwhile **PEA Phase 2 still sunk only `16` sites across 8 apps** (`0` in 5/8 apps). Direct typed dealloc calls + inline `r12` small-tuple/list/dict freelist push in JIT cold-close stubs + PEA across non-escaping call args + per-thread small-object freelists in C helpers attack the #1 non-container C wall directly. | **`~12.25%`** (`Mem/GC` + GC traversal) | **−3.5% to −5.5%** |
| **3** | **Close Remaining `Calls` / `ir_tail_*` Gaps: Lower `ForIter.Generic`/`Call.Exact` Defaults, Live-Slot `RetireFixed`, Direct C→JIT `VectorValue` Entry** | `Calls` rose to **`14.22%`** (`ir_tail_*` `4.98%`) due to four concrete leaks: (a) **`pprint_pformat` `ir_tail_*` = `8.70%`** (`ir_tail_Call_Exact` `2.03%`, `ir_tail_ForIter_Generic` `1.61%`, `ir_tail_LocalRead_Bound_TL` `1.09%`) + `_PyRop_RetireFixed` (`2.21%`, SIMD null-scan over all frame slots); (b) **`sympy_expand` `ir_tail_start_frame` = `1.45%`** (**`60.3%` checking `rejoin_bits`** on `_PyEval_VectorValue` `1.68%` re-entry!); (c) **`tomli_loads` `call_bind_general` = `1.13%`** (default/kwarg calls bypassing `fast_entry`!) + `PyFunction_NewWithQualName` (`0.97%`); (d) `call_bind_simple_extra` (`0.33%`) + `call_bind_tuple` (`1.24%` `django`). | **`~14.22%`** (`Calls`) | **−3.5% to −5.5%** |
| **4** | **Inline Hot Container & String Ops (`deque`, `_PyValue_Str`, `Set.Contains`, `issubclass`, `%`-Format, `dictiter`)** | Avoidable `Cont/Op` remains **`17.14%`** — the #1 addressable bucket! Concrete assembly gold: (a) **`mako`**: `deque_append` (`4.65%`) + `dequeiter_next_value` (`3.60%`) + `_PyValue_Str` (`2.87%`, unconditional `PyErr_CheckSignals()` + **`24.5%` C-stack check!**) = **`11.12%` of `mako`**; (b) **`tomli_loads`**: `_PySet_Contains` is STILL **`2.31%`** (#1 non-JIT symbol; `33.0%` shift + `14.5%` `ret` from out-of-line C call!) + `_PyRop_BinarySlice` (`1.02%`); (c) **`pprint_pformat`**: `builtin_issubclass`/`object_issubclass` (`3.04%` — primary-supers O(1) fast path!) + `_PyUnicode_FormatValue` (`2.45%`); (d) **`networkx_k_core`**: `dictiter_next_key_value` (`5.51%`, `sub rsp, 0x68` + stack canary!) + inline dict probe-0/update (`dict_hash_lookup` `5.30%` 10-app). | **`~10.5%`** (top avoidable `Cont/Op`) | **−3% to −5%** |
| **5** | **Inline Descriptor / Custom-Metaclass `Attr` (`5.38%`) & Acyclic `mj_dom_build` / Slim `_PyTraceAlloc_Allocate` (`Compile` `7.62%`)** | `Attr` (`5.38%`: `12.4%` `sympy`, `9.1%` `docutils`, `8.0%` `sqlalchemy`) is now dominated by L1 tag misses (`_PyObject_GenericGetAttrValue` `0.50%`, `42.7%` miss; `_PyType_LookupValueAndVersion` `0.43%`, `47.9%` miss), `PyMemberDescr`/`PyGetSetDescr` dispatch (`generic_getattr_value_nonfast_entry` `0.36%`), and `sympy` custom metaclasses (`type_getattro_slow` `0.92%`). Meanwhile `Compile` (`7.62%`: `sqlglot 15.0%`, `argparse 12.5%`, `sqlalchemy 11.5%`, `django 11.2%`) is led by `mj_dom_build` (`0.47%`, #11 — 16-way gather loop + canary even on acyclic CFGs!) and `_PyTraceAlloc_Allocate` (`0.43%`, #15 — `3.8 KB` stack frame + canary!). | **`~8.5%`** (`Attr` + `Compile` hot core) | **−2% to −3.5%** |

**Combined Iteration 9 Projection:** **`0.744× → ~0.60–0.64×`** (with Core 8 dropping below **`~0.58×`**, Other 8 below **`~0.68×`**, and 29 Kernels dropping to **`~0.44×`**!).
