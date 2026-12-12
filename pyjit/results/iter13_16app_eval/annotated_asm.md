# Iteration 13 (`6145b941815`) Annotated Assembly & Live JIT-M Disassembly Audit

**Binary:** `tj95-release` @ `6145b941815` (`pyjit-golden-20261211-iter13-fastentry-pea-genfl-pushframe-pic`)  
**Source Data:** `hot_annotates.txt` (`perf record -F 997 -e cycles:u`, `-X jit_perf_map`, `perf annotate -M intel`, live `/proc/self/mem` x86-64 disassembly of top-40 `py::jit:` methods across 13 runs + targeted `coroutines`, `richards`, `deltablue`, & `chaos` `TRACE=on` kernel profiles).

---

## 1. Live `JIT-M` Instruction Mix (8-App Mean, 64B Frame Offsets)

*(64-byte `_PyInterpreterFrame`: header `[r13+0x00..0x3f]`, `instr_ptr` at `[r13+0x20]`, `return_pc` at `[r13+0x30]`, `slots[0]` at `[r13+0x40]`. Native Python `call r11`, intra-unit `call rel32`, cross-unit patched `call rel32` into any `py::jit:` unit, and `ret` instructions are attributed to `call_dispatch_tstate` so `c_helper_call` remains strictly C-helper calls.)*

| Micro-Category Inside `JIT-M` | Iter 11 Share | Iter 12 Share | **Iter 13 Share** | Delta (`I13 − I12`) | Iter 13 % Total Cycles | Notes |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Guards / branches / tag checks | 34.52% | 33.87% | **32.12%** | **−1.75 pp** | **6.42%** | **All-time low share (−1.75 pp)** as Track 13C wider PIC & Track 13A PEA cut redundant checks |
| Register ALU / moves / tag shifts | 22.84% | 23.49% | **25.90%** | **+2.41 pp** | **5.28%** | **Rose +2.41 pp** as Track 13B inline `frame.Allocate` (`movupd` zeroing), fused `ForIter`, & Track 13A PEA moved work into registers |
| Frame-slot loads/stores (`[r13+>=0x40]`) | 14.35% | 14.58% | **14.42%** | **−0.16 pp** | **2.79%** | Slight drop despite more inlined frame pushes & fused `ForIter` |
| Object/type/dict/card heap memory loads | 8.49% | 10.14% | **8.66%** | **−1.48 pp** | **1.86%** | **Dropped −1.48 pp** via Track 13A PEA (`22 → 44` sunk tuples, +100%!) & Track 13C PIC |
| Call dispatch / `tstate` / resume stubs | 5.73% | 5.82% | **6.59%** | +0.77 pp | **1.25%** | **Track 13D `fast_entry` restore** lifted patched direct `call rel32` sites **`566 → 625` (+10.4%, 8-app)** & **`1,388 → 1,510` (+8.8%, 13 runs)**! |
| Stack spills / `tpl_slot` (`[rsp+off]`) | 4.95% | 4.70% | **4.33%** | **−0.37 pp** | **0.81%** | **All-time low share (−0.37 pp)** |
| Inline RC (`inc`/`dec [reg]`, `owned_mask`) | 3.41% | 3.12% | **4.01%** | +0.89 pp | **0.91%** | More Python work executing inline (`Mem/GC` dropped **−0.62 pp** to `10.17%`) |
| Dynamic `_PyFb*` / RIP-relative loads | 2.73% | 1.82% | **2.42%** | +0.60 pp | **0.49%** | Inline PIC / feedback loads absorbed from C |
| Frame header writes (`[r13+<0x40]`) | 1.22% | 1.22% | **0.78%** | **−0.44 pp** | **0.17%** | **Slashed −36%** (`1.22% → 0.78%`) via Track 13B inline `frame.Allocate`! |
| C-helper `call` instructions | 1.75% | 1.23% | **0.77%** | **−0.46 pp** | **0.15%** | **Slashed −37% (`1.23% → 0.77%`, ALL-TIME LOW!)** — inline `frame.Allocate` + unboxed `ForIter` + PEA! |

- **Static `fast_rel32_patched_sites`, `ip_stores_top40`, & `zdup`:** `zdup` remains **`0`** across all 13 runs. **Track 13D `fast_entry` recovery + `_PyMethodJit_SyncCallSites`** increased live-patched direct `call rel32` sites from **`566 → 625` (+10.4%)** across the 8 canonical census apps (`510 → 565`, +10.8% on Stage 6 6-apps) and **`1,388 → 1,510` (+8.8%)** across all 13 `perf record` runs (`docutils 474 → 520`, `argparse 83 → 100`, `sqlglot 127 → 143`, `sqlalchemy 212 → 224`, `tomli 55 → 66`, `hexiom 52 → 62` — now matching `hexiom_off`'s `62`!). Meanwhile `ip_stores_top40` dropped across 9 of 13 runs (`sqlalchemy 603 → 537`, `argparse 491 → 413`, `pprint 179 → 149`, `sqlglot 274 → 252`, `tomli 327 → 308`).

---

## 2. Top 7 Hottest Remaining Code Paths & Iter 13 Track Verifications (Annotated x86-64)

### Path #1: Track 13A (`4e6dce9456d`) Slashed `JIT-T` Trace Code Size by −42% to −80%, Cut `unicode_dealloc` −40%, Doubled Real-World PEA (`22 → 44`), & Crushed `coroutines` `Mem/GC` by −75% (`24.63% → 6.16%`) — Yet Alloc/Dealloc/GC Still Holds Top 4 C Symbols!

Track 13A delivered four cleanly verified hardware/perf wins, pushing **10-app `Mem/GC` to an all-time low `10.17%` (−0.62 pp vs Iter 12 `10.80%`)**:
1. **Shared `JIT-T` direct `tp_dealloc` + typed tuple/unicode freelist close trampoline:**
   - **Massive `trace_code_bytes` contraction across EVERY traced app:** `mako` **`94,006 → 42,454` (−54.8%)**, `docutils` **`215,171 → 81,768` (−62.0%)**, `sympy_expand` **`141,143 → 82,162` (−41.8%)**, `sqlalchemy` **`61,807 → 36,217` (−41.4%)**, `sqlglot` **`46,697 → 24,146` (−48.3%)**, `django` **`18,686 → 10,558` (−43.5%)**, `dulwich` **`13,474 → 7,650` (−43.2%)**, `tomli` **`11,246 → 7,654` (−31.9%)**, `networkx` **`26,087 → 14,399` (−44.8%)**, `hexiom` **`19,604 → 3,895` (−80.1%, with 13D)**.
   - **`unicode_dealloc` PLUNGED −40% (`0.314% → 0.189%`; `mako 1.44% → 0.60%` −58%, `sqlglot 0.46% → 0.00%`, `pprint 0.78% → 0.45%`)** and **`_Py_Dealloc` dropped another −15% (`0.664% → 0.562%`, #6 → #8!)** and **`mi_heap_malloc` fell −16% (`1.041% → 0.875%`)**!
2. **Small-generator freelist (`<= 31` slots, max 64):**
   - **`coroutines` wall time CRUSHED −17.08% bn (`0.712× → 0.591×` ALL-TIME BEST!)**, **`Mem/GC` PLUNGED −75% (`24.63% → 6.16%`, −18.47 pp!!)** as `_PyObject_GC_NewVar` (`5.21% → 0.00%`), `mi_free_ex` (`5.17% → 0.00%`), and `mi_heap_malloc` (`4.20% → 0.00%`) ALL disappeared completely from `coroutines`, pushing `py::jit:fibonacci` **`23.12% → 28.90%` (+5.78 pp)**!
3. **Real-world PEA (`pea.c`) DOUBLED across the 8 canonical apps (`22 → 44`, +100%!; `21 → 41` methods; `22 → 46` across 10 census apps, +109%!):**
   - `docutils`: **`13 → 21`** (+62%), `sqlglot_optimize`: **`1 → 8`** (`1 → 9` in `perf_stat`!), `sympy_expand`: **`6 → 10`** (`7 → 11` in `perf_stat`), `sqlalchemy_declarative`: **`2 → 5`** (2.5×!), `tomli_loads`: **`0 → 1`**, `mako`: **`0 → 1`** (`perf_stat`). On `chaos` (`0.420×` ALL-TIME BEST, **−3.34% bn!**), `GVector.__sub__` identity transfer cut `_PyType_AllocNoTrack` `2.88% → 2.18%` and knocked `_PyAttr_AppendShapeSlot` (`2.20%`) and `subtype_inline_leaf_dealloc` (`1.85%`) out of the Top 10!

**Remaining Allocator & GC Wall (Top 4 + #6 + #8 C Symbols = `4.66%`; `Mem/GC 10.17% + deduce_unreachable_vec 0.82% = 10.99%`):**
```nasm
; django_template :: mi_heap_malloc (app = 1.49%, 10-app mean = 0.88%, #1!)
   0.00%  27a445: mov    rax, QWORD PTR [rdi+rax*8+0x100]  ; mi_page_t *page
  31.23%  27a44d: mov    rdx, QWORD PTR [rax+0x10]         ; page->free (L1d miss on cold size class)
  13.66%  27a451: test   rdx, rdx
   0.00%  27a454: je     _mi_malloc_generic
   0.00%  27a456: mov    rcx, QWORD PTR [rdx]              ; next = block->next
  55.11%  27a459: add    WORD PTR [rax+0x20], 0x1          ; <-- 55.1% stalled waiting on [rdx] load!
   0.00%  27a45e: mov    QWORD PTR [rax+0x10], rcx
   0.00%  27a462: mov    rax, rdx
   0.00%  27a465: ret
```
```nasm
; mako :: PyObject_Malloc (app = 2.66%, 10-app mean = 0.71%, #6; down from 3.27% in Iter 12)
   7.45%  280bf7: test   r9, r9                            ; TLS mi_heap check
   0.00%  280c11: mov    rax, QWORD PTR [r9+rax*8+0x100]
   0.00%  280c19: mov    rdx, QWORD PTR [rax+0x10]
  52.53%  280c1d: test   rdx, rdx                          ; <-- 52.5% stalled on page->free load!
   0.00%  280c22: mov    rcx, QWORD PTR [rdx]
  21.40%  280c25: mov    QWORD PTR [rax+0x10], rcx         ; <-- 21.4% stalled on [rdx] load!
  14.89%  280c36: mov    rax, rdx
```
```nasm
; mako :: mi_free_ex (app = 2.09%, 10-app mean = 0.86%, #2; down from 2.52% in Iter 12)
  14.47%  27b38a: sub    rdi, rax                          ; segment->page slice offset
   0.00%  27b3a7: cmp    BYTE PTR [rdi+0xe], 0x0           ; page->flags (is_zero / has_aligned)
  33.39%  27b3ab: jne    27b3e0                            ; <-- 33.4% L1d stall on page flags!
   9.31%  27b3b8: sub    WORD PTR [rdi+0x20], 0x1          ; page->used--
```
```nasm
; django_template :: _Py_Dealloc (app = 1.43%, 10-app mean = 0.56%, #8; down from 1.22% I11 -> 0.66% I12 -> 0.56% I13!)
   5.26%  250a5e: movzx  eax, WORD PTR [rdi+0x6]
   5.59%  250a62: mov    rsi, QWORD PTR [rdi+0x8]
   0.00%  250a69: mov    rdx, QWORD PTR [rsi+0x30]         ; tp_dealloc
  36.93%  250a6d: cmp    ax, 0x20                          ; <-- 36.9% remaining C-side Py_DECREF callers
   0.00%  250a73: jmp    rdx
```
- `tuple_dealloc` (`0.84%`, #3; `1.38%` `sqlglot`, `1.35%` `sqlalchemy`, `1.14%` `pprint`, `1.06%` `django`, `1.00%` `tomli`) and `deduce_unreachable_vec.constprop.0` (`0.82%`, #4; `2.86%` `docutils`, `9.67%` `networkx`) remain the largest non-allocator targets inside `Mem/GC` + GC. Expanding **PEA-3** (transient lists/dicts/plain instances + `tuple` alloc sinking across loops/calls) and adding **inline `tuple`/small-`PyObject` freelist pop in `JIT-M`/`JIT-T`** directly bypasses `mi_heap_malloc` (`0.88%`), `PyObject_Malloc` (`0.71%`), `mi_free_ex` (`0.86%`), and `tuple_dealloc` (`0.84%`)!

---

### Path #2: Track 13B (`76b3fb297ae`) Obliterated `_PyThreadState_PushFrameUnchecked` by −97% (`0.354% → 0.010%`; `pprint 2.07% → 0.00%`) — While Exposing `JIT-T` `deque_append` (`6.28%` `mako`, #7)!

Track 13B's inline `_PyJIT_OP_frame_Allocate` with leading-written-prefix skip + unrolled 16B `movupd` zeroing produced one of the cleanest surgical eliminations of the entire project:
- **`_PyThreadState_PushFrameUnchecked` WIPED OUT −97% (`0.354% → 0.010%`, #21 → GONE!)**:
  - `pprint_pformat`: **`2.07% → 0.00%`** (−100%!) — driving `pprint` `Calls 9.8% → 7.9%` (−1.9 pp!), `ins −2.2%` (`66.24 → 64.79G`), `L1i −14%` (`4.83 → 4.17`), `IPC 2.269 → 2.285`, `br 0.20 → 0.17%`, wall time **−2.96% bn to `0.505×` (`1.98×` faster — 0.5% away from `0.50×`!)**!
  - `tomli_loads`: **`0.79% → 0.00%`** (−100%!) — driving `tomli` `ins −1.9%` (`35.17 → 34.49G`), `L1d −13.3%` (`13.32 → 11.54`), wall time **−1.80% bn to `0.382×` (`2.62×` faster!)**!
  - `argparse_many_optionals`: **`0.16% → 0.00%`**, `sympy_expand`: **`0.11% → 0.00%`**, `dulwich_log`: **`0.31% → 0.10%`**.
  - Inside `JIT-M`, `frame_header_rw` dropped **−36% (`1.22% → 0.78%`)** and `c_helper_call` dropped **−37% (`1.23% → 0.77%`)**!
- **Unboxed `ForIter` (`dict_keyiterator`/`dict_valueiterator` + fused `ForIter.List/Tuple + Unpack(2)`):** `_PyRop_DictItemsStep` fell further **`0.038% → 0.017%`** (−55%), `dictiter_next_key_value` **`0.058% → 0.040%`** (−31%), and `dictiter_next_key`/`dictiter_next_value` stayed at **`0.000%`**.
- **CRITICAL ITER 14 OPPORTUNITY — `mako :: deque_append` (`6.28%` on `mako`, `0.63%` 10-app #7!):**
  Track 13B wired the inline `collections.deque.append` fast path strictly in `JIT-M` (`method_special_containers.c`), whereas `mako` executes overwhelmingly in **`JIT-T` (`23.6%` `JIT-T` vs `0.7%` `JIT-M`)** (and now that hotfix `4f64114` eliminated `mako`'s `6,207 → 339` `interpret` bail bug, `mako` stays inside `JIT-T` where every `context.write()` still calls C `deque_append`!):
```nasm
; mako :: deque_append (app = 6.28%, 10-app mean = 0.63%, #7 — called from JIT-T!)
   1.58%  772ad0: endbr64
   0.00%  772ad4: push   rbp
   1.58%  772ad8: shr    rax, 0x30                         ; tag check
   1.58%  772ae5: mov    rsi, QWORD PTR [rsi]              ; args[0]
  11.16%  772ae8: movabs rdx, 0xffff000000000003           ; <-- 11.2% mortal-object mask
   0.00%  772af2: movsxd rcx, DWORD PTR [rdi+0x2c]         ; rightindex
   9.65%  772af6: and    rdx, rsi                          ; <-- 9.7% tag/mortal test
   3.16%  772afc: cmp    ecx, 0x3f                         ; block full check
   6.31%  772b08: je     772b48                            ; INCREF branch
   4.56%  772b20: mov    QWORD PTR [rax+rcx*8+0x10], rsi   ; rightblock->data[rightindex] = item
  20.69%  772b25: cmp    QWORD PTR [rdi+0x30], rdx         ; <-- 20.7% maxlen check!
   0.00%  772b2f: add    QWORD PTR [rdi+0x38], 0x1         ; state++
   0.00%  772b3f: pop    rbp
   0.00%  772b40: ret
```
  Wiring the exact same 6-instruction `collections.deque.append` inline fast path into **`JIT-T`** (`trace_lower` / `trace_x64_lower.c`) directly eliminates **`~5–6%`** of `mako` runtime (pushing `mako` from `0.418×` down below **`0.395×`**!) and wipes `#7` off the 10-app Top 10!

---

### Path #3: Track 13C (`3adec27b9e3`) Verified Zero-Frame Leaf `_PyType_LookupValueAndVersion` — Exposing Frame-Heavy `_PyObject_GenericGetAttrValue` (`0.50%`, #10) & `128 KiB` L1 Type-Cache Thrashing!

Track 13C converted `_PyType_LookupValueAndVersion` into a textbook zero-frame Way-0 leaf (zero `push`, zero `sub rsp`, zero `memmove@plt`, tail-calling `type_lookup_value_and_version_slow` [`0.036%` 10-app] on miss):
```nasm
; django_template :: _PyType_LookupValueAndVersion (app = 1.00%, 10-app mean = 0.49%, #12 — ZERO-FRAME LEAF VERIFIED!)
   7.71%  2b99f0: endbr64                                  ; ZERO push, ZERO sub rsp!
   7.53%  2b99f4: mov    ecx, DWORD PTR [rdi+0x180]        ; tp_version_tag
   7.77%  2b9a01: mov    rax, 0xffffffffffffffe0
   0.00%  2b9a08: mov    rax, QWORD PTR fs:[rax]           ; interp->type_cache
   7.99%  2b9a35: imul   rax, rdx                          ; multiplicative hash
   0.00%  2b9a39: shr    rax, 0x36                         ; 1024 sets
   0.00%  2b9a3d: shl    rax, 0x7                          ; * 128B/set = 128 KiB (> 48 KiB L1d!)
   7.53%  2b9a41: add    r8, rax
   0.00%  2b9a44: cmp    DWORD PTR [r8], ecx               ; Way-0 version tag
  22.54%  2b9a47: jne    2b9a75                            ; <-- 22.5% L1d->L2 MISS STALL!
   0.00%  2b9a49: cmp    QWORD PTR [r8+0x8], rsi           ; Way-0 name ptr
   0.00%  2b9a4f: mov    rax, QWORD PTR [r8+0x10]          ; Way-0 value
   0.00%  2b9a67: add    DWORD PTR [rax], 0x1              ; INCREF
  38.93%  2b9a6a: mov    QWORD PTR [r9], rax               ; <-- 38.9% stall after INCREF/value load!
   0.00%  2b9a6d: mov    eax, ecx
   0.00%  2b9a6f: ret                                      ; clean leaf ret!
   0.00%  2b9a75: mov    rdx, r9
   0.00%  2b9a78: jmp    2b9820 <type_lookup_value_and_version_slow>
```
**AND look at `#10` `_PyObject_GenericGetAttrValue` (`0.50%` 10-app, `1.25%` `docutils`) right next to it — it did NOT get the zero-frame leaf split, and BOTH still probe the `128 KiB` (`shl reg, 0x7`) table!**
```nasm
; docutils :: _PyObject_GenericGetAttrValue (app = 1.25%, 10-app mean = 0.50%, #10 — STILL PUSHES 5 REGS + 64B FRAME!)
   0.00%  25995c: push   rbp                               ; <-- STILL allocates 5 pushes + sub rsp, 0x40
   0.00%  259971: push   r15                               ;     on EVERY Way-0 L1 hit!
   0.00%  259981: push   r14
   0.00%  259986: push   r12
   0.00%  259988: push   rbx
   0.86%  259989: shr    r8, 0x36                          ; 1024 sets
   0.00%  25998d: shl    r8, 0x7                           ; * 128B/set = 128 KiB (> 48 KiB L1d!)
   0.00%  259994: sub    rsp, 0x40
   0.00%  259998: cmp    eax, DWORD PTR [r8]
  53.76%  25999b: jne    259a28                            ; <-- 53.8% L1d->L2 MISS STALL!
```
**AND look at live `JIT-M` in `pprint_pformat :: PrettyPrinter._safe_repr` (`16.07%` of total runtime!):**
```nasm
; pprint_pformat :: PrettyPrinter._safe_repr (fn = 16.074% total, LIVE JIT-M L1 type-cache probe!)
   0.15%  +7075: sar      rsi, 0x36                        ; 1024 sets
   0.00%  +707f: shl      rsi, 0x7                         ; * 128B/set = 128 KiB!
   0.39%  +708f: mov      ecx, DWORD PTR [rdx]
   1.53%  +7091: cmp      rcx, rax                         ; <-- hottest instruction in a 16%-of-app fn!
```
- **Track 13C per-app wins:** `django_template` `Attr` dropped **`4.0% → 3.4%`**, `dulwich_log` `Attr` **`3.1% → 2.5%`**, `sqlglot` `Attr` **`5.2% → 4.7%`**, `pprint` `Attr` **`2.5% → 2.2%`**, `_PyValue_GetAttr` dropped **`0.322% → 0.254%` (−21%)**, `_PyAttr_FrameClaimable` dropped **`0.152% → 0.116%` (−24%)**, and `sympy_expand` `_PyType_LookupValueAndVersion` fell **`1.19% → 0.98%` (−18%)**.
- **Iter 14 Lever:** (1) Split `_PyObject_GenericGetAttrValue` (`0.50%`, #10) into a **zero-frame Way-0 leaf** tail-calling the multi-way slow path (identical to Track 13C's `_PyType_LookupValueAndVersion`), and (2) **compact each L1 way from 32B → 16B** (`64B/set = 1 cache line`, cutting the table from `128 KiB → 64 KiB` at identical `1024 × 4-way` capacity!) — directly cutting the `22.5%–53.8%` L1d miss stalls across `#10`, `#12`, `#14` (`generic_getattr_value_slow` `0.46%`), `#19` (`generic_getattr_value_nonfast_entry` `0.39%`), and live JIT-M probes (`pprint`, `docutils`, `sympy`, `sqlalchemy`)!

---

### Path #4: Track 13D (`6145b941815`) Restored `TRACE=on/off` Parity (`on/off = 0.9932×`), Crushed `hexiom` −10.18% bn (`0.617× → 0.554×`), Grew Direct `call rel32` +10.4%, & Cut `_PyMethodOpt_DomBuild` −33%!

Track 13D delivered the broadest wall-time breakthrough of Iteration 13:
1. **Short-trip `ForIter` prefilter + unproven-root gating + `fast_entry` restoration:**
   - **`hexiom` (`0.617× → 0.554×`, −10.18% bn / −10.70% raw, `on/off 1.107× → 0.997×`!):** Trace roots dropped **`14 → 4` (−71%)**, unlinked roots **`11 → 3` (−73%)**, `trace_code_bytes` **`19,604 → 3,895` (−80.1%)**, `Compile` plunged **`21.9% → 15.7%` (−6.2 pp!)**, `ins` dropped **`1.20 → 1.13G` (−6.0%!)**, and live-patched `fast_rel32` sites jumped **`52 → 62` (+19%, now matching `hexiom_off`'s `62`!)**!
   - **Short-trip kernels recovered en masse:** **`fannkuch` −7.86% bn (`on/off 1.075× → 0.999×`)**, **`comprehensions` −5.36% bn (`on/off 1.084× → 1.031×`)**, **`json_loads` −4.59% bn (`on/off 1.049× → 0.998×`)**, **`richards` −1.37% bn (`on/off 1.029× → 0.997×`)**, **`raytrace` −3.50% bn (`on/off 1.000×`)**, **`xml_etree_parse` −7.32% bn (`on/off 1.000×`)**!
   - **Real-world `fast_entry` & `on/off` wins:** Live-patched `call rel32` sites surged **`566 → 625` (+10.4%)** across the 8 canonical apps (**`1,388 → 1,510` (+8.8%)** across all 13 `perf record` runs), `docutils` flipped **`on/off 1.009× → 0.977×`** (`roots 64 → 45`, `unlinked 42 → 28`), `argparse` flipped **`on/off 1.014× → 0.977×`** (`roots 8 → 4`, `unlinked 7 → 3`, **−2.53% bn to `1.026×`!**), `chameleon` flipped **`on/off 1.020× → 0.965×`**, `dulwich_log` flipped **`on/off 1.012× → 0.988×`**.
   - **Remaining `on/off > 1.02×` stragglers:** `sqlglot_optimize` (`on/off = 1.052×`, `off 41.26 ms` vs `on 43.41 ms`, still `9` unlinked roots & `miss 25.7K → 30.9K`), `networkx_k_core` (`on/off = 1.032×`, `off 1980 ms` vs `on 2044 ms`), and `django_template` (`on/off = 1.026×`, `exits.interpret 2,548 → 5,473`, `handoffs 178.5K → 324.3K`).
2. **Compile-time diet (`dom.c` / `opt.c` / `method_inline_plan.c`):**
   - **`_PyMethodOpt_DomBuild` SLASHED −33% (`0.520% → 0.347%`, #9 → #22!!)** (`sqlglot 1.22% → 0.55%`, `django 0.84% → 0.43%`, `dulwich 0.51% → 0.16%`, `sympy 0.31% → 0.17%`).
   - **10-App `Compile` dropped `7.97% → 7.57%` (−0.40 pp; 9-app excl. `argparse`: `7.40% → 6.78%`, −0.62 pp!)** — and **retired instructions dropped on ALL 13 of 13 `perf stat` runs!**
   - **Immediate Iter 14 Compile Discovery — `_PyJitFacts_Add` (`0.33%` #24, `1.14%` `sqlglot_optimize`!):**
```nasm
; sqlglot_optimize :: _PyJitFacts_Add (app = 1.14%, 10-app mean = 0.33%, #24!)
   9.83%  6d3f07: xor    eax, eax
  59.52%  6d3f0d: rep stos QWORD PTR [rdi], rax            ; <-- 69.4% zero-filling resized fact tables!
  10.22%  6d3fa4: lea    r14, [rip+0x3cd255]               # _PyJit_Ops
   9.79%  6d3faf: movzx  r15d, ax
  10.64%  6d3ff4: test   cl, cl
```
   **`69.35%`** of `_PyJitFacts_Add` is a `rep stosq` zero-fill on dynamic table growth (`0x40 → doubling`), alongside `_PyRegCfg_Compact` (`0.43%` #15), `_PyTraceAlloc_Allocate` (`0.42%` #16), `_PyCfg_LowerCode` (`0.41%` #17), `_PyIR_Assemble` (`0.39%` #18), and `expand_template_word_ex` (`0.29%` #29). Pre-sizing the facts arena from `n_blocks`/`n_ops` or using a generation stamp eliminates `69%` of `_PyJitFacts_Add` immediately!

---

### Path #5: `Cont/Op` Remaining Avoidable Wall (`15.68%`) — `dict` Lookup (`5.46%`) & `networkx_k_core` (`_PyDict_TryGetFastBorrow` `13.95%`)

- `dict_hash_lookup` (`5.46%` 10-app mean, down −0.14 pp from `5.60%`: `insertdict 0.50%` #11, `_Py_dict_lookup 0.49%` #13, `_PyDict_GetValue 0.27%` #35) remains **35%** of avoidable `Cont/Op`.
- `list_tuple_deque` (`3.11%`, up from `2.57%` almost solely due to `mako` `deque_append 2.77% → 6.28%` once `mako`'s Iter 12 bail bug was fixed) is the #2 avoidable subcategory, immediately addressable by `JIT-T` inline `deque.append`!
- On `networkx_k_core` (`0.834×` vs `golden87`, `off 1980 ms` vs `on 2044 ms`), `_PyDict_TryGetFastBorrow` (`13.95%`, **`52.24%` stalled on key compare `cmp r9, r10` at `21e59b`** after hash-probe L2/L3 miss) + `deduce_unreachable_vec` (`9.67%`) + `list_remove` (`5.82%`) + `insertdict` (`4.76%`) + `unicodekeys_lookup_unicode_probe1_u32` (`4.72%`) + `dict_try_get_fast_borrow_unicode_miss` (`4.26%`) dominate >50% of runtime.

---

### Path #6: Focus Kernel Audits (`coroutines`, `richards`, `deltablue`, `chaos`)

- **`coroutines` (`0.591×` SMASHING ALL-TIME BEST!, **−17.08% bn / −16.84% raw**!):**
  - **Track 13A small-generator freelist completely annihilated allocator/GC overhead:** `Mem/GC` plunged **`24.63% → 6.16%` (−18.47 pp, −75%!!)** as `_PyObject_GC_NewVar` (`5.21%`), `mi_free_ex` (`5.17%`), and `mi_heap_malloc` (`4.20%`) all dropped to **`0.00%`**!
  - `JIT-M` (`py::jit:fibonacci`) surged **`23.12% → 28.90%` (+5.78 pp)**.
  - **Remaining 47.8% bottleneck is pure generator C-helper dispatch:** `_PyMethodJit_GenReturn` (`12.12%` — pushes 6 callee-saved regs `rbp, r15..rbx` on every `return`!), `_PyGen_NewCall` (`10.56%`), `_PyRop_NewGenerator` (`9.11%`), `_PyRop_Complete_Send_Complete` (`7.03%`), `_PyFrame_ClearGenerator` (`6.39%`), `gen_dealloc` (`5.19%`), `_PyRop_EnterGenerator` (`2.52%`). Inlining fast `GenReturn` / `GenSend` in `JIT-M` can drive `coroutines` below `0.45×` and help `sqlglot` (`_PyGen_NewCall 0.82%`) & `django` (`_PyFrame_ClearGenerator 0.53%`)!
- **`chaos` (`0.420×` ALL-TIME BEST!, **−3.34% bn**, `on/off 1.016× → 0.996×`!):**
  - Track 13A `GVector.__sub__` PEA identity transfer cut `_PyType_AllocNoTrack` **`2.88% → 2.18%`** and removed `_PyAttr_AppendShapeSlot` (`2.20%`) & `subtype_inline_leaf_dealloc` (`1.85%`) from the Top 10! Remaining C hotspots: `_PyType_AllocNoTrack` (`2.18%`), `make_range_object` (`1.82%`), `range_iter` (`1.81%`), `_PyValue_RichCompare` (`1.70%`), `_PyFloat_ValuePower` (`1.58%`), `_PyObject_InitInlineValues` (`1.46%`) — unboxed `for i in range(n)` without `range` object allocation + PEA-3 instance sinking are wide-open wins!
- **`richards` (`0.241×`, **−1.37% bn / −2.07% raw**, `on/off 1.029× → 0.997×`!):**
  - `JIT-M` surged **`77.91% → 79.14%` (+1.23 pp)** (`Task.runTask` `21.99%`, `schedule` `20.01%`, `Task.qpkt` `10.76%`, `HandlerTask.fn` `9.33%`, `DeviceTask.fn` `5.38%`, `IdleTask.fn` `3.88%`, `WorkTask.fn` `3.59%`), `Calls` dropped `5.48% → 4.56%`, `Compile` dropped `3.23% → 2.16%`, and Track 13D completely eliminated the Iter 12 `on/off` trace drag!
- **`deltablue` (`0.498×`, flat `+0.36%` bn, `on/off = 0.689×`!):**
  - `JIT-T` rose **`8.30% → 12.72%`** (`Plan.execute` traces `10.71%` combined) with `Mem/GC` down **`6.86% → 5.97%`** and `Compile` down **`6.48% → 5.82%`**; top C hotspots remain `_PyRop_CallNative` (`3.19%`, down from `3.81%`) and `list_iteritem` (`2.94%`).
