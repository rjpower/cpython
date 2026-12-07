# Iteration 1 (`7ccbe7f3868`) Post-Landing Benchmark & Perf Analysis

**Candidate Binary:** `tj95-release` @ `7ccbe7f3868` (`pyjit-golden-20261206-iter1-hygiene-codesize-runtime`)  
**Controls:** `baseline-default` (upstream CPython), `golden87-release` (`684a98eb30e`), and archived Stage 6 golden (`b4b765622bc` in `pyjit/results/stage6_16app_baseline/`)  
**Methodology:** CPU 15 (`bench-run.sh` + `taskset -c 15`), `-S`, `PYTHONHASHSEED=0`, interleaved rounds with exact apples-to-apples flags from Stage 6; `perf stat` across 10 apps; `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) across 10 diverse real-world apps using the exact Stage 6 symbol bucketizer; `perf annotate -M intel` on top post-Iter-1 hotspots.  
**Artifacts:** `pyjit/results/iter1_16app_eval/{iter1_16apps_wall.json,iter1_29kernels.json,iter1_perf_stat.json,iter1_10apps_perf.json,iter1_cont_decomposition.json,iter1_hot_annotates.txt}`

---

## Executive Headline

1. **Broad 16-app real-world speedup (`0.906× → 0.864×` vs upstream CPython; `0.895× → 0.864×` vs `golden87`):**
   - **ALL 16 apps (`TRACE=on`):** **`0.864×`** (`1.16×` faster than CPython, **−4.6%** normalized vs Stage 6 / `0.967×` raw / `0.965×` G87-normalized). Beats `golden87` on **15/16 apps** (all except `sqlalchemy_declarative` `1.059×`).
   - **8 Core apps:** **`0.818× → 0.785×`** (`1.27×` faster than CPython; **−3.0%** raw / **−4.1%** base-normalized vs Stage 6). `tomli_loads` reached **`0.550×`** (−7.2% vs S6), `django_template` **`0.860×`** (−7.3%), `dulwich_log` flipped faster than CPython (**`0.982×`**, −3.7%), `html5lib` **`0.827×`** (−3.2%).
   - **Other 8 apps:** **`1.003× → 0.952×`** (**−3.6%** raw / **−5.1%** base-normalized vs Stage 6) — flipping the non-core 8 apps from dead parity to a solid ~5% win over CPython! `chameleon` flipped **`1.077× → 0.966×`** (−9.1%), `sqlglot_optimize` **`0.942× → 0.878×`** (−7.0%; `TRACE=off` `0.846×`), `pprint_pformat` **`0.925× → 0.862×`** (−5.8%), `docutils` **`1.129× → 1.061×`** (−3.0% raw), `argparse_many_optionals` **`1.155× → 1.114×`** (−3.9%).
   - **Trace JIT `on / off` across 16 apps:** **`0.996×`** (`0.986×` on 8 core apps, `1.006×` on other 8 apps — Method JIT alone `TRACE=off` is `0.868×` vs CPython across all 14 comparable apps!).
2. **29 Canonical Kernels (`0.525× → 0.511×` overall; `0.623× → 0.606×` excl. `unpack_sequence`):**
   - **−2.7% faster** (`0.973×`) vs Stage 6 (**1.96× faster** than CPython overall, **1.65×** excl. `unpack_sequence`; **`0.582×` / `0.694×`** vs `golden87`).
   - Standouts vs Stage 6: `regex_compile` **−11.7%**, `raytrace` **−10.6%**, `chaos` **−9.9%**, `logging_format` **−8.6%**, `deepcopy_reduce` **−7.1%**, `deepcopy` **−6.4%**, `xml_etree_process` **−6.3%**, `json_dumps` **−5.7%**, `comprehensions` **−5.4%**.
3. **What Iteration 1 eliminated — and the one regression it exposed:**
   - **Instructions retired dropped on 8/8 comparable apps** (`−0.9%` to `−7.2%`), and **JIT code size dropped `−4.9%` to `−21.2%`** (`sympy` −21.2%, `dulwich` −17.3%, `argparse` −17.2%, `pprint` −15.4%, `sqlglot` −13.3%, `django` −11.9%).
   - **Targeted C symbols collapsed:** `_PyType_HasObjectClass` **−100%** (`0.49% → 0.00%`), `PyObject_GC_UnTrack` **−73.5%** (`0.69% → 0.18%`), `PyType_IsSubtype` **−57.5%** (`0.54% → 0.23%`), `py_dealloc` → `py_dealloc_gc` **−34.8%** (`0.89% → 0.58%`), `_PyThreadState_PushFrameUnchecked` **−19.7%** (`0.43% → 0.35%`), and `JIT-M` share fell **−1.02 pp** (`19.58% → 18.57%`).
   - **NEW finding — `iTLB MPKI` regressed on 7/8 apps** (`docutils` `0.153 → 0.267`, `pprint` `0.015 → 0.063`, `django` `0.040 → 0.108`, `dulwich` `0.888 → 1.049`, `sqlalchemy` `0.410 → 0.477`) despite smaller code! Root cause: splitting hot/cold into separate 4 KiB RX pools while jumping frequently to `.cold` close stubs (`0.66%` in `pprint`, `0.88%` in `tomli`, `0.72%` in `sympy`) doubled active 4 KiB iTLB pages (`docutils` has 51 anonymous RX VMAs).
4. **Irreducible C-kernel floor is `11.3%` (`88.7%` addressable)** across the 10 profiled apps — `Calls` (`15.29%`, +0.75 pp), `Mem/GC` (`15.47%`), `JIT-M` (`18.57%`), avoidable `Cont/Op` (`17.33%`), and `Attr` (`6.88%`) remain wide open for Iteration 2.

---

## 1. Full 16-App Real-World Wall-Time Suite (CPU 15, Interleaved Rounds)

*(Core 8 apps: median of 3 interleaved rounds; Other 8 apps: median of 2 interleaved rounds — exact Stage 6 flags.)*

| App | Base (ms) | Gold87 (ms) | I1-off (ms) | I1-on (ms) | **I1 / Base** | S6 / Base | **I1 / G87** | **I1 / S6 (raw)** | on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | N/A* | 114.06 | 120.66 | 120.80 | N/A | N/A | 1.059× | **0.989×** | 1.001× |
| `dulwich_log` | 64.25 | 66.53 | 63.68 | 63.10 | **0.982×** | 1.015× | 0.948× | **0.963×** | 0.991× |
| `django_template` | 46.69 | 49.43 | 39.64 | 40.13 | **0.860×** | 0.930× | 0.812× | **0.927×** | 1.012× |
| `mako` | 14.03 | 12.55 | 9.53 | 8.93 | **0.636×** | 0.637× | 0.711× | 1.023× | 0.937× |
| `html5lib` | 67.94 | 65.97 | 56.77 | 56.17 | **0.827×** | 0.867× | 0.851× | **0.968×** | 0.989× |
| `tomli_loads` | 2310.94 | 2027.99 | 1320.38 | 1270.89 | **0.550×** | 0.605× | 0.627× | **0.928×** | 0.963× |
| `sympy_expand` | 458.05 | 508.62 | 472.12 | 478.43 | **1.044×** | 1.058× | 0.941× | **0.984×** | 1.013× |
| `hexiom` | 6.29 | 6.08 | 4.59 | 4.51 | **0.717×** | 0.734× | 0.741× | **0.981×** | 0.982× |
| **GEOMEAN (Core 8)** | | | | | **0.785× (7)** | 0.818× (7) | **0.826× (8)** | **0.970× (8)** | **0.986× (8)** |
| `chameleon` | 12.09 | 13.50 | 11.74 | 11.68 | **0.966×** | 1.077× | 0.865× | **0.909×** | 0.995× |
| `docutils` | 2485.03 | 2772.98 | 2594.08 | 2635.78 | **1.061×** | 1.129× | 0.951× | **0.970×** | 1.016× |
| `sqlglot_optimize` | 64.30 | 67.86 | 54.40 | 56.44 | **0.878×** | 0.942× | 0.832× | **0.930×** | 1.038× |
| `pyflate` | 396.56 | 325.69 | 312.70 | 314.42 | **0.793×** | 0.802× | 0.965× | **0.990×** | 1.006× |
| `pprint_pformat` | 2081.11 | 2309.17 | 1806.06 | 1793.64 | **0.862×** | 0.925× | 0.777× | **0.942×** | 0.993× |
| `argparse_many_optionals` | 0.69 | 0.77 | 0.75 | 0.76 | **1.114×** | 1.155× | 0.992× | **0.961×** | 1.015× |
| `bpe_tokeniser` | 4842.66 | 5349.83 | 4946.79 | 5013.79 | **1.035×** | 1.042× | 0.937× | **0.993×** | 1.014× |
| `networkx_k_core` | N/A* | 2444.89 | 2345.45 | 2292.18 | N/A | N/A | 0.938× | 1.017× | 0.977× |
| **GEOMEAN (Other 8)** | | | | | **0.952× (7)** | 1.003× (7) | **0.904× (8)** | **0.964× (8)** | **1.006× (8)** |
| **GEOMEAN (ALL 16)** | | | | | **0.864× (14)** | **0.906× (14)** | **0.864× (16)** | **0.967× (16)** | **0.996× (16)** |

*\*`baseline-default` was built without `_sqlite3` / `_bz2`. Normalized `Iter1 / Stage6` (via `golden87`, 16 apps): Core 8 = `0.968×`, Other 8 = `0.963×`, ALL 16 = **`0.965×` (−3.5%)**. Normalized via `baseline` (14 apps): Core 8 = `0.959×`, Other 8 = `0.949×`, ALL 14 = **`0.954×` (−4.6%)**. `TRACE=off` vs `baseline`: `0.868×` (ALL 14).*

Only **4 of 14** upstream-comparable apps remain slower than upstream CPython (down from 6/14 in Stage 6): `argparse_many_optionals` (`1.114×`), `docutils` (`1.061×`), `sympy_expand` (`1.044×`), and `bpe_tokeniser` (`1.035×`).

---

## 2. 29 Canonical Kernels (CPU 15, 2 Interleaved Rounds × 5 Runs)

| Group | Iter 1 / Base | Stage 6 / Base | Iter 1 / Gold87 | Stage 6 / Gold87 | **Iter 1 / Stage 6** | Iter 1 on / off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **All 29 Kernels** | **0.511× (1.96×)** | 0.525× (1.90×) | **0.582×** | 0.597× | **0.973× (−2.7%)** | 0.710× |
| **28 Kernels (excl. `unpack_sequence`)** | **0.606× (1.65×)** | 0.623× (1.61×) | **0.694×** | 0.712× | **0.973× (−2.7%)** | 0.912× |

- **Top Kernel Wins vs Stage 6:** `regex_compile` `0.883×` (−11.7%), `raytrace` `0.894×` (−10.6% → `0.436×` vs Base), `chaos` `0.901×` (−9.9% → `0.548×`), `logging_format` `0.914×` (−8.6%), `deepcopy_reduce` `0.929×` (−7.1%), `deepcopy` `0.936×` (−6.4%), `xml_etree_process` `0.937×` (−6.3%), `json_dumps` `0.943×` (−5.7%), `comprehensions` `0.946×` (−5.4%), `logging_simple` `0.955×`, `fannkuch` `0.961×`, `coroutines` `0.963×`, `nqueens` `0.964×`, `richards` `0.967×` (`0.296×` vs Base).
- **Small Kernel Regressions vs Stage 6:** `logging_silent` `1.179×` (1 µs kernel, sensitive to call/stub layout; still `0.524×` vs Base), `go` `1.040×` (`0.710×` vs Base), `float` `1.021×` (`0.281×` vs Base).

---

## 3. Post-Iter-1 Hardware Counters (`perf stat`, CPU 15, `TRACE=on`) & JIT Code Size

| App | IPC (`S6 → I1`) | L1i MPKI (`S6 → I1`) | iTLB MPKI (`S6 → I1`) | BrMiss% | Insns vs S6 | JIT Code (`S6 → I1` KB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.58 → 1.57` | `5.62 → 5.53` | `0.153 → 0.267` (**1.75×**) | 1.54% | **−1.4%** | `4495 → 4273` (**−4.9%**) |
| `sqlglot_optimize` | `1.83 → 1.82` | `5.27 → 5.37` | `0.045 → 0.043` | 1.36% | **−6.3%** | `2015 → 1747` (**−13.3%**) |
| `argparse_many_optionals` | `1.31 → 1.32` | `6.58 → 6.44` | `0.455 → 0.459` | 2.98% | **−3.7%** | `997 → 825` (**−17.2%**) |
| `pprint_pformat` | `1.96 → 1.91` | `8.01 → 9.25` | `0.015 → 0.063` (**4.20×**) | 0.28% | **−7.2%** | `363 → 307` (**−15.4%**) |
| `django_template` | `1.76 → 1.76` | `6.34 → 6.70` | `0.040 → 0.108` (**2.70×**) | 0.99% | **−5.4%** | `1046 → 922` (**−11.9%**) |
| `dulwich_log` | `1.17 → 1.19` | `7.97 → 7.52` | `0.888 → 1.049` (**1.18×**) | 2.88% | **−2.7%** | `604 → 499` (**−17.3%**) |
| `sqlalchemy_declarative` | `1.23 → 1.24` | `7.93 → 8.22` | `0.410 → 0.477` (**1.16×**) | 3.31% | **−0.9%** | `2884 → 2781` (**−3.6%**) |
| `sympy_expand` | `1.61 → 1.59` | `6.57 → 7.33` | `0.163 → 0.181` (**1.11×**) | 1.38% | **−3.0%** | `2184 → 1720` (**−21.2%**) |
| `tomli_loads` | `— → 2.32` | `— → 4.98` | `— → 0.005` | 0.42% | — | `390 KB` (`246+144`) |
| `mako` | `— → 2.74` | `— → 1.74` | `— → 0.012` | 0.36% | — | `679 KB` (`420+259`) |

**Key Diagnosis of the iTLB Regression:** Iteration 1 cut instructions on **8/8 apps (−0.9% to −7.2%)** and JIT code size by **−3.6% to −21.2%**, yet IPC stayed flat and `iTLB MPKI` **increased on 7/8 apps** (`pprint` 4.2×, `django` 2.7×, `docutils` 1.75×). Inspection of `/proc/<pid>/maps` and `perf` symbols shows why: commit `850b8aff613` split JIT memory into separate 4 KiB-paged hot and cold pools (`docutils` has **51 anonymous RX VMAs** totaling 2.9 MB), while `.cold` close stubs from `9d037f695e7` still execute on the hot path whenever temporary refcounts hit zero (**`0.88%`** of `tomli_loads`, **`0.72%`** of `sympy_expand`, **`0.66%`** of `pprint_pformat`, **`0.28%`** of `django_template`). Bouncing between hot and cold 4 KiB pools doubles active iTLB entries. Backing the JIT hot/cold arenas with **2 MiB THP (`MADV_HUGEPAGE` on 2 MiB-aligned chunks)** and/or separating warm close stubs from truly cold deopt stubs will recover both iTLB MPKI and IPC.

---

## 4. Post-Iter-1 `perf record -F 997 -e cycles:u` 10-App Bucket Breakdown vs Stage 6

### 4.1 Per-App Cycle Profile (Iter 1, `TRACE=on`)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | `ir_tail_*` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | 16.3% | 1.0% | 17.2% | 10.5% | 18.0% | 23.8% | 15.3% | 6.3% | 10.1% | 7.71% |
| `mako` | 0.4% | 20.5% | 20.9% | 0.5% | 7.9% | 54.2% | 10.0% | 3.1% | 3.3% | 0.78% |
| `django_template` | 27.0% | 0.0% | 27.1% | 4.8% | 20.3% | 18.9% | 16.8% | 3.8% | 8.2% | 3.22% |
| `dulwich_log` | 23.0% | 0.1% | 23.1% | 3.3% | 14.6% | 30.8% | 15.0% | 3.1% | 9.3% | 5.51% |
| `tomli_loads` | 24.2% | 5.0% | 29.2% | 2.0% | 9.5% | 39.6% | 13.1% | 1.8% | 5.2% | 1.40% |
| `sympy_expand` | 15.6% | 1.6% | 17.2% | 12.1% | 18.4% | 21.6% | 14.6% | 4.7% | 11.2% | 3.59% |
| `docutils` | 12.2% | 0.7% | 12.9% | 13.7% | 15.4% | 28.5% | 20.2% | 3.7% | 6.8% | 8.31% |
| `sqlglot_optimize` | 20.8% | 1.6% | 22.5% | 7.6% | 17.0% | 17.3% | 18.9% | 7.0% | 10.2% | 6.70% |
| `argparse_many_optionals` | 22.9% | 0.8% | 23.7% | 6.5% | 13.3% | 24.5% | 15.8% | 5.9% | 9.9% | 3.68% |
| `pprint_pformat` | 23.2% | 0.0% | 23.3% | 7.9% | 18.6% | 26.1% | 14.9% | 0.7% | 9.0% | 7.32% |
| **Iter 1 10-APP MEAN** | **18.57%** | **3.13%** | **21.69%** | **6.88%** | **15.29%** | **28.52%** | **15.47%** | **4.01%** | **8.32%** | **4.82%** |
| *Stage 6 10-APP MEAN* | *19.58%* | *3.18%* | *22.76%* | *7.00%* | *14.55%* | *28.30%* | *15.54%* | *4.28%* | *7.71%* | *4.76%* |
| **Delta (Iter 1 − Stage 6)** | **−1.02 pp** | −0.05 pp | **−1.07 pp** | −0.12 pp | **+0.75 pp** | +0.22 pp | −0.07 pp | **−0.27 pp** | +0.61 pp | +0.06 pp |

*(Irreducible C-kernel floor = **11.3%** vs 9.9% in Stage 6 as Python overhead shrank; Avoidable `Cont/Op` = **17.3%**; Total addressable runtime = **88.7%**.)*

### 4.2 Iteration 1 Targeted Symbol Impact (10-App Mean `% cycles:u`)

| Symbol | Stage 6 | Iter 1 | Delta | Verdict |
| --- | ---: | ---: | ---: | --- |
| `_PyType_HasObjectClass` | 0.49% | **0.00%** | **−100.0%** | Eliminated |
| `PyObject_GC_UnTrack` | 0.69% | **0.18%** | **−73.5%** | Inlined into fast path |
| `PyType_IsSubtype` | 0.54% | **0.23%** | **−57.5%** | O(1) primary-supers hit! |
| `py_dealloc` → `py_dealloc_gc` | 0.89% | **0.58%** | **−34.8%** | Non-GC leaf bypass works; GC path still hot |
| `_PyThreadState_PushFrameUnchecked` | 0.43% | **0.35%** | **−19.7%** | SIMD zeroing helped |
| `generic_getattr_value` + `*_slow` | 1.88% | 1.13% + 0.84% = **1.97%** | +0.09 pp | Canary gone, but **43% hits `_slow`**! |
| `_PyRop_RetireFixed` | 0.86% | **0.84%** | −2.3% | SSE2 scan still runs on mostly-NULL slots |
| `_PyRop_Bind_builtins_isinstance` | 0.41% | **0.54%** | +30.4% | C-call wrapper still hot (`2.55%` `sqlglot`) |
| `ir_tail_*` (all) | 4.76% | **4.82%** | +1.3% | `sqlalchemy` −2.87 pp, but `django`/`dulwich`/`sqlglot`/`pprint` +0.9–1.1 pp (A2.4 cold-block pruning + unlowered generators) |

---

## 5. Top 5 Remaining Cross-App Hotspots (Grounded in Post-Iter-1 `perf annotate`)

### #1. Memory Allocation, Deallocation & GC Churn (`15.47%` `Mem/GC`)
- **Top Symbols:** `mi_free_ex` (`1.31%`, 10/10 apps), `mi_heap_malloc` (`1.13%`, 9/10), `_PyObject_MiMalloc` (`1.04%`, 10/10), `tuple_dealloc` (`1.01%`, 9/10), `_Py_Dealloc` (`0.89%`, 10/10), `py_dealloc_gc` (`0.58%`, 9/10), `list_dealloc` (`0.54%`, 9/10), `gc_collect_main` (`0.50%`, 9/10), `_PyMem_MiMalloc` (`0.49%`, 10/10), `_PyRop_TupleTrack` (`0.45%`, 8/10), `_PyRop_TupleAlloc` (`0.43%`, 7/10).
- **Assembly Smoking Guns:**
  - `_PyObject_MiMalloc` (`django`): **`42.6%`** on `cmp QWORD PTR fs:0x0, rax` (TLS thread-id check) + **`34.1%`** on mimalloc free-list pop (`test rdx, rdx`).
  - `_Py_Dealloc` (`sqlglot`): **`49.5%`** on `test BYTE [rsi+0xa9], 0x40; jne py_dealloc_gc` (`TPFLAGS_HAVE_GC` cache miss) + **`16.8%`** `endbr64` + **`13.7%`** branch to `py_dealloc_gc`.
  - `py_dealloc_gc` (`sqlglot`): **`63.6%`** (`27.1% + 36.4%`) is STILL `_Py_CHECK_C_STACK_MARGIN` (`sub rax, [rbx+0x3d8]; cmp rax, 0x7fff`) on every GC-typed object!
  - `_PyRop_TupleTrack` (`pprint`): **`57.4%`** (`25.7% + 31.7%`) chases `elem->ob_type->tp_flags & TPFLAGS_HAVE_GC` for every element of every tuple; `tuple_dealloc` (`sympy`) still spends **`18.2%`** unlinking tracked tuples from the GC doubly-linked list.
- **Iter 2 Lever:** Skip `_PyRop_TupleTrack` when JIT knows elements are atomic (`int`/`float`/`str`/`None`/`bool`) or check inline; bypass `_Py_CHECK_C_STACK_MARGIN` for leaf GC objects (`tuple`/`list`/`dict` or shallow depth); allocation sinking / scalar replacement once inlining lands.

### #2. Python-to-Python Calls, Frame Retire & Unlowered `ir_tail_*` (`15.29%` `Calls`, +0.75 pp)
- **Top Symbols:** `ir_tail_*` (`4.82%` total — led by `ir_tail_Call_Exact` `0.36%`, `ir_tail_Out_ForIter_Gen_entry` `0.32%`, `ir_tail_start_frame` `0.29%`, `ir_tail_Return_Empty` `0.25%`, `ir_tail_ForIter_Generic` `0.23%`, `ir_tail_gen_return` `0.21%`, `ir_tail_Out_Yield_Ordinary_entry` `0.15%`), `_PyRop_RetireFixed` (`0.84%`, 10/10, `3.14%` `pprint`), `_PyRop_CallNative` (`0.51%`, 8/10), `call_bind_simple` (`0.51%`, 8/10), `_PyEval_VectorValue` (`0.50%`, 8/10), `_PyThreadState_PushFrameUnchecked` (`0.35%`).
- **Assembly Smoking Guns:**
  - `_PyRop_RetireFixed` (`pprint`, 420 samples): **`38.2%`** is STILL spent in the SSE2 4-slot NULL-check scan (`movdqu`/`por`/`psrldq`/`movq`/`test rax, rax`) because most slots are NULL, plus **`9.3%`** on `sub DWORD [rax], 1` — called on every non-inlined return!
  - `call_bind_simple` (`django`): **`39.2%`** writing frame header fields; `_PyEval_VectorValue` (`sympy`): **`20.1%`** checking `co_flags` + **`14.7%`** computing frame size; `_PyRop_CallNative` (`sqlalchemy`): **`23.7%`** checking `TPFLAGS_HAVE_VECTORCALL` + loading vectorcall offset.
- **Iter 2 Lever:** **Generalized Method-JIT inlining** (side-effect-capable via lazy `vframe` materialization, lifting inlining from ~1% → 40%+ of Python calls, incl. `PolyExact`/`Call.Init`/defaults) eliminates BOTH frame setup (`PushFrame`/`call_bind_simple`) and frame teardown (`_PyRop_RetireFixed`) AND unlocks cross-call RC/type/alloc optimizations! Plus **native generator yield/resume lowering** (`Out_ForIter_Gen_entry` + `Out_Yield_Ordinary_entry` + `gen_return` = `0.76%`).

### #3. Megamorphic Attribute Access (`6.88%` `Attr` — `13.7%` `docutils`, `12.1%` `sympy`, `10.5%` `sqlalchemy`)
- **Top Symbols:** `generic_getattr_value` (`1.13%`, 9/10) + `generic_getattr_value_slow` (`0.84%`, 9/10) = **`1.97%`** (`4.5%+` in `docutils`), `_Py_type_getattro_impl` (`0.62%`, 6/10, `2.88%` `pprint`), `_PyType_LookupValueAndVersion` (`0.46%`, 8/10).
- **Assembly Smoking Guns:**
  - `generic_getattr_value` (`docutils`, 397 samples): **`32.8%`** on L1 Way-0 tag miss (`cmp edi, [rax]; jne`) + **`10.7%`** refcount inc/epilogue.
  - `generic_getattr_value_slow` (`docutils`, 120 samples): accounts for **43% of all `generic_getattr` cycles** (checking managed dict, `dk_kind`, `tp_descr_get`, `PyMemberDescr_Type`).
  - `_Py_type_getattro_impl` (`pprint`, 385 samples): **`12.2%`** L2 cache probe + **`14.0%`** `tp_descr_get` load/check.
- **Iter 2 Lever:** **Inline L1 megamorphic cache probe directly in Method JIT** (skipping the C call for hits, covering both `INLINE_SLOT` and `DESCR_*` / property / method-bound fast paths) + check why 43% of calls fall into `generic_getattr_value_slow` (fix L1 miss/eviction or missing descriptor/dict-lookup fast path).

### #4. Avoidable Dict, Set, String & `isinstance` Container Ops (`17.33%` Avoidable `Cont/Op`)
- **Subcategory Breakdown (10-app mean):** Dict hash lookup/insert **`5.69%`** (`unicodekeys_lookup_unicode` `1.17%`, `_Py_dict_lookup` `0.59%`, `insertdict` `0.43%`, `dict_lookup_general` `0.41%`), VM op dispatch **`3.82%`**, list/tuple/deque **`1.64%`**, str VM ops **`1.54%`**, set lookup **`1.29%`** (`set_lookkey` `0.73%`, **`5.76%` in `tomli_loads`**!), `_PyValue_Hash` **`0.45%`** (`2.08%` in `tomli_loads`), `_PyRop_Bind_builtins_isinstance` **`0.54%`** (**`2.55%` in `sqlglot_optimize`**).
- **Assembly Smoking Guns:**
  - `_Py_dict_lookup` (`sqlalchemy`): **`30.7%`** checking `dk_kind` before calling `unicodekeys_lookup_unicode` (`docutils`: **`32.6%`** comparing pointer equality `cmp rcx, rax` and `ob_hash` `cmp r11, [rax+0x18]` + **`16.1%`** probing `dk_indices`).
  - `set_lookkey` (`tomli_loads`, 306 samples): **`26.2%`** mask/bounds + **`15.0%`** probing `entry->key == NULL` on tiny constant ASCII frozensets! Paired with `_PyValue_Hash` (`51.4%` checking `tp_hash == unicode_hash` + `13.3%` `endbr64` just to read `s->hash`).
  - `_PyRop_Bind_builtins_isinstance` (`sqlglot`, 55 samples): **`12.8%`** `endbr64` C-call entry + **`12.8%`** primary-supers check + **`21.9%`** looping over a tuple of types.
- **Iter 2 Lever:** Inline exact-`str`/`int` dict probe & inline `s->hash` read in Method JIT; **inline O(1) primary-supers `isinstance` directly in Method JIT** (killing the C call into `_PyRop_Bind_builtins_isinstance`, incl. unrolled small-tuple `isinstance(x, (A, B))`); 128-bit ASCII bitmap fast path for constant `frozenset` membership (`tomli_loads` −6–8%!).

### #5. Method-JIT Codegen Efficiency & Arena iTLB Locality (`18.57%` `JIT-M` + iTLB IPC loss)
- **What Remains:** Even after A2.1–A2.4 (`−1.02 pp` share, `−4.9%` to `−21.2%` code size), `JIT-M` is still **`18.57%`** of 10-app cycles (`27.0%` `django`, `24.2%` `tomli`, `23.2%` `pprint`, `23.0%` `dulwich`, `22.9%` `argparse`), and `docutils` still emits **4.27 MB** (`sqlalchemy` 2.78 MB).
- **Iter 2 Lever:**
  1. **2 MiB THP (`MADV_HUGEPAGE`) / hot-warm-cold pool fix** to immediately recover the `1.2×–4.2×` iTLB MPKI regression from `850b8aff613` + `9d037f695e7`.
  2. **Cross-block register allocation + borrowed-RC elision** in Method JIT (removing the ~25% `[r13]`/`[rsp]` round-trips and ~8% inline `own.Dup`/`own.Close` overhead inside `JIT-M`).
  3. **Baked `_PyFb*` immediates with deopt** + **cold PC→word `instr_ptr` side table** (finishing code-size compression on `docutils`/`sqlalchemy`/`sympy`).
