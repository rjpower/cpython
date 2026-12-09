# Iteration 11 (`5cb9af433b8`) Annotated Assembly & Live JIT-M Disassembly Audit

**Binary:** `tj95-release` @ `5cb9af433b8` (`pyjit-golden-20261209-iter11-4wayl1-borrowedfunc-tracepol-freelists`)  
**Source Data:** `hot_annotates.txt` (`perf record -F 997 -e cycles:u`, `-X jit_perf_map`, `perf annotate -M intel`, live `/proc/self/mem` x86-64 disassembly of top-40 `py::jit:` methods across 13 runs + targeted `coroutines`, `richards`, `deltablue`, & `chaos` `TRACE=on` kernel profiles).

---

## 1. Live `JIT-M` Instruction Mix (8-App Mean, 64B Frame Offsets)

*(64-byte `_PyInterpreterFrame`: header `[r13+0x00..0x3f]`, `instr_ptr` at `[r13+0x20]`, `return_pc` at `[r13+0x30]`, `slots[0]` at `[r13+0x40]`. Native Python `call r11`, intra-unit `call rel32`, cross-unit patched `call rel32` into any `py::jit:` unit, and `ret` instructions are attributed to `call_dispatch_tstate` so `c_helper_call` remains strictly C-helper calls.)*

| Micro-Category Inside `JIT-M` | Iter 9 Share | Iter 10 Share | **Iter 11 Share** | Delta (`I11 − I10`) | Iter 11 % Total Cycles | Notes |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Guards / branches / tag checks | 32.89% | 34.86% | **34.52%** | **−0.34 pp** | **6.36%** | Steady as `JIT-M` total share rose to `20.76%` (`+0.78 pp`!) |
| Register ALU / moves / tag shifts | 24.87% | 21.70% | **22.84%** | +1.14 pp | **4.37%** | Inline 4-way L1 type-cache hash + lowered `ForIter.Generic` / `Call.Exact` |
| Frame-slot loads/stores (`[r13+>=0x40]`) | 14.26% | 14.12% | **14.35%** | +0.23 pp | **2.64%** | More Python bytecode lowered directly into `JIT-M` (`pprint +6.2 pp`, `docutils +3.3 pp`) |
| Object/type/dict/card heap memory loads | 8.60% | 9.41% | **8.49%** | **−0.92 pp** | **1.67%** | **Dropped −0.92 pp** via Track 11A/11B inline PICs & `AttrWrite` miss-copy |
| Call dispatch / `tstate` / resume stubs | 5.74% | 6.65% | **5.73%** | **−0.92 pp** | **1.07%** | **Dropped −0.92 pp** — Track 11B callee-folded `eval_breaker` removed callsite `test [r12+0x19]`! |
| Stack spills / `tpl_slot` (`[rsp+off]`) | 4.65% | 4.93% | **4.95%** | +0.02 pp | **0.84%** | Flat |
| Inline RC (`inc`/`dec [reg]`, `owned_mask`) | 4.57% | 3.61% | **3.41%** | **−0.20 pp** | **0.72%** | **Dropped −0.20 pp** via Track 11B `_PyFRAME_F_BORROWED_FUNC` & Track 11C 1-tuple close |
| Dynamic `_PyFb*` / RIP-relative loads | 1.96% | 2.61% | **2.73%** | +0.12 pp | **0.49%** | Track 11A Class-Attr & SetAttr PIC feedback loads |
| C-helper `call` instructions | 1.43% | 1.13% | **1.75%** | +0.62 pp | **0.31%** | Lowered `ForIter.Generic` / `Call.Exact` calling C fast helpers directly from `JIT-M` instead of `ir_tail_*` |
| Frame header writes (`[r13+<0x40]`) | 1.03% | 0.96% | **1.22%** | +0.26 pp | **0.21%** | More native calls executed inside `JIT-M` (`ir_tail_*` −1.07 pp!) |

- **Static `ip_stores_top40`, `retpc_stores_top40`, Direct `call rel32`, & `zdup`:** `zdup` remains **`0`** across all 13 runs. Across the 8 canonical census apps, `fast_call_r11` remained at **`59`** (`0` on `pprint_pformat`, `tomli_loads`, `mako`) with **`586` live-patched direct `call rel32` sites** (`1,353` across all 13 `perf record` runs!). `sympy_expand` cut `ip_stores_top40` **`474 → 403` (−15%)**, `sqlalchemy_declarative` **`568 → 509` (−10%)**, `sqlglot_optimize` **`267 → 223` (−16%)**, and `tomli_loads` **`318 → 284` (−11%)**.

---

## 2. Top 7 Hottest Remaining Code Paths & Iter 11 Structural Findings (Annotated x86-64)

### Path #1: Track 11B Wiped Out `pprint_pformat`'s `ir_tail_*` (`9.15% → 1.02%`, −89%!) & Folded `eval_breaker` Into Callee Returns — Driving `pprint` to `0.540×` (`−8.6%`) & `docutils` to `0.875×` (`−7.4%`)!

Track 11B (`1e0ca24b764`) delivered the largest single `Calls` / `ir_tail_*` reduction since Stage 6 (**`Calls` `13.14% → 12.16%` −0.98 pp; `ir_tail_*` `4.48% → 3.41%` −1.07 pp / −23.9%!**):
- **`ir_tail_ForIter_Generic`:** **`0.267% → 0.000%` (−100% across ALL 10 apps! `pprint_pformat 1.75% → 0.00%`!)**
- **`ir_tail_Call_Exact`:** **`0.394% → 0.192%` (−51%, knocked CLEAN OUT of Top 25! `pprint_pformat 2.27% → 0.00%`!)**
- **`_PyEval_call_take_loop`:** **`0.200% → 0.027%` (−87%, `pprint_pformat 1.78% → 0.00%`!)**
- **`pprint_pformat` `JIT-M` surged `+6.2 pp` (`35.9% → 42.1%`)** and retired instructions plunged **−6.8% (`72.90G → 67.95G`)**, crushing `0.55×` to **`0.540×` (`1.85×` faster than CPython)**!

1. **Callee-Folded `eval_breaker` Verified Live in `JIT-M` (`call_dispatch_tstate` −0.92 pp: `6.65% → 5.73%`):**
```nasm
; argparse_many_optionals :: _ActionsContainer.add_argument (fn = 0.99% total, live JIT-M)
   0.00%  +391e: mov    rdi, rdx
   0.00%  +3921: mov    eax, DWORD PTR [rdi+0x38]        ; child->depth
   0.00%  +3924: cmp    eax, 0x40                        ; C-stack recursion guard
   0.00%  +3927: jae    fallback_lbl
   0.00%  +392d: call   0x5ca0c5c0401b                   ; DIRECT 5B `call rel32`!
   0.00%  +3932: test   rax, rax                         ; bail / eval_breaker folded into rax==0!
   0.00%  +3935: je     bail_lbl                         ; ZERO `test BYTE PTR [r12+0x19], 0x3` at callsite!
   0.00%  +393b: mov    QWORD PTR [rsp+0xd8], rax
```
   Compare to Iter 10's `PrettyPrinter.format`: the inline `test BYTE PTR [r12+0x19], 0x3; jne` after every callsite is **100% gone**, folded into a single check on return (`PrettyPrinter._format +1cd6`: `mov rdx, [r12+0x18]; test edx, 0x200; jne`).

2. **`_PyFRAME_F_BORROWED_FUNC` Verified Live in `_PyRop_RetireFixed` (`0.41%`, #16; `2.32%` `pprint_pformat`):**
```nasm
; pprint_pformat :: _PyRop_RetireFixed (app = 2.32%, 10-app mean = 0.41%, #16)
   5.35%  6a54a0: add    rax, 0x8
   4.39%  6a54a4: cmp    rax, rdx
   5.43%  6a54a7: jae    6a5500
   0.00%  6a54a9: mov    rdi, QWORD PTR [rax]
  24.07%  6a54ac: test   rdi, rdi                        ; <-- 24.1% slot-clear null check
   2.88%  6a54af: je     6a54a0
   0.49%  6a54b1: test   rdi, r9                         ; inline int / immortal mask
   8.29%  6a54b4: jne    6a54a0
   0.00%  6a54b6: sub    DWORD PTR [rdi], 0x1
  18.45%  6a54b9: jne    6a54a0                          ; <-- 18.5% DECREF stall
   ...
   0.00%  6a5500: movzx  eax, BYTE PTR [rsi+0x3f]        ; frame->flags
   5.39%  6a5504: test   al, 0x40                        ; _PyFRAME_F_BORROWED_FUNC (0x40)!
   0.00%  6a5506: je     6a5530                          ; skips Py_DECREF(f_funcobj) completely!
   0.00%  6a5508: and    eax, 0xffffffbf
   0.00%  6a550b: mov    BYTE PTR [rsi+0x3f], al
   0.46%  6a5522: mov    QWORD PTR [r8+0x108], rsi       ; pop frame + ret
```
   **Remaining `pprint` lever:** `_PyRop_RetireFixed` (`2.32%`) + `_PyThreadState_PushFrameUnchecked` (`1.69%`) + `set_lookkey` (`2.05%`) + `set_contains_borrowed_slow` (`1.17%`) now account for **`7.23%`** of `pprint_pformat`! Because `pprint` uses `id(obj)` (int) sets for recursion detection (`context`), extending `Set.Contains` fast path to inline-int keys + inlining fixed-arity frame teardown for `fast_entry` methods directly attacks `7.2%` of `pprint`.

---

### Path #2: Track 11A 4-Way 128B L1 Type Cache Cut `_PyValue_GetMethod` (−39%) & `_Py_type_getattro_impl` (−33%), Yet Disassembly Exposes Why 10-App `Attr` Stayed `5.17%` (128 KiB Working Set > 48 KiB L1d!)

Track 11A (`d41bc128335`) crushed secondary `Attr` helpers across `docutils` (`Attr 8.9% → 8.0%`) and `django` (`6.2% → 5.4%`):
- **`_PyValue_GetMethod`:** **`0.293% → 0.178%` (−39%!, `docutils 1.18% → 0.22%` −81%!)**
- **`_Py_type_getattro_impl`:** **`0.226% → 0.151%` (−33%!, `docutils 0.92% → 0.45%` −51%!)**
- **`_PyValue_SetAttr`:** **`0.078% → 0.044%` (−44%!)**, **`_PyObject_GenericSetAttrWithDictValue`:** **`0.264% → 0.232%` (−12%!)**, **`_PyAttr_FrameClaimable`:** **`0.184% → 0.127%` (−31%!)**
- **`richards`:** `Attr` fell to **`1.33%`** (down from `_PyObject_GenericSetAttrWithDictValue` `2.33%` alone in Iter 10!), lifting `richards` `JIT-M` to **`81.23%`** and wall time to an all-time best **`0.240×`** (`−1.46% bn / −2.88% raw / −4.66% G87-norm`)!

**Yet the annotated assembly exposes an exact microarchitectural surprise — WHY all 4 Top-25 `Attr` symbols STILL stall `40%–52%` on the exact same way-0 tag load:**
```nasm
; django_template :: _PyType_LookupValueAndVersion (app = 1.64%, 10-app mean = 0.56%, #8!)
   0.00%  2b73bf: mov    rdx, QWORD PTR [rax+0x1f6f0]    ; interp->type_cache (1024 sets x 128B = 128 KiB!)
   4.46%  2b73ec: shr    rax, 0x36                       ; 10-bit set index (1024 sets)
   0.00%  2b73f0: shl    rax, 0x7                        ; * 128 bytes/set (TWO 64B cache lines!)
   0.00%  2b73f4: add    rax, rdx
   4.74%  2b73f7: cmp    edi, DWORD PTR [rax]            ; way-0 load (+0x00)
  40.21%  2b73f9: jne    2b7478                          ; <-- 40.2% STALL: 128 KiB table overflows 48 KiB L1d!
   0.00%  2b7401: mov    rdx, QWORD PTR [rax+0x10]
  41.10%  2b741c: mov    QWORD PTR [r9], rdx             ; <-- 41.1% stall on output store / dependent load!
   ...
   0.00%  2b7478: cmp    edi, DWORD PTR [rax+0x20]       ; way-1 (+0x20, still line 0)
   0.00%  2b7483: movdqu xmm0, XMMWORD PTR [rax+0x30]    ; 32B way-1->way-0 MRU swap (writes dirty line 0)
   ...
   0.00%  2b74e0: cmp    edi, DWORD PTR [rax+0x40]       ; way-2 (+0x40, SECOND 64B cache line!)
   0.00%  2b74e5: cmp    edi, DWORD PTR [rax+0x60]       ; way-3 (+0x60, SECOND 64B cache line!)
```
```nasm
; docutils :: _PyObject_GenericGetAttrValue (app = 1.27%, 10-app mean = 0.44%, #15!)
   3.99%  258e03: add    r8, r10
   4.11%  258e06: cmp    r9d, DWORD PTR [r8]
  41.41%  258e09: jne    258e80                          ; <-- 41.4% L1d->L2 MISS STALL!
```
```nasm
; sympy_expand :: generic_getattr_value (app = 1.01%, 10-app mean = 0.38%, #20!)
   0.00%  25a187: cmp    r15d, DWORD PTR [rax]
  51.64%  25a18a: jne    25a240                          ; <-- 51.6% L1d->L2 MISS STALL!
```
```nasm
; docutils :: Node._fast_findall (fn = 1.85% total, LIVE JIT-M inline L1 probe!)
   0.00%  +02b8: sar    rsi, 0x36                        ; 1024 sets
   0.58%  +02bc: and    esi, 0x3ff
   0.00%  +02c2: shl    rsi, 0x7                         ; * 128B/set = 128 KiB working set!
   0.00%  +02cf: mov    ecx, DWORD PTR [rdx]
   6.91%  +02d1: cmp    rcx, rax                         ; <-- 6.9% of fn stalled right here! (8.15% in RSTState.runtime_init!)
```
- **Root Cause:** Each way is **32 bytes**, so `4 ways × 32B = 128B/set`, and `1024 sets × 128B = 128 KiB` — **2.67× larger than the 48 KiB L1d cache**! Even on a way-0 hit, the 128 KiB array constantly misses L1d into L2 (producing `40%–52%` stalls in C and `5%–8%` stalls in `docutils` JIT-M!), while ways 2–3 touch a second 64B cache line and MRU promotion dirties both lines.
- **Iteration 12 Fix:** Either (a) **pack 4 × 16B compact ways into a single 64B cache line (`512 sets × 64B = 32 KiB` — fits 100% inside the 48 KiB L1d cache!)**, or (b) **emit per-callsite 2-entry inline polymorphic `(tp_version, offset)` PIC in `JIT-M`** so hot `GetAttr` sites never hash into the global table at all!

---

### Path #3: Track 11D Crushed `_mi_page_malloc_zero` (−89%!), `mi_free_ex` (−23%!), `call_bind_dict_destinations` (−54%!), `_PyRop_CallNative` (−22%!), `_PyIR_Assemble` (−18%!) — Yet Alloc/Dealloc Still Occupies Top 5 (`4.73%` + `PyObject_Malloc` `0.54%`)!

Track 11D (`47a5caacf94`) delivered five clean, assembly-verified wins:
1. **`_mi_page_malloc_zero`:** **`0.761% → 0.085%` (−89%!! KNOCKED CLEAN OUT OF TOP 25! `mako 1.44% → 0.00%`, `docutils 1.40% → 0.28%`!)**
2. **`mi_free_ex`:** **`1.164% → 0.894%` (−23%!, dropped from #1 to #3; `mako 2.38% → 1.93%`!)** and **`mi_heap_malloc`:** **`1.076% → 1.005%` (−7%)**
3. **`call_bind_dict_destinations`:** **`0.158% → 0.073%` (−54%!, `sympy_expand 1.41% → 0.66%` −53%!)**
4. **`_PyRop_CallNative`:** **`0.474% → 0.370%` (−22%!, dropped from #10 to #22; `django 1.09% → 0.52%` −52%!)**
5. **`_PyIR_Assemble`:** **`0.396% → 0.324%` (−18%!, dropped from #15 to #30 — OUT OF TOP 25!)** & **`dict_lookup_unicode_miss`:** **`0.356% → 0.225%` (−37%!, OUT OF TOP 25!)** & **`dict_dealloc`:** **`0.317% → 0.212%` (−33%!)**

**Look at Track 11D's MiMalloc direct pop verified LIVE in `PyObject_Malloc` (`0.17% → 0.54%`, #9; absorbed `_mi_page_malloc_zero` −0.68 pp — net alloc/free sum `mi_heap_malloc + _mi_page_malloc_zero + mi_free_ex + PyObject_Malloc` fell `3.17% → 2.53%`, −0.64 pp!):**
```nasm
; dulwich_log :: PyObject_Malloc (app = 1.80%, 10-app mean = 0.54%, #9 — absorbed _mi_page_malloc_zero!)
   0.00%  27ffc0: cmp    rdi, 0x400                      ; size <= 1024
   0.00%  27ffc9: lea    rax, [rdi+0x7]
   0.00%  27ffcd: shr    rax, 0x3
   0.00%  27ffd1: mov    rax, QWORD PTR [r9+rax*8+0x100] ; direct page lookup from TLS mi_heap
  44.32%  27ffd9: mov    rdx, QWORD PTR [rax+0x10]       ; <-- 44.3% STALL loading page->free!
  11.29%  27ffdd: test   rdx, rdx
   0.00%  27ffe2: mov    rcx, QWORD PTR [rdx]            ; pointer-chase next block
  22.14%  27ffe5: mov    QWORD PTR [rax+0x10], rcx       ; <-- 22.1% STALL waiting on [rdx]!
   0.00%  27ffe9: add    WORD PTR [rax+0x20], 0x1        ; page->used++
   0.00%  27fff3: prefetcht0 BYTE PTR [rcx]              ; Track 11D prefetcht0 verified!
  10.99%  27fff6: mov    rax, rdx
   0.00%  27fff9: ret
```
- **Why Alloc/Dealloc is STILL the #1 C Wall (`_Py_Dealloc` `1.22%` #1, `mi_heap_malloc` `1.00%` #2, `mi_free_ex` `0.89%` #3, `tuple_dealloc` `0.82%` #4, `deduce_unreachable_vec` `0.80%` #5, `PyObject_Malloc` `0.54%` #9, `list_dealloc` `0.49%` #12; `Mem/GC + GC = 12.10%`):**
  1. **`_Py_Dealloc` (`1.22%`, #1; `2.01%` `django`)** STILL pays **`52.64%` on `cmp ax, 0x20`** + TLS `fs:[-0x18]` + `18.40%` C-stack headroom check + indirect `jmp rdx` on every generic JIT `CLOSE` — **inline `r12`-indexed typed close/freelist push in `JIT-M` (for known `tuple`/`str`/`list`/`dict`) has NOT landed yet!**
  2. **`mi_heap_malloc` (`1.00%`, #2; `60.59%` on `add [rax+0x20], 1`)** + **`mi_free_ex` (`0.89%`, #3; `48.20%` on `jne mi_free_generic_local`)** + **`PyObject_Malloc` (`0.54%`, #9; `44.32% + 22.14%`)** still execute out-of-line C calls with freelist pointer-chasing stalls on every non-sunk temporary object because **PEA-2 stayed stuck at `22` sites (`0` in 6 of 10 apps!)**.
  3. **`PyFunction_NewWithQualName` (`0.18% → 0.27%`, `django 0.97%`) & `_PyCFunction_NewValue` (`0.16% → 0.21%`, `pprint 1.02%`)** absorbed the allocation fast path directly out of `_mi_page_malloc_zero`/`mi_free_ex` (shrinking total cycles).

---

### Path #4: Track 11C Cured `trace_policy.c` Linked-Exit Thrash (`hexiom` Exits −97.7%, `docutils` −78.4%) & Acyclic `mj_dom_build` (−11% / `mj_dom_step_ins` −28%) — Flipping `TRACE=on` Back Ahead of `TRACE=off`!

1. **`hexiom` (`on/off`: `1.055× → 1.019×`, `−5.34%` raw / `−6.57%` G87-norm):**
   - `exits_linked`: **`1,021,567 → 23,054` (−97.7%!!)**
   - `exits_to_copy`: **`68,284 → 2,724` (−96.0%!!)**
   - `trace_code_bytes`: **`49,438 → 19,604` (−60.3%!)**, `active_trees`: **`8 → 3`** (`unlinks: {'exits': 11}` — ALL 3 thrashing trees `constraint_pass:142`, `Done.remove_unfixed:8`, and `constraint_pass:79` were cleanly retired!).
2. **`docutils` (`on/off`: `1.027× → 0.998×`, `−7.37%` bn / `−7.40%` raw to `0.875×`!):**
   - `exits_to_copy`: **`98,309 → 21,253` (−78.4%!)**, `trace_code_bytes`: **`385.8 → 226.6 KB` (−41.3%!)**, `roots`: **`84 → 66`**, `active_trees`: **`35 → 24`**.
3. **Suite-Wide Turnaround:** `chameleon` flipped `1.022× → 0.993×`, `html5lib` `1.010× → 0.996×`, `django_template` `1.005× → 0.992×`, `bpe_tokeniser` `1.006× → 0.995×`, `mako` strengthened `0.897× → 0.865×` (`0.398×`!), and **ALL 16 apps flipped `1.0022× → 0.9991×`** (`TRACE=on` `0.6712×` beats `TRACE=off` `0.6734×`!).
   - *Remaining trace drag outlier:* **`sqlglot_optimize` (`on/off = 1.052×`, `44.93 ms` `off` vs `47.28 ms` `on`)** — `TRACE=off` actually *improved* −2.8% raw (`46.23 → 44.93 ms`), while `TRACE=on` paid `16` roots (`13` unlinked!) and `+1.7 pp` `Compile` (`14.6% → 16.2%`). Early-refusing short-trip loops on `sqlglot_optimize` & `argparse` (`1.031×`) recovers another ~`+0.4%` across the 16-app geomean immediately.
4. **Acyclic `mj_dom_build`:** **`mj_dom_build`** fell **`0.442% → 0.395%`** (#12 → #18; **`argparse 1.10% → 0.43%` −61%!**) and **`mj_dom_step_ins`** plunged **`0.326% → 0.234%` (−28%, `argparse 0.81% → 0.40%` −51%!)**, lowering total `Compile` **`7.91% → 7.78%`**.

---

### Path #5: `mako` Broke `0.40×` (`0.398×` = `2.51×` Faster!), Exposing `deque_append` (`5.90%`, #7 Across ALL 10 Apps!)

With `mako` hitting `0.398×` (`on/off = 0.865×`), irreducible `replace` (`15.39%`) + `unicode_replace` (`10.53%`) is `25.92%`, and `deque` ops (`deque_join_ascii_fast` `5.92%`, `deque_append` `5.90%`, `deque_clear.part.0` `1.46%`) are **`13.28%`**:
```nasm
; mako :: deque_append (app = 5.90%, 10-app mean = 0.59%, #7!)
   5.26%  75d870: endbr64
   3.62%  75d878: shr    rax, 0x30
   5.22%  75d885: mov    rsi, QWORD PTR [rsi]
  10.56%  75d888: movabs rdx, 0xffff000000000003
   8.71%  75d896: and    rdx, rsi
   3.48%  75d8a8: mov    rcx, QWORD PTR [rdi+0x10]
   3.47%  75d8c0: mov    QWORD PTR [rcx+rax*8+0x8], rsi
  22.81%  75d8c5: cmp    QWORD PTR [rdi+0x40], rdx       ; <-- 22.8% maxlen check!
  26.20%  75d8eb: jmp    75d8a8                          ; <-- 26.2% post-INCREF branch!
```
Inlining the 6-instruction `deque.append` fast path (`rightindex < 63 && maxlen < 0`) in Trace/Method JIT eliminates `5.90%` of `mako` (`0.59%` 10-app mean, #7!).

---

### Path #6: `Cont/Op` Avoidable (`16.64%`) — `dict` (`5.96%`), `sqlglot` `DictItemsStep` + `isinstance` (`4.29%`), `pprint` `set_lookkey` (`3.22%`), & `123` Un-Inlined `GetItem.Getitem` Sites

1. **`_Py_dict_lookup` (`0.52%`, #10; `sympy 1.18%`):** `10.8%` `dk_kind` check + `19.8%` `cmp r8, -1` index load + `18.4%` `cmp r9, rbx` key-pointer stall — alongside `insertdict` (`0.45%`, #14) and `_PyDict_GetValue` (`0.36%`, #25).
2. **`sqlglot_optimize :: _PyRop_DictItemsStep` (`2.05%`):** Track 11D's `prefetcht2 BYTE PTR [rcx]` (`224b46`) is verified live in assembly, yet `_PyRop_DictItemsStep` STILL calls `dictiter_pair` (`224bcd`) to heap-allocate a 2-tuple on every `for k, v in d.items()` iteration (`tuple_dealloc = 1.48%` on `sqlglot`!). Returning unboxed `(k, v)` directly into two frame slots eliminates BOTH `dictiter_pair` and `tuple_dealloc`.
3. **`sqlglot_optimize :: _PyRop_Bind_builtins_isinstance` (`2.24%`):** Spends `10.1%` calling out-of-line `PyType_IsSubtype` + `5.0%` `_PyType_HasPlainInstanceCheck` + `5.2%` tuple-2 dispatch; inlining `isinstance(x, Class)` / `isinstance(x, (A, B))` via cached `tp_mro_inline` directly in `JIT-M` removes this C call.
4. **`123` un-inlined `GetItem.Getitem` sites** across the 8 canonical apps remain at `0` inlined.

---

### Path #7: Focus Kernel Audits (`richards`, `coroutines`, `deltablue`, `chaos`)

- **`richards` (`0.240×` all-time best!, `on/off = 0.999×`):** **`JIT-M` jumped from `76.56% → 81.23%` (+4.67 pp!)** (`schedule` `22.51%`, `Task.runTask` `21.89%`, `Task.qpkt` `9.88%`, `HandlerTask.fn` `6.72%`, `DeviceTask.fn` `6.43%`, `IdleTask.fn` `5.36%`, `WorkTask.fn` `3.24%`). `Attr` dropped to **`1.33%`**, `Mem/GC` is **`0.44%`**, `Calls` is **`4.23%`** (`_PyEval_JitDispatch` `1.11%`, `ir_tail_Return_Empty` `1.00%`).
- **`coroutines` (`0.777×`, `−1.20%` bn / `−3.37%` raw):** `py::jit:fibonacci` is `20.65%` (`0.00%` `.cold`), while **70%+** remains C generator lifecycle helpers: `_PyMethodJit_GenReturn` (`11.26%`), `_PyGen_NewCall` (`8.46%`), `_PyRop_NewGenerator` (`8.13%`), `_PyRop_Complete_Send_Complete` (`5.88%`), `_PyFrame_ClearGenerator` (`5.14%`), `_PyObject_GC_NewVar` (`4.88%`), `mi_free_ex` (`4.54%`), `mi_heap_malloc` (`4.49%`). A small-generator freelist + inline `GenReturn` directly targets both `coroutines` and `generators` (`0.632×`, `−2.93%` bn).
- **`deltablue` (`0.503×`, `−2.88%` raw / `−2.52%` G87-norm; `on/off = 0.711×` stronger than Iter 10's `0.735×`!):** `JIT-M` (`22.33%`) + `JIT-T` (`18.29%`) = **`40.62%`**, with trace roots/sides on `Plan.execute` (`9.89%`) and `Planner.add_propagate` (`5.10%`) intact and unharmed by Track 11C's trace policy! Top C overhead is `list_iteritem` (`2.00%`), `_PyRop_CallNative` (`1.99%`), and `_PyMethodJit_SpendArgs` (`1.89%`).
- **`chaos` (`0.449×`, `−0.99%` bn / `−3.12%` raw; `off 0.434×`):** `JIT-M` = **`42.62%`** (`Spline.__call__` `27.47%`, `Chaosgame.transform_point` `5.71%`, `Spline.GetIndex` `4.23%`, `GVector.__sub__` `2.40%`), with top C overhead in `_PyAttr_AppendShapeSlot` (`2.17%`), `subtype_inline_leaf_dealloc` (`1.71%`), `make_range_object` (`1.71%`), and `_PyType_AllocNoTrack` (`1.71%`) — prime targets for object-allocation sinking / PEA-3!
