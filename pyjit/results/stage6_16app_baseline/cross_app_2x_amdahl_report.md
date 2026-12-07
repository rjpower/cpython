# Cross-App `perf record` Pattern Analysis & "Path to 2× Real-World Speed" Amdahl Budget

**Target Binary:** `tj95-release` (Stage 6 golden `b4b765622bc` / `3ab80436b84`, read-only) vs `baseline-default` & `golden87-release`  
**Methodology:** CPU-15 interleaved wall-time across all **16 real-world pyperformance apps**; `perf record -F 997 -e cycles:u` (`-X jit_perf_map`) across **10 diverse real-world apps**; live JIT-M x86-64 disassembly (90–100% cycle coverage) across **8 apps**; DWARF callgraphs (`--call-graph dwarf,16384`) across **5 apps**; `-X method_dump=cfg` inlining census across **6 apps**; `perf stat` HW counters vs upstream CPython across **7 apps**.  
**Artifacts:** `/tmp/stage7_plan/{other8_wall.json,combined_10apps_perf.json,jitm_patterns.json,jitm_annotated_windows.txt,c_hot_annotates.txt,inlining_census.json,dwarf_alloc_calls.json,cont_decomposition.json,perf_stat_broad.json,perf_stat_baseline.json}`

---

## Executive Headline: Zooming Out Changes the Story

1. **Broad 16-app reality (`0.906×`, NOT `0.818×`):** While Stage 6 achieved **`0.818×` (`1.22×` faster)** on the 8 core apps we tracked, expanding to the **other 8 real-world apps** in `ho/run.py` reveals **`1.003×` (dead parity vs upstream CPython)** and **`0.906×` (`1.10×` faster)** across all 14 baseline-comparable real-world apps (`0.895×` vs `golden87` across all 16). Six of 14 apps are currently **slower than upstream CPython** (`argparse_many_optionals` `1.155×`, `docutils` `1.129×`, `chameleon` `1.077×`, `sympy_expand` `1.058×`, `bpe_tokeniser` `1.042×`, `dulwich_log` `1.015×`).
2. **Trace JIT contributes `−0.7%` across 16 real-world apps (`0.993×` on/off) and only `3.2%` of cycles across 10 apps** (`0.2%–3.3%` on 9/10 apps; only `mako` lives in Trace JIT at `21.0%`). Real-world Python is **86% Method-JIT (`19.6%`) vs 14% Trace-JIT (`3.2%`)** of JIT execution.
3. **The irreducible C-kernel floor is only `9.9%` across 10 diverse apps** (`2.2%–15.4%` on 9/10 apps; `38.9%` on `mako`). **`90.1%` of current runtime is addressable Python/JIT/VM/runtime overhead.**
4. **Why we aren't 2× faster yet — 5 universal structural causes exposed by assembly:**
   - **99.1% of Python-to-Python calls are NOT inlined** (`23 / 2,644` sites inlined across 6 apps; `0 / 288` on `sqlglot_optimize`!), paying scalar slot-zeroing loops (`96%` of `_PyThreadState_PushFrameUnchecked`) and scalar NULL-scanning loops (`81%` of `_PyRop_RetireFixed`) on every call.
   - **Method JIT has no Tier-2 optimizer:** `GlobalRead.Builtin`/`Module` emits **35 instructions / 11 memory loads / ~150 B** of runtime dict-version pointer-chasing on every builtin/global load; `24.8%` of JIT-M cycles shuffle locals to/from `[r13+off]`/`[rsp+off]` (including hundreds of back-to-back duplicate `mov [r13+off], 0` stores); `8.4%` is unelided inline RC; `6.5%` is runtime `_PyFb*` RAM loads; and single functions bloat to **35–65 KB** (`docutils` **4.5 MB** total!), driving **5.3–8.0 L1i MPKI** and **4×–22× worse iTLB MPKI** than CPython, lowering IPC on **7/7 apps**.
   - **Object alloc/dealloc/GC eats `15.5%` universally** (tuples #1, user instances #2, lists #3, GC collection #4), with every short-lived tuple unconditionally linked/unlinked in the cyclic GC list (`_PyRop_TupleTrack` + `PyObject_GC_UnTrack` = `1.11%`) and `py_dealloc`/`_Py_Dealloc` (`1.71%`) checking C-stack margin & `TPFLAGS_HAVE_GC` on every free.
   - **Avoidable container/VM helpers eat `17.6%`** (led by dict hash lookup/insert `5.72%`, VM op dispatch `3.88%`, list/tuple/str helpers `3.29%`, `isinstance`/subtype checks `1.47%`, set lookup `1.18%`).
   - **Megamorphic attribute access eats `7.0%` (`10.9–13.7%` on OOP apps):** `generic_getattr_value` is the **#1 non-JIT symbol across all 10 apps (`1.88%` mean, `4.62%` `docutils`)** and still carries a stack canary (`fs:0x28`).

---

## Step 1: Full 16-App Wall-Time & 10-App `perf record` Picture

### 1.1 All 16 Real-World Apps Wall Time (CPU 15, Interleaved Rounds, `-S`, `PYTHONHASHSEED=0`)

*(8 core apps: 3 interleaved rounds from `stage6_8apps_wall.json`; 8 additional apps: 2 interleaved rounds in `/tmp/stage7_plan/other8_wall.json`)*

| App | Domain | Base (ms) | Gold87 (ms) | TJ95-off (ms) | TJ95-on (ms) | **on / Base** | on / G87 | on / off |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `tomli_loads` | Parser (TOML) | 2263.25 | 2039.50 | 1422.70 | 1368.79 | **0.605×** | 0.671× | 0.962× |
| `mako` | Template (compiled) | 13.69 | 12.47 | 9.65 | 8.73 | **0.637×** | 0.700× | 0.905× |
| `hexiom` | Search / solver | 6.26 | 5.95 | 4.73 | 4.60 | **0.734×** | 0.773× | 0.971× |
| `pyflate` | Pure-Py compression | 396.08 | 325.29 | 317.05 | 317.54 | **0.802×** | 0.976× | 1.002× |
| `html5lib` | HTML5 parser | 66.98 | 65.47 | 58.45 | 58.05 | **0.867×** | 0.887× | 0.993× |
| `pprint_pformat` | Stdlib formatter | 2057.10 | 2309.35 | 1881.35 | 1903.17 | **0.925×** | 0.824× | 1.012× |
| `django_template` | Template (OOP AST) | 46.53 | 50.20 | 43.01 | 43.28 | **0.930×** | 0.862× | 1.006× |
| `sqlglot_optimize` | SQL AST optimizer | 64.44 | 69.42 | 60.72 | 60.70 | **0.942×** | 0.874× | 1.000× |
| `dulwich_log` | Git object walker | 64.59 | 66.31 | 67.00 | 65.52 | **1.015×** | 0.988× | 0.978× |
| `bpe_tokeniser` | BPE text tokenizer | 4845.84 | 5354.36 | 5044.56 | 5049.49 | **1.042×** | 0.943× | 1.001× |
| `sympy_expand` | Symbolic algebra | 459.27 | 509.01 | 482.01 | 486.14 | **1.058×** | 0.955× | 1.009× |
| `chameleon` | XML template | 11.92 | 13.36 | 12.70 | 12.84 | **1.077×** | 0.961× | 1.011× |
| `docutils` | reST doc parser | 2406.12 | 2767.08 | 2677.17 | 2717.31 | **1.129×** | 0.982× | 1.015× |
| `argparse_many_optionals` | Stdlib CLI parser | 0.69 | 0.76 | 0.78 | 0.79 | **1.155×** | 1.038× | 1.015× |
| `sqlalchemy_declarative` | ORM + SQLite | N/A* | 114.20 | 120.98 | 122.21 | N/A | 1.070× | 1.010× |
| `networkx_k_core` | Graph algorithm | N/A* | 2414.99 | 2250.55 | 2253.36 | N/A | 0.933× | 1.001× |
| **GEOMEAN (8 core)** | | | | | | **0.818× (7)** | **0.853× (8)** | **0.979× (8)** |
| **GEOMEAN (other 8)** | | | | | | **1.003× (7)** | **0.939× (8)** | **1.007× (8)** |
| **GEOMEAN (ALL 16)** | | | | | | **0.906× (14)** | **0.895× (16)** | **0.993× (16)** |

*\*`baseline-default` was built without `_sqlite3` / `_lzma`.*

### 1.2 10-App Combined `perf record -F 997 -e cycles:u` Cycle Profile (`TRACE=on`, Stage 6 Final)

| App | `JIT-M` | `JIT-T` | **JIT Tot** | `Attr` | `Calls` | `Cont/Op` | `Mem/GC` | `Compile` | `Other` | `ir_tail_*` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `sqlalchemy_declarative` | 14.1% | 1.2% | 15.3% | 11.8% | 18.9% | 23.8% | 14.8% | 6.2% | 9.3% | 10.58% |
| `mako` | 0.5% | 21.0% | 21.5% | 0.3% | 7.0% | 53.6% | 10.7% | 3.5% | 3.4% | 1.14% |
| `django_template` | 25.7% | 1.4% | 27.1% | 5.9% | 19.4% | 17.5% | 17.2% | 4.7% | 8.3% | 2.32% |
| `dulwich_log` | 25.0% | 0.3% | 25.3% | 2.4% | 13.2% | 30.2% | 15.6% | 3.2% | 9.4% | 4.66% |
| `tomli_loads` | 26.6% | 3.3% | 29.9% | 3.1% | 8.6% | 38.9% | 13.0% | 1.8% | 5.1% | 1.15% |
| `sympy_expand` | 17.6% | 0.5% | 18.1% | 10.9% | 16.9% | 22.9% | 14.9% | 4.8% | 11.2% | 3.08% |
| `docutils` | 12.0% | 1.4% | 13.4% | 13.7% | 15.5% | 28.2% | 19.6% | 3.8% | 6.8% | 8.63% |
| `sqlglot_optimize` | 23.5% | 1.0% | 24.5% | 8.2% | 13.6% | 17.9% | 18.6% | 7.2% | 9.7% | 5.60% |
| `argparse_many_optionals` | 23.4% | 1.4% | 24.9% | 6.4% | 14.9% | 25.9% | 15.0% | 6.9% | 6.5% | 4.09% |
| `pprint_pformat` | 27.3% | 0.2% | 27.5% | 7.2% | 17.5% | 23.9% | 16.0% | 0.9% | 7.3% | 6.36% |
| **10-APP MEAN** | **19.6%** | **3.2%** | **22.8%** | **7.0%** | **14.5%** | **28.3%** | **15.5%** | **4.3%** | **7.7%** | **4.76%** |

### 1.3 Hardware Counters vs Upstream CPython (`perf stat`, CPU 15)

| App | IPC (`Base → TJ95`) | L1i MPKI (`Base → TJ95`) | iTLB MPKI (`Base → TJ95`) | BrMiss% (`Base → TJ95`) | JIT Hot + Cold Code |
| --- | ---: | ---: | ---: | ---: | ---: |
| `docutils` | `1.69 → 1.58` (**−6.5%**) | `5.96 → 5.62` | `0.033 → 0.153` (**4.6×**) | `1.60 → 1.51%` | 2533 + 1962 KB (**4.5 MB**) |
| `sqlglot_optimize` | `1.94 → 1.83` (**−5.7%**) | `5.46 → 5.27` | `0.002 → 0.045` (**22.5×**) | `0.91 → 1.31%` | 1221 + 794 KB (**2.0 MB**) |
| `argparse_many_optionals` | `1.34 → 1.31` (**−2.2%**) | `9.14 → 6.58` | `0.263 → 0.455` (**1.7×**) | `3.25 → 2.93%` | 585 + 412 KB (1.0 MB) |
| `pprint_pformat` | `2.03 → 1.96` (**−3.4%**) | `6.58 → 8.01` (**+22%**) | `0.032 → 0.015` | `0.44 → 0.24%` | 226 + 137 KB (0.4 MB) |
| `django_template` | `1.83 → 1.76` (**−3.8%**) | `7.74 → 6.34` | `0.010 → 0.040` (**4.0×**) | `0.63 → 0.96%` | 640 + 406 KB (1.0 MB) |
| `dulwich_log` | `1.18 → 1.17` (**−0.8%**) | `9.49 → 7.97` | `0.248 → 0.888` (**3.6×**) | `4.03 → 2.83%` | 367 + 237 KB (0.6 MB) |
| `sympy_expand` | `1.67 → 1.61` (**−3.6%**) | `6.95 → 6.57` | `0.010 → 0.163` (**16.3×**) | `1.60 → 1.30%` | 1291 + 893 KB (**2.2 MB**) |
| `sqlalchemy_declarative` | `— → 1.23` | `— → 7.93` | `— → 0.410` | `— → 3.30%` | 1714 + 1170 KB (**2.9 MB**) |

*(On `docutils` & `sympy_expand` where `loops=1` on both builds, `tj95` actually retires **+8.0%** and **+14.8% MORE instructions** than CPython while losing IPC — directly explaining why both are slower than CPython!)*

---

## Step 2: Annotated Assembly of the 4 Universal Cross-App Patterns

### Pattern 1: Inside Post-Stage-6 `JIT-M` (`19.6%` of Real Apps — 8-App Live x86-64 Breakdown)

Disassembling 90–100% of sampled `py::jit:*` cycles across 8 diverse apps (`django`, `dulwich`, `sqlalchemy`, `sympy`, `docutils`, `sqlglot`, `argparse`, `pprint`) yields a remarkably uniform breakdown:

| Micro-Category Inside `JIT-M` | 8-App Mean Share of `JIT-M` | Range Across 8 Apps | % of Total App Cycles |
| --- | ---: | ---: | ---: |
| Guards / branches / tag checks (`cmp`/`test`/`jcc`) | **26.0%** | 23.1% – 30.6% | 5.45% |
| Register ALU / moves / tag shifts (`shr 48`/`and ~1`) | **20.3%** | 17.5% – 22.9% | 4.19% |
| **Frame-slot loads/stores (`[r13+>=0x58]`)** | **17.7%** | 14.9% – 23.1% | **3.66%** |
| Object/type/dict heap memory loads (`[reg+off]`) | **8.8%** | 6.1% – 10.9% | 1.85% |
| **Inline RC (`own.Dup` / `own.Close`)** | **8.4%** | 6.1% – 9.9% | **1.74%** |
| **Stack spills / `tpl_slot` (`[rsp+off]`)** | **7.1%** | 4.3% – 9.3% | **1.44%** |
| **Dynamic `_PyFb*` / constant-base loads (`[r10+off]`/`movabs`)** | **6.5%** | 5.3% – 7.7% | **1.36%** |
| Call dispatch / `tstate` (`[r12+off]`, `jmp [r11+rax]`) | **2.2%** | 0.9% – 4.0% | 0.47% |
| C-helper `call` instructions | **1.8%** | 0.7% – 3.8% | 0.34% |
| Frame header writes (`[r13+<0x58]`, incl. `instr_ptr`) | **1.3%** | 0.5% – 1.7% | 0.27% |

Four concrete, universal codegen wastes jump straight off the live x86-64 disassembly:

1. **35-Instruction / 150-Byte `GlobalRead.Builtin` / `Module` Pointer-Chase on EVERY Execution** (observed identically in `sympy::Basic.compare`, `docutils::NodeVisitor.dispatch_visit`, `argparse::_ActionsContainer.__init__`, `pprint::_safe_repr`):
   ```asm
   ; sympy::Basic.compare (+0x159c) & docutils::NodeVisitor.dispatch_visit (+0x0214):
   +0x159c: movabs r10, 0x5d92939f430      ; runtime pointer to _PyFbGlobal!
   +0x15a6: mov    eax, [r10+0x10]         ; load globals_version from RAM
   +0x15aa: test   rax, rax ; je +0x3529
   +0x15b3: mov    ecx, [r10+0x14]         ; load builtins_version from RAM
   +0x15b7: test   rcx, rcx ; je +0x3529
   +0x15c0: mov    edx, [r10+0x18]         ; load index from RAM
   +0x15c4: mov    rsi, [r13+0x18]         ; frame->f_globals
   +0x15c8: mov    rsi, [rsi+0x20]         ; globals->ma_keys
   +0x15cc: mov    edi, [rsi+0xc]          ; globals->dk_version
   +0x15cf: cmp    rdi, rax ; jne +0x3529  ; (2.1% of fn)
   +0x15d8: mov    rax, [r13+0x10]         ; frame->f_funcobj
   +0x15dc: mov    rax, [rax+0x18]         ; func->func_builtins
   +0x15e0: mov    r8,  [rax+0x8]          ; builtins->ob_type
   +0x15e4: movabs r11, &PyDict_Type ; cmp r8, r11 ; jne +0x3529
   +0x15f7: mov    rax, [rax+0x20]         ; builtins->ma_keys
   ; ... followed by dk_version cmp, dk_nentries bounds check, runtime (1<<log2_index_bytes)+0x20+idx*16,
   ;     NULL check, test [rip+owned_mask], inc DWORD [rcx], mov [r13+0x80], rcx!
   ```
   A `PyDict_Watch`-guarded baked constant reduces **35 insns / 11 loads / 7 branches / ~150 B** to **1 `movabs`** (0 branches, 0 loads, 0 RC if immortal/borrowed).

2. **Redundant Frame-Slot Round-Trips (`24.8%` of JIT-M in `[r13]` + `[rsp]`) & Back-to-Back Duplicate Zero Stores:**
   ```asm
   ; dulwich::_CommitTimeQueue.next (+0x1cde..+0x1d3c):
   +0x1cde: mov QWORD PTR [r13+0xc0], 0x0
   +0x1ce9: mov QWORD PTR [r13+0xc0], 0x0   ; <-- LITERALLY IDENTICAL BACK-TO-BACK ZERO STORE!
   +0x1cf4: mov rax, [r13+0xc8]
   +0x1cfb: mov [r13+0xc0], rbx             ; <-- immediately overwrites the 0!
   ...
   +0x1d3c: mov rax, [r13+0xc0]             ; <-- reloads rbx across block boundary! (6.1% of fn)

   ; sqlglot::Expression.__hash__ (+0x0ae2..+0x0af3):
   +0x0ae2: mov [rsp+0x10], rax             ; spill rax to tpl_slot
   +0x0ae7: mov rax, [r13+0x80]             ; load old slot
   +0x0aee: mov rcx, [rsp+0x10]             ; IMMEDIATELY reload what was just spilled!
   +0x0af3: mov [r13+0x80], rcx             ; store to frame slot (4.5% of fn)
   ```
   In just the top 40 compiled functions per app, we counted **341 duplicate zero stores in `sqlalchemy`, 177 in `docutils`, 169 in `sympy`, 150 in `argparse`, 112 in `sqlglot`**.

3. **Eager `frame->instr_ptr` Publishing (`movabs r11, imm64; mov [r13+0x30], r11`, 14 bytes each):** Emitted **2,077 times** in the top 40 functions of `sqlalchemy`, **1,499** in `sympy`, **1,456** in `argparse`, **1,241** in `docutils` — bloating hot code (`78–104 B/word`; single functions like `argparse::_parse_known_args` = **64.9 KB**, `pprint::_safe_repr` = **59.4 KB**, `sqlalchemy::_instance` = **35.6 KB**, each exceeding the entire 32 KB L1i cache!). A cold PC→word side table eliminates every hot `instr_ptr` store.

4. **Inline `own.Dup`/`own.Close` (`8.4%` of JIT-M everywhere):** Every temporary slot store/clear emits `test reg, reg; je; test [rip+owned_mask], reg; jne; inc/dec [reg]; je cold` — even for borrowed locals, constants, and values proven dead/uncounted across basic blocks.

---

### Pattern 2: Python-to-Python Call Overhead (`14.5%` `Calls` + `4.76%` `ir_tail_*`) & Why 99.1% of Calls Aren't Inlined

Measuring `-X method_dump=cfg` across 6 diverse real-world apps (`django`, `sqlalchemy`, `dulwich`, `sqlglot`, `docutils`, `sympy`):

| App | Compiled Units | Total PyCalls | `Call.Exact` + `BoundExact` | **Actually Inlined** | % of Exact | **% of ALL PyCalls** |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `django_template` | 70 | 271 | 145 | **1** | 0.7% | **0.4%** |
| `sqlalchemy_declarative` | 231 | 591 | 295 | **3** | 1.0% | **0.5%** |
| `dulwich_log` | 66 | 148 | 99 | **1** | 1.0% | **0.7%** |
| `sqlglot_optimize` | 129 | 288 | 170 | **0** | 0.0% | **0.0%** |
| `docutils` | 354 | 995 | 541 | **17** | 3.1% | **1.7%** |
| `sympy_expand` | 148 | 351 | 166 | **1** | 0.6% | **0.3%** |
| **6-APP TOTAL** | **998** | **2,644** | **1,416 (53.6%)** | **23** | **1.6%** | **0.9%** |

**Why `method_inline.c` rejects 98.4% of `Call.Exact`/`BoundExact` (and 100% of the other 46.4%):**
- Inspecting `Python/method_inline.c:350–665`: `MJ_INLINE_MAX_WORDS = 32`, AND `can_inline_pure_word()` immediately returns `0` on **ANY** op with `info->lowering != _PyJIT_LOWER_MACHINE || info->held != 0 || info->ncases > 1` or `_PyJitOp_IsHeapStore` — meaning **any C call (even `len`, `isinstance`, dict/list subscript, `Build.*`, `GetAttr.Generic`), any allocation, any exception table, any default arg, any `*args`/`**kwargs`/kwonly, or any `Call.PolyExact`/`Call.Init`** disqualifies the callee! Because `method_inline.c` cannot materialize a virtual callee frame mid-body on a C call or exception.

**What non-inlined calls cost (`perf annotate` smoking guns):**
- **`_PyThreadState_PushFrameUnchecked` (`0.43%` 10-app mean; `1.87%` `pprint`):** **96.3% of the function is a scalar 8-byte zeroing loop!**
  ```asm
   0.37% : mov QWORD PTR [rax], 0x0
  90.00% : add rax, 0x8
   2.60% : cmp rax, rdx
   3.34% : jne _PyThreadState_PushFrameUnchecked+0x30
  ```
- **`_PyRop_RetireFixed` (`0.86%` 10-app mean, 10/10 apps; `3.65%` `pprint`):** **81.4% of the function linearly scans every frame slot testing for NULL/immortal!**
  ```asm
   3.04% : mov  rdi, [rax]
  54.18% : test rdi, rdi              ; <-- majority of slots are already NULL!
   0.76% : je   +0x69
   0.38% : mov  QWORD PTR [rax], 0x0
   3.40% : test rdi, rcx              ; immortal/tag check
   2.05% : jne  +0x69
   0.00% : sub  DWORD PTR [rdi], 0x1
  10.96% : je   _PyRop_RetireFixed+0xe8
  ```
- **`call_bind_simple` (`0.52%`) & `_PyEval_VectorValue` (`0.51%`):** **16.4%** and **10.4%** respectively in the exact same scalar frame-slot zeroing loop, plus `20%` frame-pointer spilling (`[rbp-0x70]`) and arg-count/default checks.
- **`_PyRop_CallNative` (`0.53%`, 10/10 apps):** `11.4%` on entry (`endbr64` L1i miss) + `11.4%` gathering/storing args `[r8+rdi*8] -> [rbx+r13*8]`.
- **`ir_tail_*` (`4.76%` 10-app mean; `10.58%` `sqlalchemy`, `8.63%` `docutils`, `6.36%` `pprint`, `5.60%` `sqlglot`):** Dominated by unlowered generator yield/resume/return (`ir_tail_Out_ForIter_Gen_entry`, `ir_tail_gen_return`, `ir_tail_Out_Yield_Ordinary_entry`), uncompiled cold callees (`ir_tail_start_frame`, `ir_tail_Call_Exact`, `ir_tail_Return_Empty`), and generic loops.

---

### Pattern 3: Allocation / Deallocation / GC Churn (`15.5%` of Real Apps — DWARF Object-Type Attribution)

Across all 10 apps, `Mem/GC` is **15.54%** (`10.7%–19.6%` on EVERY app). Direct top symbols across 10 apps: `mi_free_ex` (`1.22%`), `_PyObject_MiMalloc` (`1.08%`), `tuple_dealloc` (`1.00%`), `mi_heap_malloc` (`0.97%`), `py_dealloc` (`0.89%`), `_Py_Dealloc` (`0.82%`), `PyObject_GC_UnTrack` (`0.69%`), `list_dealloc` (`0.51%`), `_PyRop_TupleAlloc` (`0.43%`), `gc_collect_main` (`0.41%`), `tuple_alloc` (`0.40%`), `_PyMem_MiMalloc` (`0.36%`), `PyList_New` (`0.34%`), `_PyObject_GC_New` (`0.33%`), `_PyGC_VisitDecref` (`0.32%`).

**5-App DWARF Callgraph Attribution (`django`, `sqlalchemy`, `dulwich`, `sqlglot`, `docutils`):**

| Object Type / Source | Share of Alloc/Dealloc/GC | Top Apps | Primary Root Cause |
| --- | ---: | --- | --- |
| **1. `jit/compiler` allocs** | **17.7%** | `sqlglot`, `django`, `sqlalchemy` | Warmup compilation & IR zone churn |
| **2. `tuple`** | **16.8%** | `sqlalchemy`, `sqlglot`, `django`, `docutils` | Multi-value returns, `*args`, dict/set composite keys, `tuple_dealloc` + unconditional `PyObject_GC_UnTrack` & `_PyRop_TupleTrack` (`1.11%`!) |
| **3. `user_instance`** | **9.2%** | `django`, `dulwich`, `docutils` | AST/ORM/node objects; `py_dealloc` (`0.89%`) + `_Py_Dealloc` (`0.82%`) |
| **4. `list`** | **9.1%** | `sqlglot`, `django`, `docutils` | Short-lived comprehension/collector lists (`list_dealloc` `0.51%`, `PyList_New` `0.34%`) |
| **5. `gc_cycle_collect`** | **9.0%** | `docutils`, `django`, `sqlglot` | Cyclic GC triggered by huge volume of tracked short-lived tuples/lists/instances! |
| **6. `frame/gen`** | **7.7%** | `dulwich`, `docutils`, `sqlalchemy` | Generator objects & frame chunks |
| **7. `dict/keys`** | **6.5%** | `sqlglot`, `docutils`, `sqlalchemy` | Instance `__dict__`, kwargs dicts, temporary maps |
| **8. `str/unicode`** | **5.5%** | `dulwich`, `docutils`, `sqlalchemy` | Slices, f-strings, concats |
| **9. `iter/slice/deque` + `func/method/cell`** | **9.0%** | `dulwich`, `sqlglot`, `sqlalchemy` | Bound methods, closures, iterators |
| **10. `set` + other** | **9.5%** | `sqlalchemy`, `django` | Temporary sets & misc |

**`perf annotate` smoking guns inside `py_dealloc` & `tuple_dealloc`:**
- **`py_dealloc` (`django`, 63 samples):** **`30.1%`** on `test BYTE [rax+0xa9], 0x40` (`TPFLAGS_HAVE_GC` cache miss), **`20.7%`** on `_Py_CHECK_C_STACK_MARGIN` (`sub rdx, [r8+0x3d8]; cmp rdx, 0x7fff; jle`), **`11.1%`** on trashcan/finalizer check — executed on EVERY freed object!
- **`tuple_dealloc` (`pprint`, 276 samples):** Unconditional `call PyObject_GC_UnTrack` (`9.8%` around call), **`15.2%`** zeroing dead tuple slots `[rbx+rax*8+0x20] = 0`, **`20.7%`** TLS freelist depth check (`cmp rdx, 0x7cf`).

---

### Pattern 4: Containers & Strings (`28.3%` `Cont/Op`) — Irreducible C Kernel Floor vs Avoidable VM Work

Classifying every non-JIT symbol across all 10 apps (`cont_decomposition.json`):

| App | `Cont + Other` | **Irreducible C-Kernel Floor** | **Avoidable `Cont/Op`** | **Total Addressable (`100% − Floor`)** |
| --- | ---: | ---: | ---: | ---: |
| `sympy_expand` | 34.1% | **2.2%** | 20.5% | **97.8%** |
| `sqlglot_optimize` | 27.7% | **2.4%** | 15.1% | **97.6%** |
| `argparse_many_optionals` | 32.4% | **3.8%** | 19.8% | **96.2%** |
| `django_template` | 25.8% | **4.5%** | 12.5% | **95.5%** |
| `tomli_loads` | 44.0% | **4.6%** | 32.7% | **95.4%** |
| `pprint_pformat` | 31.3% | **6.5%** | 17.0% | **93.5%** |
| `sqlalchemy_declarative` | 33.1% | **7.8%** | 16.3% | **92.2%** |
| `docutils` | 35.1% | **12.7%** (`sre` 6.7%) | 14.8% | **87.3%** |
| `dulwich_log` | 39.6% | **15.4%** (`zlib`/libc) | 12.7% | **84.6%** |
| `mako` | 57.0% | **38.9%** (`replace`/`join`) | 14.5% | **61.1%** |
| **10-APP MEAN** | **36.0%** | **9.9%** | **17.6%** | **90.1%** |

**What actually sits inside the `17.6%` Avoidable `Cont/Op` (10-app mean):**
1. **Dict hash lookup & insert (`5.72%`):** `unicodekeys_lookup_unicode` (`1.12%`, 9/10 apps — `perf annotate` shows `11.7%` comparing keys + `4.8%` hash compare after call setup), `_Py_dict_lookup` (`0.54%`, 10/10), `insertdict` (`0.50%`, 9/10), `dict_lookup_general` (`0.38%`), etc.
2. **Generic VM op dispatch (`3.88%`):** `_PyValue_Hash` (`0.51%`), `_PyValue_Str` (`0.36%`), `_PyRop_*` container/subscript/binary/iter bridges.
3. **List / tuple / deque / string VM helpers (`3.29%`):** `_PyRop_TupleTrack` (`0.42%`), `_PyRop_EqualStrings` (`0.33%`), `deque_append`/`dequeiter_next` (`0.65%`), `_PyUnicode_FormatValue` (`0.30%`), `_PyRop_UnicodeAsciiChar` (`0.29%`).
4. **Set lookup (`1.18%`):** `set_lookkey` (`0.71%`), `_PySet_Contains` (`0.29%`).
5. **Type / `isinstance` checks (`1.47%` total across buckets):** `PyType_IsSubtype` (`0.54%`, 9/10 apps), `_PyType_HasObjectClass` (`0.49%`, 7/10), `_PyRop_Bind_builtins_isinstance` (`0.41%`, `2.22%` in `sqlglot`!).

And in **`Attr Lookup` (`7.0%` mean; `13.7%` `docutils`, `11.8%` `sqlalchemy`, `10.9%` `sympy`)**: `generic_getattr_value` (`1.88%`, 9/10 apps) spends **`26.4%`** on L1 Way-0 misses, **`17.0%`** on split/combined dict checks, **`10.7%`** on refcount inc, AND still emits a **`fs:0x28` stack canary** (same in `_Py_type_getattro_impl`, `0.62%`).

---

## Step 3: Rigorous Amdahl Budget — Path to `2.00×` (`0.50×`) on Real-World Python

- **Required runtime cut to reach `0.50×` (`2.00×` faster than CPython):**
  - From 8-core-app baseline (`0.818×` / `1.22×`): **`−38.9%`** of current cycles.
  - From full 16-app baseline (`0.906×` / `1.10×`): **`−44.8%`** of current cycles.
- **Theoretical C-kernel floor:** **`9.9%`** across 10 apps (`90.1%` addressable) — so `2.00×` is well inside Amdahl's physical ceiling, **but ONLY if we pull ALL 6 broad levers below** (no single lever exceeds ~10%).

### Bottom-Up 6-Lever Amdahl Budget (Non-Overlapping Surfaces)

| # | Big General Lever | Concrete Architectural Mechanism | Current Cycle Share | Realistic Capture | **Wall-Time Cut** | Cumul. (8-app `0.818×`→) | Cumul. (16-app `0.906×`→) |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| **1** | **Optimizing Tier-2 Method JIT (CFG SSA + Code Size)** | Dict-watchpoint baked `GlobalRead` (35 insns→1 `movabs`); baked `_PyFb*` constants w/ deopt; cross-block regalloc & borrowed-RC elision; side-table `instr_ptr`; dead zero-store DCE; hot/cold arena split (cut code ~50%, recover L1i/iTLB IPC) | `18.1%` `JIT-M` + `3.0%` L1i/iTLB IPC | 45% | **−9.5%** | `0.740×` (1.35×) | `0.820×` (1.22×) |
| **2** | **Real Method-JIT Inlining & Zero-Overhead Call/Frame ABI** | Side-effect-capable inliner w/ lazy `vframe` materialization (0.9%→40%+ of PyCalls, incl. `PolyExact`/`Call.Init`/defaults); kill scalar zero-loop (`PushFrame`) & NULL-scan (`RetireFixed`) via live-slot/SIMD init; native generator yield/resume (slashing `ir_tail_*` `4.76%`→`<1%`) | `14.5%` `Calls` + `1.5%` JIT-M dispatch | 55% | **−8.8%** | `0.668×` (1.50×) | `0.740×` (1.35×) |
| **3** | **Inline Containers, Dict/Set, Strings & O(1) `isinstance`** | Inline exact-`str`/`int` dict probe (interned-ptr fast path); HotSpot/V8 primary-supers O(1) `isinstance` display; inline ASCII str/bitmap-set/list/deque ops; unboxed int/float & shape-typed container specialization | `17.6%` Avoid `Cont/Op` + `1.5%` `Other` VM | 40% | **−7.6%** | `0.606×` (1.65×) | `0.671×` (1.49×) |
| **4** | **Allocation Sinking, Lazy GC-Track & Fast Alloc/Dealloc** | Escape analysis + scalar replacement for short-lived tuples/iters/methods/lists (unlocked by Lever 2 inlining!); skip GC-track/untrack on atomic-element tuples/lists (`−1.11%` + fewer GC cycles); inline bump/freelist fast path + leaf `tp_dealloc` skipping C-stack margin/trashcan | `14.2%` runtime `Mem/GC` | 45% | **−6.4%** | `0.554×` (1.81×) | `0.613×` (1.63×) |
| **5** | **Inline Megamorphic Attr + Shape/Property Specialization** | Inline L1 megamorphic cache probe in JIT IR (no C call, no stack canary, no vframe flush); shape-based inline instance storage + `_PyShape.uncounted_mask` zero-RC numeric fields; inline `type_getattro` & `@property` | `7.0%` `Attr` | 60% | **−4.2%** | `0.519×` (1.93×) | `0.575×` (1.74×) |
| **6** | **Two-Tier Compilation Hygiene (Fast Baseline + Selective Tier-2)** | Ultra-compact Tier-1 baseline (no 4.5 MB bloat, fast startup) + profile-guided Tier-2 CFG optimizer only on top hot call-trees (unifying loop optimization into CFG Tier-2, eliminating Trace-JIT thrash/overhead on `docutils`/`argparse`) | `4.3%` `Compile` + `1.3%` comp. allocs | 57% | **−3.2%** | **`0.493×` (2.03×)** | **`0.546×` (1.83×)** |
| — | **Cross-Lever Synergy** | Inlining (L2) unlocks deeper escape analysis (L4), cross-call type/dict/RC folding (L1/L3), & eliminates remaining `Other` VM bridges (`~7%`) | residual `7.1%` | ~30–40% | **−2.5% to −4.5%** | **`~0.46×` (2.17×)** | **`~0.50×` (2.00×)** |
| — | *Irreducible C-Kernel Floor* | `sqlite3`, `zlib`, `sre`, `str.replace`/`join`, `libc` memcpy | *`9.9%`* | *0%* | *0.0%* | — | — |

### Strategic Bottom Line (Recommended Sequencing)

1. **Stop treating Trace JIT as the primary real-world engine** (`3.2%` of cycles, `−0.7%` on 16 apps). The **Method JIT** executes 86% of real-world JIT cycles — it needs to graduate from a template-expanding per-block emitter into a **real Tier-2 CFG SSA optimizer** (or split cleanly into compact Tier-1 + optimizing Tier-2).
2. **Wave 1 (Fastest Broad Payback, ~12–15% across all 16 apps):**
   - Dict-watchpoint baked `GlobalRead` + baked `_PyFb*` immediates + side-table `instr_ptr` + dead zero-store DCE (immediately shrinks hot code ~35–45%, fixing the `docutils`/`argparse`/`pprint` L1i/iTLB regressions!).
   - Kill scalar zeroing/scanning in `PushFrameUnchecked` / `RetireFixed` / `call_bind_simple` + native generator yield/return lowering.
   - Lazy GC-tracking for atomic tuples + leaf `py_dealloc` fast path + inline L1 megamorphic attr probe + O(1) `isinstance`.
3. **Wave 2 (The Structural Leap to `2.00×`, next ~25–30%):**
   - **Generalized Method-JIT inlining** (side-effect-capable via lazy `vframe` materialization, lifting inlining from `0.9%` → `40%+` of Python calls).
   - **Cross-block CFG SSA passes** (cross-block regalloc, type-fact propagation, borrowed-RC elision, and **escape analysis / allocation sinking** across inlined call trees).
   - **Inline exact dict/container/string fast paths** directly in Tier-2 IR.
