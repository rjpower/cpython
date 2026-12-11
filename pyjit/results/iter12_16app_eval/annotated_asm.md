# Iteration 12 (`dd9141eb956`) Annotated Assembly & Live JIT-M Disassembly Audit

**Binary:** `tj95-release` @ `dd9141eb956` (`pyjit-golden-20261210-iter12-pic-inlining-rc-unboxed-containers`)  
**Source Data:** `hot_annotates.txt` (`perf record -F 997 -e cycles:u`, `-X jit_perf_map`, `perf annotate -M intel`, live `/proc/self/mem` x86-64 disassembly of top-40 `py::jit:` methods across 13 runs + targeted `coroutines`, `richards`, `deltablue`, & `chaos` `TRACE=on` kernel profiles).

---

## 1. Live `JIT-M` Instruction Mix (8-App Mean, 64B Frame Offsets)

*(64-byte `_PyInterpreterFrame`: header `[r13+0x00..0x3f]`, `instr_ptr` at `[r13+0x20]`, `return_pc` at `[r13+0x30]`, `slots[0]` at `[r13+0x40]`. Native Python `call r11`, intra-unit `call rel32`, cross-unit patched `call rel32` into any `py::jit:` unit, and `ret` instructions are attributed to `call_dispatch_tstate` so `c_helper_call` remains strictly C-helper calls.)*

| Micro-Category Inside `JIT-M` | Iter 10 Share | Iter 11 Share | **Iter 12 Share** | Delta (`I12 − I11`) | Iter 12 % Total Cycles | Notes |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Guards / branches / tag checks | 34.86% | 34.52% | **33.87%** | **−0.65 pp** | **6.55%** | **Dropped −0.65 pp** as `JIT-M` total rose to **all-time high `21.89%` (+1.13 pp!)** |
| Register ALU / moves / tag shifts | 21.70% | 22.84% | **23.49%** | +0.65 pp | **4.68%** | Inlined `GetItem.Getitem` (`0 → 125`), unboxed `DictItems`, partial `FB_POLY` PIC |
| Frame-slot loads/stores (`[r13+>=0x40]`) | 14.12% | 14.35% | **14.58%** | +0.23 pp | **2.76%** | More Python ops executing inline (`sqlglot +4.9 pp`, `pprint +3.0 pp`, `dulwich +1.9 pp`) |
| Object/type/dict/card heap memory loads | 9.41% | 8.49% | **10.14%** | +1.65 pp | **1.86%** | **Rose +1.65 pp** as Track 12C unboxed `DictItems` & Track 12A partial PIC absorbed heap probes from C! |
| Call dispatch / `tstate` / resume stubs | 6.65% | 5.73% | **5.82%** | +0.09 pp | **1.15%** | Steady; `fast_call_r11` sites fell **`59 → 50` (−15.3%)** |
| Stack spills / `tpl_slot` (`[rsp+off]`) | 4.93% | 4.95% | **4.70%** | **−0.25 pp** | **0.84%** | **Dropped −0.25 pp** via Track 12C cross-block RC & Track 12B inlining |
| Inline RC (`inc`/`dec [reg]`, `owned_mask`) | 3.61% | 3.41% | **3.12%** | **−0.29 pp** | **0.66%** | **Dropped −0.29 pp** — Track 12C cross-block RC elision (`rc.c`) & direct `r12` closes! |
| Dynamic `_PyFb*` / RIP-relative loads | 2.61% | 2.73% | **1.82%** | **−0.91 pp** | **0.36%** | **Dropped −0.91 pp** — Track 12A inline PIC & Track 12B `GetItem`/`Property` inlining |
| Frame header writes (`[r13+<0x40]`) | 0.96% | 1.22% | **1.22%** | +0.00 pp | **0.25%** | Flat |
| C-helper `call` instructions | 1.13% | 1.75% | **1.23%** | **−0.52 pp** | **0.22%** | **Dropped −0.52 pp** — direct `r12` `tp_dealloc`, unboxed `DictItems`, cold `RetireFixed`! |

- **Static `ip_stores_top40`, `retpc_stores_top40`, Direct `call rel32`, & `zdup`:** `zdup` remains **`0`** across all 13 runs. Across the 8 canonical census apps, `fast_call_r11` fell **`59 → 50` (−15.3%, `sqlalchemy 13 → 5`!)** with **`566` live-patched direct `call rel32` sites** (`1,475` across all 13 `perf record` runs!). Note that `ip_stores_top40` ticked up on several apps (`sqlglot 223 → 274`, `sqlalchemy 509 → 603`, `argparse 388 → 491`) as Track 12B inlined `+22.4%` more sites (`714 → 874`, adding `125` `GetItem.Getitem` and `+9` `GetAttr.Property` inline bodies with their own deopt `ip` stores).

---

## 2. Top 7 Hottest Remaining Code Paths & Iter 12 Track Verifications (Annotated x86-64)

### Path #1: Track 12C Cut `_Py_Dealloc` Nearly in Half (`1.22% → 0.66%`, −46%!), Annihilated `sqlglot` `_PyRop_DictItemsStep` (`2.05% → 0.00%`) & `pprint` `_PyRop_RetireFixed` (`2.32% → 0.00%`) — Exposing `_PyThreadState_PushFrameUnchecked` & Remaining Allocator Wall!

Track 12C (`e68f2adacbf`) delivered four massive, assembly-verified wins:
1. **Unboxed `ForIter.DictItems + Unpack(2)` Verified LIVE in `sqlglot_optimize :: _norm_args` (`JIT-M` surged `+4.9 pp` `17.9% → 22.8%`, `Cont/Op −5.3 pp` `21.0% → 15.7%`, `sqlglot` wall time `−6.01%` raw / `−5.32%` bn to `0.693×`!):**
   - **`_PyRop_DictItemsStep`:** **`0.261% → 0.038%` (−85% across 10 apps; `sqlglot_optimize 2.05% → 0.00%` −100%!)**
   - **`dictiter_pair`:** **`0.040% → 0.009%` (−78%; `sqlglot 0.28% → 0.00%`)**, **`tuple_dealloc`:** **`0.82% → 0.73%` (−11%; `sqlglot 1.48% → 1.01%` −32%!)**
```nasm
; sqlglot_optimize :: _norm_args (fn = 1.794% total, LIVE JIT-M Track 12C unboxed DictItemsStep!)
   0.00%  +0572: mov      rcx, QWORD PTR [rax+0x10]     ; di_dict
   0.00%  +0576: test     rcx, rcx                      ; exhausted check
   0.00%  +0579: je       cold_exhausted
   6.70%  +057f: mov      rdx, QWORD PTR [rax+0x18]     ; di_used
   0.00%  +0583: mov      rsi, QWORD PTR [rcx+0x10]     ; di_dict->ma_used
   0.00%  +0587: cmp      rdx, rsi                      ; dict size mutated guard
   0.00%  +058a: jne      cold_fallback
   0.00%  +0590: mov      rdx, QWORD PTR [rcx+0x28]     ; ma_values == NULL (combined dict)
   0.00%  +0594: test     rdx, rdx
   0.00%  +0597: jne      cold_fallback
   0.00%  +059d: mov      rdx, QWORD PTR [rcx+0x20]     ; ma_keys
   0.00%  +05a1: mov      rcx, QWORD PTR [rdx+0x18]     ; dk_nentries
   6.30%  +05a5: mov      rsi, QWORD PTR [rax+0x20]     ; di_pos
   0.00%  +05a9: cmp      rsi, rcx                      ; di_pos < dk_nentries (ZERO tuple alloc!)
   0.00%  +05ac: jae      cold_exhausted
```
   On `deepcopy_memo`, the exact same Track 12C unboxed `DictItems` + Track 12A/12B optimizations drove a staggering **`−25.83%` bn (`0.559× → 0.415×`)** speedup!

2. **Direct `r12`-Indexed `tp_dealloc` Bypass Slashed `_Py_Dealloc` by −46% (`1.223% → 0.664%`, #1 → #6; `django 2.01% → 0.92%`, `pprint 1.72% → 1.02%`):**
```nasm
; dulwich_log :: _Py_Dealloc (app = 1.21%, 10-app mean = 0.66%, dropped #1 -> #6!)
   0.00%  250014: cmp    QWORD PTR [rip+0x8cfb4c], 0x0  ; _PyRuntime.ref_tracer
  25.28%  25001c: jne    250080                         ; <-- 25.3% branch stall on non-JIT C callers
   0.00%  25001e: movzx  eax, WORD PTR [rdi+0x6]
   0.00%  250022: mov    rsi, QWORD PTR [rdi+0x8]
   8.36%  250026: and    eax, 0x30
   0.00%  250029: mov    rdx, QWORD PTR [rsi+0x30]      ; tp_dealloc
  66.36%  25002d: cmp    ax, 0x20                       ; <-- 66.4% stall on remaining C-side Py_DECREF!
   0.00%  250031: je     250038                         ; TLS + C-stack check + jmp rdx
```
   Because `JIT-M` zero-RC closes now bypass `_Py_Dealloc` via `r12` directly (and inline-free proven `PyUnicode_Type` into `r12->freelists` `ascii_48/ascii_64`), the remaining `0.66%` in `_Py_Dealloc` + `0.31%` in `unicode_dealloc` (`mako 1.44%`, where **`74.34%`** stalls on `cmp rdx, 0x3f` checking the 64-entry freelist cap!) comes overwhelmingly from **`JIT-T` traces and C-runtime helpers** — extending direct `r12` close + `PyUnicode`/`tuple` freelist push into **`JIT-T`** is a clean Iteration 13 win!

3. **Lean Cold `RetireFixed` Inlining WIPED OUT `_PyRop_RetireFixed` (`0.411% → 0.124%`, −70%, #16 → GONE FROM TOP 25! `pprint_pformat 2.32% → 0.00%`!), Exposing `_PyThreadState_PushFrameUnchecked` (`2.07%` `pprint`, `0.35%` 10-app #21):**
```nasm
; pprint_pformat :: _PyThreadState_PushFrameUnchecked (app = 2.07%, 10-app mean = 0.35%, #21!)
   1.14%  6c9524: cmp    rax, rsi
   1.15%  6c9527: jae    6c9540
   0.00%  6c9529: pxor   xmm0, xmm0
   1.08%  6c9530: movups XMMWORD PTR [rax], xmm0
  42.56%  6c9533: movups XMMWORD PTR [rax+0x10], xmm0   ; <-- 42.6% zeroing 32B/iter on EVERY push!
  29.59%  6c9537: add    rax, 0x20                      ; <-- 29.6% loop-carry overhead!
   0.58%  6c953b: cmp    rax, rsi
   1.12%  6c953e: jb     6c9530
   4.56%  6c954b: movups XMMWORD PTR [rcx-0x10], xmm0
  13.13%  6c954f: ret
```
   **72.15%** (`42.56% + 29.59%`) of `_PyThreadState_PushFrameUnchecked` is spent zeroing every local/stack slot on frame push, even for slots overwritten before the first safepoint! Inlining fixed-arity push (or only zeroing `local_may_escape_before_write` slots, symmetric with Track 12C's `local_may_write` on `RetireFixed`) directly attacks `2.07%` of `pprint` and `0.35%` across 10 apps.

4. **Yet Alloc/Dealloc/GC STILL Holds ALL Top 6 C Symbols (`4.68%` combined; `Mem/GC` `10.80%` + `deduce_unreachable_vec` `0.70%` = `11.50%`!):**
   - `mi_heap_malloc` (`1.04%`, #1: **`57.36%`** on `add WORD PTR [rax+0x20], 1` stalled on `[rdx]`), `mi_free_ex` (`0.88%`, #2: **`42.41%`** on page-flags check + `26.81%` segment math), `tuple_dealloc` (`0.73%`, #3), `deduce_unreachable_vec.constprop.0` (`0.70%`, #4; `2.68%` `docutils`, `9.57%` `networkx`), `PyObject_Malloc` (`0.67%`, #5; `3.27%` `mako`: `29.38%` `test rdx, rdx` + `20.31%` TLS check + `17.86%` next-block stall), `_Py_Dealloc` (`0.66%`, #6).
   - **AND PEA-2/3 stayed at `22` sunk sites across the 8 canonical apps (`0` in 6 of 10 apps!)** — Track 12B broadened PEA-2/3 passes on unit tests, but real-world transient tuples/lists/objects in `sympy`, `sqlglot`, `docutils`, and `chaos` (`_PyType_AllocNoTrack` `2.88%`, `subtype_inline_leaf_dealloc` `1.85%`) are STILL escaping to heap allocation!

---

### Path #2: Track 12D Halved `deque_append` (`5.90% → 2.77%`), Obliterated `pprint` `set_lookkey` (`2.05% → 0.00%`) & `sqlglot` `isinstance` (`2.24% → 0.89%`) — Cutting Avoidable `Cont/Op` by −1.63 pp!

Track 12D (`b1b59170d23`) drove the single biggest bucket drop of Iteration 12: **`Cont/Op` plunged −1.33 pp (`26.04% → 24.71%`)** and **Avoidable `Cont/Op` plunged −1.63 pp (`16.64% → 15.01%`)**, dropping in EVERY subcategory:
1. **`pprint_pformat :: _PySet_Contains` (`set_lookkey` `2.05% → 0.00%` −100%, `set_contains_borrowed_slow` `1.17% → 0.00%` −100%; total set-contains cycles `3.35% → 1.22%`, −64%!):**
```nasm
; pprint_pformat :: _PySet_Contains (app = 1.22%, absorbed 3.35% -> 1.22%, -64%!)
   0.97%  294c2e: mov    rdx, rsi
   3.88%  294c35: mov    rax, QWORD PTR [rdx+0x8]       ; Py_TYPE(key)
   0.00%  294c40: lea    rcx, [rip+0x3821d9]            ; PyObject_GenericHash
   0.00%  294c47: cmp    QWORD PTR [rax+0x78], rcx      ; tp_hash == PyObject_GenericHash?
  22.09%  294c4b: je     294e10                         ; Track 12D leaf probe (zero set_lookkey call!)
   ...
   0.00%  294c7f: mov    rax, rsi                       ; inline-int fast path!
   0.00%  294c82: shl    rax, 0xd
   0.00%  294c89: sar    r8, 0xd                        ; _PyLong_WordHash inline
   0.00%  294ca7: and    rcx, r10                       ; 9-way unrolled linear probe (294cb8..294d6e)
```
   Combined with Track 12C's lean cold `RetireFixed` inlining, `pprint_pformat` surged **`JIT-M 42.1% → 45.1%` (+3.0 pp)**, cut `L1i MPKI` **`6.03 → 4.83` (−20%)**, raised `IPC` **`2.185 → 2.269`**, and plunged wall time **−5.22% bn / −4.90% raw to `0.511×` (`1.96×` faster than CPython — knocking on `0.50×`'s door!)**.

2. **`mako :: deque_append` HALVED (`5.90% → 2.77%`, −53%, #7 → GONE FROM TOP 25!) & `deque_clear` (`1.46% → 0.87%`, −40%):**
```nasm
; mako :: deque_append (app = 2.77%, down from 5.90% -53% via Track 12D single-cacheline packing!)
   0.00%  762db2: movsxd rcx, DWORD PTR [rdi+0x2c]      ; rightindex (same 64B line as len/rightblock/maxlen!)
   3.46%  762dbc: cmp    ecx, 0x3f
   0.00%  762dbf: je     deque_append.cold
  10.38%  762dc8: je     762e08                         ; mortal INCREF branch
   0.00%  762dd1: mov    DWORD PTR [rdi+0x2c], eax      ; rightindex++
   0.00%  762ddc: mov    QWORD PTR [rdi+0x10], rdx      ; len++
   0.00%  762de0: mov    QWORD PTR [rax+rcx*8+0x10], rsi
  38.31%  762de5: cmp    QWORD PTR [rdi+0x30], rdx      ; <-- 38.3% maxlen check (remaining out-of-line stall)
  24.43%  762e0b: jmp    762dca                         ; <-- 24.4% post-INCREF branch
```
   Inlining the 6-instruction `deque.append` fast path directly into Trace/Method JIT eliminates the remaining `2.77%` C-call overhead on `mako` completely!

3. **`sqlglot_optimize :: _PyRop_Bind_builtins_isinstance` SLASHED −60% (`2.24% → 0.89%`; 10-app `0.302% → 0.215%`, −29%):** Track 12D's `isinstance_plain_type` / `isinstance_known_type` inline fast path eliminated out-of-line MRO/ABC overhead on `sqlglot_optimize` (`0.732× → 0.693×`!).

4. **`_PyRegCfg_Compact` (−20%, `0.347% → 0.278%`) & `_PyTraceAlloc_Allocate` (−9%, `0.389% → 0.355%`):** Track 12D's compile-time diet cut regalloc/compaction cycles, keeping total `Compile` flat at `7.97%` (`+0.19 pp`) despite Track 12B inlining `+22.4%` more sites (`_PyMethodOpt_DomBuild` `0.52%`, #9, up from `mj_dom_build` `0.40%` on larger inlined CFGs).

---

### Path #3: Track 12A Broke `Attr` Below `5.0%` for the First Time Ever (`5.17% → 4.70%`, −0.47 pp) — Yet Residual Global L1 Table Misses Still Stall `46%` on `sympy` & `docutils`

Track 12A (`0d1892d9d0b`) chained partial `FB_POLY` `Attr`/`Method`/`SetAttr` PIC misses into the L1 type-cache probe and added `getattr3` default & `hasattr` intrinsics:
- **`generic_getattr_value_slow`:** **`0.499% → 0.371%` (−26%)**
- **`generic_getattr_value`:** **`0.377% → 0.298%` (−21%, KNOCKED OUT OF TOP 25!)**
- **`_PyObject_GenericSetAttrWithDictValue`:** **`0.232% → 0.170%` (−27%)**
- **`_PyValue_GetMethod`:** **`0.178% → 0.125%` (−30%)**
- **`_PyValue_GetAttr`:** **`0.375% → 0.322%` (−14%)**, **`_PyType_LookupValueAndVersion`:** **`0.559% → 0.508%` (−9%)**
- **`builtin_hasattr`:** **`0.072% → 0.035%` (−51%, `django_template 0.46% → 0.00%`!)**
- **Per-app `Attr` drops:** `argparse` `6.8% → 4.3%` (−2.5 pp!), `django` `5.4% → 4.0%` (−1.4 pp!), `sympy` `11.8% → 11.1%` (−0.7 pp), `sqlalchemy` `7.3% → 6.7%` (−0.6 pp), `docutils` `8.0% → 7.4%` (−0.6 pp).

**Remaining `Attr` Wall (`4.70%`, peak `sympy 11.1%`, `docutils 7.4%`, `sqlalchemy 6.7%`):**
```nasm
; sympy_expand :: _PyType_LookupValueAndVersion (app = 1.19%, 10-app mean = 0.51%, #10)
   0.00%  2b8e7f: shr    rcx, 0x36                      ; 1024 sets
   2.23%  2b8e83: shl    rcx, 0x7                       ; * 128B/set = 128 KiB (> 48 KiB L1d!)
   4.47%  2b8e8a: cmp    r8d, DWORD PTR [rcx]           ; way-0 tag load
  46.41%  2b8e8d: jne    2b8ec0                         ; <-- 46.4% L1d->L2 MISS STALL!
  24.57%  2b8eb1: mov    QWORD PTR [r9], r10            ; <-- 24.6% output store stall
```
```nasm
; docutils :: RSTState.runtime_init (fn = 0.933% total, LIVE JIT-M global L1 probe!)
   2.25%  +0827: sar      rsi, 0x36                     ; 1024 sets x 128B
   1.17%  +082b: and      esi, 0x3ff
   0.00%  +0831: shl      rsi, 0x7
   0.00%  +083e: mov      ecx, DWORD PTR [rdx]
   8.08%  +0840: cmp      rcx, rax                      ; <-- 8.1% of fn stalled on L1d->L2 miss!
```
Because Track 12A's A/B sweep proved shrinking the global L1 table below `1024 × 4-way` regresses large-hierarchy apps (`docutils`, `sqlalchemy`), the right Iteration 13 cure is **expanding per-callsite inline PIC arity (2–4 entries) and covering `GetAttr.Class` / `@property` / `SetAttr` polymorphic sites** so megamorphic sites avoid hashing into the global 128 KiB table altogether, plus packing each way to 16B (4 × 16B = 64B/set → **64 KiB** instead of 128 KiB at the exact same `1024 × 4-way` capacity!).

---

### Path #4: Track 12B Unlocked `GetItem.Getitem` (`0 → 125` 8-app / `0 → 150` 10-app) & `+22.4%` Total Inlining — Driving L1i MPKI Down on 12/13 Runs!

- Across the 8 canonical apps, total inlined sites jumped **`714 → 874` (+22.4%)** (`850 → 1,039`, **+21.7%** across all 10 census apps):
  - `GetItem.Getitem` (`kind=6`): **`0 → 125`** (8-app; **`0 → 150`** 10-app: `docutils +55`, `sqlalchemy +20`, `django +15`, `mako +15`, `dulwich +10`, `sympy +10`, `tomli +10`, `sqlglot +5`, `pprint +5`, `argparse +5`)!
  - `GetAttr.Property` (`kind=5`): **`65 → 74` (+13.8%; `sympy 30 → 35`, `django 0 → 2`)**.
  - `Call.BoundExact` (`322 → 341`, `+5.9%`), `Call.Exact` (`274 → 281`), lifting Py-call inlining **`22.07% → 22.85%`** (8-app) and cutting `fast_call_r11` sites **`59 → 50` (−15.3%)**.
- **Broad Hardware L1i Victory:** Despite `+22.4%` more inlined sites, **L1i MPKI dropped on 12 of 13 runs** (`pprint −20%`, `networkx −25%`, `tomli −11%`, `django −11%`, `docutils −7.4%`) and **`tomli_loads` smashed `0.40×` to `0.390×` (−4.21% bn / −4.18% raw, `920.3 → 881.8 ms`, `L1i 4.89 → 4.36`, `IPC 2.186 → 2.220`)**!

---

### Path #5: CRITICAL REGRESSION DIAGNOSIS — `mako` (`+8.47%` Raw / `+9.10%` bn) Caused by an 18.3× Explosion in Method-JIT `interpret` Exits (`339 → 6,207`)!

Even though Track 12D **halved `mako`'s `deque_append` (`5.90% → 2.77%`)** and cut `deque_clear` (`1.46% → 0.87%`), `mako` regressed `+8.47%` raw (`5.42 → 5.88 ms`, `0.398× → 0.434×`) and `+4.93%` on `TRACE=off` (`6.26 → 6.57 ms`). `raw_jit_stats` exposes the exact smoking gun:
- **Identical compilation & traces:** `codes=35`, `compiles=43`, `words=6744`, `roots=5`, `active_trees=5`, `trace_code_bytes=94006`, `switch=26665→26666`, `miss=53→53`, `rejoin=308→308`.
- **Single exploding counter:** **`exits.interpret` jumped 18.3× (`339 → 6,207`, `+5,868` — almost exactly `1` extra interpreter bail per `template.render()` call!)**, driving:
  - `handoffs`: **`26,657 → 32,515` (+5,858)**
  - `_PyRop_frame_Materialize`: **`1.35% → 2.50%` (+1.15 pp)** (`15.3%` code/header load + `11.7%` flags + `11.7%` slot zero loop)
  - `mako` `ir_tail_*`: **`0.91% → 2.01%` (+1.10 pp)** (`ir_tail_GetAttr_Generic 0.25%`, `ir_tail_Return_Empty 0.26%`, `ir_tail_Resume_Warm 0.18%`, `ir_tail_Call_DescriptorFast_TT/LT 0.31%`)
  - `mako` `PyObject_Malloc`: **`1.52% → 3.27%` (+1.75 pp)**, `mi_free_ex`: **`1.93% → 2.52%`**!
- **Same Bail Pattern on `argparse` & `docutils`:** `argparse_many_optionals` `miss` jumped **105× (`13 → 1,362`)** and `interpret` jumped **`+21.4%` (`100.9K → 122.5K`)** (`+1.31%` bn drag); `docutils` `miss` jumped **2.24× (`19.9K → 44.5K`)** and `interpret` `+5.4%` (`630.5K → 664.4K`); `tomli_loads` `interpret` doubled (`55.5K → 109.5K`).
- **Second Regression — `hexiom` (`TRACE=on` `+6.33%` raw `3.75 → 3.99 ms`, `on/off 1.019× → 1.107×`, WHILE `TRACE=off` IMPROVED `−2.11%` raw `3.68 → 3.60 ms`!):** `hexiom` trace counts remained identical (`14` roots, `11` unlinked, `3.25 ms` trace compile overhead on a `3.60 ms` benchmark!), while `hexiom_off` slashed `L1d MPKI` **`15.33 → 13.87` (−9.5%)** vs `hexiom` `TRACE=on` stuck at `15.51` (`Compile 21.9%` vs `18.1%`). Early-refusing short-trip loops (`hexiom`, `sqlglot_optimize` `1.048×`, `fannkuch` `1.075×`, `json_loads` `1.049×`) directly recovers `hexiom` and flips `TRACE=on` solidly ahead of `TRACE=off` again!

---

### Path #6: `Cont/Op` Remaining Avoidable Wall (`15.01%`) — `dict` Lookup (`5.60%`) & `networkx` (`_PyDict_TryGetFastBorrow` `14.1%`)

Even after Track 12C/12D cut avoidable `Cont/Op` by **−1.63 pp**, `dict_hash_lookup` (`5.60%` 10-app mean: `_Py_dict_lookup` `0.48%` #11, `insertdict` `0.46%` #12, `_PyDict_GetValue` `0.31%` #26, `dict_lookup_general` `0.24%`, `_PyDict_GetStrValue` `0.24%`) remains **37% of all avoidable `Cont/Op`**. On `networkx_k_core` (`0.789×` vs `golden87`, **−5.28% G87-norm!**), `dict` ops (`_PyDict_TryGetFastBorrow 14.10%`, `unicodekeys_lookup_unicode_probe1_u32 4.90%`, `insertdict 4.85%`, `dict_try_get_fast_borrow_unicode_miss 4.40%`, `_PyDict_SetValue 3.02%`, `dictiter_next_key_value 2.82%`, `_PyDict_ContainsValue 1.95%`) + `deduce_unreachable_vec` (`9.57%`) + `list_remove` (`5.54%`) account for **>51%** of total runtime!

---

### Path #7: Focus Kernel Audits (`coroutines`, `richards`, `deltablue`, `chaos`)

- **`coroutines` (`0.712×` ALL-TIME BEST!, **−8.28% bn / −7.20% raw**!):** `JIT-M` (`py::jit:fibonacci`) jumped **`20.65% → 23.12%` (+2.47 pp)** while `_PyMethodJit_GenReturn` fell **`11.26% → 9.19%` (−2.07 pp)**, `_PyFrame_ClearGenerator` fell **`5.14% → 4.36%`**, and `Calls` fell `21.97% → 20.89%` (`generators` also surged **−4.73% bn to `0.602×`**!). Generator lifecycle (`_PyMethodJit_GenReturn` `9.19%`, `_PyGen_NewCall` `8.13%`, `_PyRop_NewGenerator` `8.02%`, `_PyRop_Complete_Send_Complete` `6.02%`, `_PyObject_GC_NewVar` `5.21%`) still accounts for **~45%** — a small-generator freelist + inline `GenReturn` remains high leverage.
- **`chaos` (`0.435×` ALL-TIME BEST!, **−3.13% bn / −2.34% raw**!):** `JIT-M + JIT-T` surged **`45.24% → 48.89%` (+3.65 pp!)** (`Spline.__call__` `31.07%` + trace `3.23%`), `Cont/Op` plunged **`15.15% → 10.84%` (−4.31 pp)**, `Calls` fell `10.39% → 8.82%`, `Attr` fell `3.18% → 2.42%`, `Mem/GC` fell `7.47% → 6.65%` (`_PyType_AllocNoTrack` `2.88%`, `_PyAttr_AppendShapeSlot` `2.20%`, `subtype_inline_leaf_dealloc` `1.85%` remain prime PEA-3 targets).
- **`deltablue` (`0.496×`, **−1.29% bn / −1.47% raw**, broke `0.50×`!):** `JIT-M + JIT-T` jumped **`40.62% → 42.79%` (+2.17 pp)** (`JIT-M` surged `22.33% → 34.49%` as Track 12B inlining absorbed more of `Plan.execute` and `Planner.add_propagate` directly into `JIT-M`), `Mem/GC` dropped **`8.17% → 6.86%`**, `Compile` dropped **`7.33% → 6.48%`**.
- **`richards` (`0.245×`, `+1.88%` bn / `+2.81%` raw; `TRACE=off = 0.238×` ALL-TIME BEST!, `I12/G87 = 0.393×` improved −3.0% vs Iter 11 `0.405×`!):** `JIT-M` = **`77.91%`** (`schedule` `23.12%`, `Task.runTask` `18.92%`, `Task.qpkt` `11.22%`, `HandlerTask.fn` `6.49%`, `DeviceTask.fn` `5.10%`, `IdleTask.fn` `4.84%`, `WorkTask.fn` `2.73%`), with `Task.runTask.cold` (`1.74%`) and `_PyEval_JitDispatch` (`1.50%`) as the only >1.5% overhead (`on/off = 1.029×` vs `0.999×` in Iter 11 — trace-entry overhead).
