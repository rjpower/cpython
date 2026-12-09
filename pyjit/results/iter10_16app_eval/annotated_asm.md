# Iteration 10 (`abfbc695afd`) Annotated Assembly & Live JIT-M Disassembly Audit

**Binary:** `tj95-release` @ `abfbc695afd` (`pyjit-golden-20261209-iter10-rel32-setcontains-dealloc-poly`)  
**Source Data:** `hot_annotates.txt` (`perf record -F 997 -e cycles:u`, `-X jit_perf_map`, `perf annotate -M intel`, live `/proc/self/mem` x86-64 disassembly of top-40 `py::jit:` methods across 13 runs + targeted `coroutines` & `richards` `TRACE=on` kernel profiles).

---

## 1. Live `JIT-M` Instruction Mix (8-App Mean, 64B Frame Offsets)

*(64-byte `_PyInterpreterFrame`: header `[r13+0x00..0x3f]`, `instr_ptr` at `[r13+0x20]`, `return_pc` at `[r13+0x30]`, `slots[0]` at `[r13+0x40]`. Native Python `call r11`, intra-unit `call rel32`, Track 10A cross-unit patched `call rel32` into any `py::jit:` unit, and `ret` instructions are attributed to `call_dispatch_tstate` so `c_helper_call` remains strictly C-helper calls.)*

| Micro-Category Inside `JIT-M` | Iter 8 Share | Iter 9 Share | **Iter 10 Share** | Delta (`I10 − I9`) | Iter 10 % Total Cycles | Notes |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Guards / branches / tag checks | 31.96% | 32.89% | **34.86%** | +1.97 pp | **6.20%** | Track 10B +31 inlined sites + Track 10C inline `issubclass`/`getattr`/`Call.PolyExact` PIC guards |
| Register ALU / moves / tag shifts | 24.70% | 24.87% | **21.70%** | **−3.17 pp** | **4.24%** | **Dropped −3.17 pp** as direct `call rel32` eliminated `mov r11`/`r10` setup & inline PIC tightened hot loops |
| Frame-slot loads/stores (`[r13+>=0x40]`) | 15.11% | 14.26% | **14.12%** | **−0.14 pp** | **2.57%** | Steady decline as `JIT-M` total share rose to `19.99%` (`+0.41 pp`) |
| Object/type/dict/card heap memory loads | 8.74% | 8.60% | **9.41%** | +0.81 pp | **1.76%** | Inline `getattr`/L1-cache/bitmap probes inside JIT-M replacing C helpers |
| Call dispatch / `tstate` / resume stubs | 6.22% | 5.74% | **6.65%** | +0.91 pp | **1.25%** | Includes `call rel32` (`0.08%` of JIT-M vs `0.00%` `call r11`!) & `ret` (`0.16%`) + `tstate` drain checks |
| Stack spills / `tpl_slot` (`[rsp+off]`) | 5.42% | 4.65% | **4.93%** | +0.28 pp | **0.88%** | Slight rise from +31 deeper inlined sites (`Call.Poly` + `GetAttr.Property`) |
| Inline RC (`inc`/`dec [reg]`, `owned_mask`) | 3.80% | 4.57% | **3.61%** | **−0.96 pp** | **0.73%** | **Dropped −0.96 pp** via Track 10C typed close & borrowed-arg inlining |
| Dynamic `_PyFb*` / RIP-relative loads | 2.23% | 1.96% | **2.61%** | +0.65 pp | **0.51%** | Inline `Call.PolyExact` / `GetAttr` PIC feedback loads |
| C-helper `call` instructions | 1.00% | 1.43% | **1.13%** | **−0.30 pp** | **0.21%** | **Dropped −0.30 pp** as Track 10C inlined `Set.Contains`/`issubclass`/`getattr` out of C calls! |
| Frame header writes (`[r13+<0x40]`) | 0.81% | 1.03% | **0.96%** | **−0.07 pp** | **0.18%** | `Frame.return_pc` / `instr_ptr` live across native calls |

- **Static `ip_stores_top40`, `retpc_stores_top40`, Direct `call rel32`, & `leaf_entry v2` Coverage:** `zdup` remains **`0`** across all 13 runs. Track 10A replaced **`94.0%`** of all `fast_entry` `call r11` sites (`979 → 59` across the 8 canonical census apps; **`0`** remaining on `pprint_pformat`, `tomli_loads`, `mako`!) with **`600` live-patched 5-byte direct `call rel32` sites** (`1,326` live-patched sites across all 13 `perf record` runs!), cutting **live `memory_in_use` on 9/13 runs**, **`.hot` bytes on 6/13** (`docutils −3.0%`), and **L1i MPKI on 9/13**. `django_template` cut static `ip_stores_top40` **`234 → 138` (−41%)** and `retpc_stores_top40` **`70 → 57`**. Widened `leaf_entry v2` doubled unique methods **`16 → 31`** (`32` summary log) across 8 apps (`docutils 8→16`, `sqlalchemy 2→5`, `sympy 3→5`), with `0` apps left at zero.

---

## 2. Top 7 Hottest Remaining Code Paths & Iter 10 Structural Findings (Annotated x86-64)

### Path #1: Track 10D Slashed `Mem/GC` −1.12 pp (`12.24% → 11.12%`) — Yet Allocator/Deallocator Still Occupies ALL 5 of the Top 5 Non-Irreducible C Symbols (`4.80%` Alone, `11.83%` Incl. GC)!

Track 10D delivered every assembly-verified dealloc win projected in Iteration 9:
- **`py_dealloc_gc`:** **`0.455% → 0.000%` (−100%!)** — folded directly into `_Py_Dealloc` with C-stack pointer headroom check.
- **`tuple_dealloc`:** **`1.218% → 0.750%` (−38.4%!)** — dropped from #1 to #5 (`pprint 2.03%→0.92%`, `tomli 1.66%→0.71%`, `sympy 1.92%→1.37%`) with unrolled len=1/2/3 fast paths.
- **`list_dealloc`:** **`0.472% → 0.353%` (−25.2%!)** — dropped from #10 to #23.
- **`dict_dealloc`:** **`0.374% → 0.317%` (−15.2%!)** — knocked out of Top 25 to #27.
- **`unicode_dealloc`:** **`0.363% → 0.259%` (−28.7%!, `mako 1.62%→1.00%` −38%!)** — **COMPLETELY FRAMELESS & STACK CANARY `fs:0x28` 100% GONE** (cold interned path split to `unicode_dealloc.cold`!):
```nasm
; mako :: unicode_dealloc (app = 1.00%, down from 1.62%, 10-app = 0.26% — OUT of Top 25!)
   0.00%  2f2b80: endbr64                                ; NO push rbp, NO sub rsp, NO fs:0x28 canary!
   0.00%  2f2b84: movzx  edx, WORD PTR [rdi+0x6]
   0.00%  2f2b88: test   dl, 0xc0
   0.00%  2f2b8b: je     2f2bd8
   9.88%  2f2b99: cmp    QWORD PTR [rdi+0x8], rax        ; PyUnicode_Type
   0.00%  2f2b9d: jne    unicode_dealloc.cold
  29.89%  2f2bae: lea    rcx, [rax+0x35b8]               ; TLS unicode freelist
   9.86%  2f2bc2: mov    rdx, QWORD PTR [rax+0x8]
  50.37%  2f2bc6: cmp    rdx, 0x3f                       ; 50.4% freelist cap check
   0.00%  2f2bca: jbe    2f2c00                          ; push to freelist + ret (pure leaf!)
```

**Yet ALL 5 of the Top 5 non-irreducible C symbols remain alloc/dealloc (`mi_free_ex` `1.16%`, `mi_heap_malloc` `1.08%`, `_Py_Dealloc` `1.05%`, `_mi_page_malloc_zero` `0.76%`, `tuple_dealloc` `0.75%`):**
1. **`_Py_Dealloc` (`1.05%`, #3; `1.64%` `django`, `1.33%` `pprint`, `1.19%` `tomli`) still pays a `59.3%` tag-check stall + TLS `tstate` load + indirect `jmp rdx` on every generic JIT `CLOSE`:**
```nasm
; django_template :: _Py_Dealloc (app = 1.64%, 10-app mean = 1.05%, #3!)
   4.44%  24ea10: endbr64
   9.15%  24ea1c: jne    py_dealloc                      ; tracemalloc check
   4.72%  24ea1e: movzx  eax, WORD PTR [rdi+0x6]
   0.00%  24ea22: mov    rsi, QWORD PTR [rdi+0x8]
   0.00%  24ea26: and    eax, 0x30
   0.00%  24ea29: mov    rdx, QWORD PTR [rsi+0x30]       ; tp_dealloc
  59.30%  24ea2d: cmp    ax, 0x20                        ; <-- 59.3% STALL WAITING ON [rdi+0x6]/[rsi+0x30]!
   0.00%  24ea31: je     24ea38                          ; GC-tracked path (folded py_dealloc_gc)
   0.00%  24ea33: jmp    rdx
   0.00%  24ea40: mov    rax, QWORD PTR fs:[rax]         ; TLS tstate load (JIT already has tstate in r12!)
  13.59%  24ea5a: cmp    rcx, 0x1ffff                    ; C-stack headroom check
   8.80%  24ea76: jmp    rdx                             ; indirect tp_dealloc jump!
```
2. **Mimalloc pointer-chasing stalls dominate #1, #2, and #4 (`3.00%` combined!):**
   - `mi_free_ex` (`1.16%`, #1; `2.38%` `mako`): `33.20%` `jne mi_free_generic_local` + `21.08%` `mov rax, [rdi+0x18]` + `16.79%` `sub WORD PTR [rdi+0x20], 1`.
   - `mi_heap_malloc` (`1.08%`, #2; `1.67%` `sqlglot`): **`78.80%`** on `add WORD PTR [rax+0x20], 1` stalled on `mov rcx, [rdx]` (`rdx` = freelist head)!
   - `_mi_page_malloc_zero` (`0.76%`, #4; absorbed `_PyObject_MiMalloc` `0.62% → 0.00%`; `1.44%` `mako`, `1.40%` `docutils`): **`60.07%` `mako` / `76.43%` `docutils`** on the exact same `add WORD PTR [rsi+0x20], 1` stalled on `mov rax, [rcx]`!
   - **PEA-2 remained flat at `22` sites (`0` in 6 of 10 apps)** — every non-sunk temporary tuple/list/object still hits `mi_heap_malloc` → `_Py_Dealloc` → `mi_free_ex`.

---

### Path #2: Track 10A Direct `call rel32` Swept 94% of `fast_entry` Callsites (`979 → 59` `call r11`) & Cured `coroutines` (`−9.3%`), Leaving Inline `eval_breaker` Checks & Generator C Helpers

1. **Direct patched `call rel32` verified live in `pprint_pformat :: PrettyPrinter.format` (`3.75%` total):**
```nasm
; pprint_pformat :: PrettyPrinter.format (fn = 3.75% total, win = 10.82% fn)
   2.42%  +0255: mov    rdi, rax
   0.00%  +0258: mov    eax, DWORD PTR [rdi+0x38]        ; load child->depth
   0.00%  +025b: cmp    eax, 0x40                        ; bounded C-stack recursion guard
   0.27%  +025e: jae    fallback_lbl
   0.00%  +0264: call   0x5bd12bc3c01f                   ; <-- DIRECT 5B `call rel32`! ZERO `mov r11; test; je`!
   3.77%  +0269: test   rax, rax                         ; bail check
   0.00%  +026c: je     bail_lbl
   0.00%  +0272: mov    QWORD PTR [r13+0x70], rax        ; store return value directly
   1.09%  +0276: test   BYTE PTR [r12+0x19], 0x3         ; <-- eval_breaker check STILL inline at every callsite!
   0.00%  +027c: jne    drain_lbl
```
   Compare to Iter 9's `sqlglot::_norm_args`: the 16-byte indirect `mov r11, [r10-0x38]; test r11, r11; je; call r11` sequence is completely gone on `600` callsites across the 8 census apps (`1,326` across 13 `perf record` runs), cutting L1i MPKI on 9/13 runs and `JIT-M` `reg_alu_mov` by **−3.17 pp**! Folding the `eval_breaker` check into callee return (so callers test only `rax == 0`) eliminates the remaining inline `test BYTE PTR [r12+0x19], 0x3; jne` (`1.09%` of `PrettyPrinter.format`) from every hot callsite.

2. **`coroutines` (`−9.30%` bn / `−7.25%` raw, `0.867× → 0.786×`) — `fibonacci.cold` (`4.98%`) 100% ELIMINATED (`0.00%`!):**
   Live `perf record` on `coroutines` confirms `py::jit:fibonacci` (`24.00%`) executes 100% in `.hot`, with ZERO samples in `.cold`! The entire remaining cost of `coroutines` is C generator allocation/teardown/return helpers: `_PyMethodJit_GenReturn` (`10.60%`), `_PyRop_NewGenerator` (`8.31%`), `_PyGen_NewCall` (`7.01%`), `_PyFrame_ClearGenerator` (`5.84%`), `_PyRop_Complete_Send_Complete` (`5.12%`), `gen_dealloc` (`4.84%`), `_PyRop_EnterGenerator` (`4.43%`), `_PyObject_GC_NewVar` (`4.25%`), `mi_heap_malloc` (`4.16%`), `mi_free_ex` (`3.99%`). Pooling small generator objects (freelist) and inlining `GenReturn`/`EnterGenerator` directly targets both `coroutines` and `generators` (`+5.8%`).

---

### Path #3: Track 10C Crushed `tomli_loads::_PySet_Contains` (−96%!), `pprint` `Attr` (−62%!) & `richards` `Call.PolyExact` (−100%!)

1. **`tomli_loads :: parse_key_part` (`5.31%` total) — Live Inline ASCII Bitmap Probe Replaced `_PySet_Contains` (`2.16% → 0.08%`, −96%!):**
```nasm
; tomli_loads :: parse_key_part (fn = 5.31% total, win = 12.12% fn)
   0.00%  +06cc: mov    rdx, rcx                         ; ch = ord(c)
   0.00%  +06cf: mov    rsi, rdx
   0.00%  +06d2: sar    rsi, 0x6                         ; word_idx = ch >> 6
   0.00%  +06d6: shl    rsi, 0x3                         ; byte_off = word_idx * 8
   1.45%  +06da: lea    rax, [rax+0x40]                  ; &set->ascii_bitmap[0]
   0.25%  +06de: mov    rax, QWORD PTR [rax+rsi*1]       ; load 64-bit bitmap word
   8.74%  +06e2: and    rdx, 0x3f                        ; bit = ch & 63
   0.00%  +06e6: mov    rcx, rdx
   0.00%  +06e9: sar    rax, cl                          ; probe bit!
   0.00%  +06ec: test   al, 0x1
   0.96%  +06ee: je     miss_lbl
```
   Note: `bt QWORD PTR [rax+0x40], rdx` (or `shr` + `bt`) could tighten those 8 instructions even further, while `_PySet_Contains` is already gone (`2.16% → 0.08%`), propelling `tomli_loads` to **`0.4050×` (`2.47×` faster than CPython!)**.

2. **`pprint_pformat` (`−7.27%` bn / `−7.12%` raw to `0.5905×`!) — Track 10C Inlined `issubclass` & `getattr`:**
   - `_Py_type_getattro_impl`: **`2.29% → 0.01%` (−99.6%!)**
   - `builtin_issubclass`: **`1.39% → 0.00%` (−100%!)**
   - `_PyValue_GetOptionalAttr`: **`0.55% → 0.00%` (−100%!)**
   - `tuple_dealloc`: **`2.03% → 0.92%` (−55%!)**
   - `Attr` bucket halved (**`5.2% → 2.0%`**), `JIT-M` surged **`32.3% → 35.9%`**, retired insns dropped **−4.6%**, and L1d MPKI dropped **−27.8% (`6.68 → 4.82`)**!
   - **What remains on `pprint_pformat`:** `ir_tail_Call_Exact` (`2.27%`), `_PyRop_RetireFixed` (`2.01%` — Track 10A scalar loop spends **`39.95%` on `test rdi, rdi` + `22.18%` on `sub [rdi], 1; jne`**!), `unicode_join_values_ascii_fast` (`1.94%`), `_PyEval_call_take_loop` (`1.78%`), `ir_tail_ForIter_Generic` (`1.75%`), `_Py_Dealloc` (`1.33%`), `_PyThreadState_PushFrameUnchecked` (`1.26%`).

3. **`richards` (`−7.30%` bn / `−4.69%` raw to `0.244×`, `TRACE=off 0.241×` = Full Recovery to Iter 7!):**
   Track 10C's `Call.PolyExact` PIC wiped out **`_PyRop_PushPolyExact` (`2.33% → 0.00%`)**, lifted **`JIT-M` to `76.56%`** (`Task.runTask` `22.37%`, `schedule` `17.74%`, `Task.qpkt` `9.67%`, `HandlerTask.fn` `9.00%`, `DeviceTask.fn` `6.11%`, `IdleTask.fn` `4.41%`, `WorkTask.fn` `2.07%`), and reduced `_PyObject_GenericSetAttrWithDictValue` (`3.26% → 2.33%`) and `_PyEval_JitDispatch` (`2.09% → 1.71%`).

---

### Path #4: Remaining `Calls` (`13.14%`, `ir_tail_*` = `4.48%`) — `_PyRop_CallNative` (10/10 Apps!), `_PyEval_VectorValue`, `_PyRop_RetireFixed` & `call_bind_dict_destinations`

1. **`_PyRop_RetireFixed` (`0.35%`, #22; `2.01%` `pprint_pformat`)** — Track 10A's tight scalar loop replaced the SIMD null scan (`mako 1.44% → 0.90%` −38%), exposing why `pprint` still spends `2.01%` there:
```nasm
; pprint_pformat :: _PyRop_RetireFixed (app = 2.01%, 10-app mean = 0.35%, #22)
   5.53%  6a1480: add    rax, 0x8
   1.02%  6a1484: cmp    rax, rdx
   5.57%  6a1487: jae    6a14e0
   0.00%  6a1489: mov    rdi, QWORD PTR [rax]
  39.95%  6a148c: test   rdi, rdi                        ; <-- 40.0% STALL ON NULL CHECK!
   2.55%  6a148f: je     6a1480
   5.06%  6a1494: jne    6a1480                          ; inline int/immortal mask
   0.51%  6a1496: sub    DWORD PTR [rdi], 0x1
  22.18%  6a1499: jne    6a1480                          ; <-- 22.2% STALL ON DECREF!
```
   `pprint` only hits `_PyRop_RetireFixed` (`2.01%`) and `_PyEval_call_take_loop` (`1.78%`) because `ir_tail_Call_Exact` (`2.27%`) and `ir_tail_ForIter_Generic` (`1.75%`) still fall back to the interpreter! Lowering those remaining `pprint` call/iter sites eliminates all four simultaneously (`~7.8%` of `pprint`!).
2. **`_PyRop_CallNative` (`0.47%`, #10, hits ALL 10/10 apps! `1.09%` `django`, `0.97%` `sqlalchemy`)** spends `13.28%` on prologue + `13.52%` decoding the IR call word header + `PyMethod`/`PyCFunction` type checks — directly inlinable for monomorphic `METH_O`/`METH_FASTCALL` C methods in Method JIT!
3. **`sympy_expand :: call_bind_dict_destinations` (`1.41%` `sympy`)** — Track 10D **100% eliminated its stack canary (`fs:0x28`)**, yet it still runs an `O(nparams)` linear scan over `co_localsplusnames` (`12.73%` stripping pointer tags in the inner loop). Caching a small kwarg-name→slot map on `_PyCodeExec` cuts this directly alongside `_PyEval_VectorValue` (`0.47%`, #11; `1.89%` `sympy`, `14.4% + 10.8%` checking `exec->jit_entries`).

---

### Path #5: `Attr` Broke Below `5%` (`4.96%`), Yet ALL Top `Attr` Symbols STILL Stall `40%–51%` on the Exact Same 2-Way L1 Type-Cache Miss!

Even after Track 10B inlined **`65` `GetAttr.Property` sites** (+15!) and Track 10C wiped out `pprint`'s `_Py_type_getattro_impl` (`2.29% → 0.01%`), **four Top-25 `Attr` symbols STILL stall on the exact same 2-way L1 type-cache tag comparison:**
```nasm
; django_template :: _PyType_LookupValueAndVersion (app = 1.62%, 10-app mean = 0.55%, #8!)
  13.70%  2b5a7f: mov    rdx, QWORD PTR [rax+0x1f6e0]    ; interp->type_cache
   4.74%  2b5ab7: cmp    edi, DWORD PTR [rax]            ; way-0 tp_version_tag load
  40.03%  2b5ab9: jne    2b5b38                          ; <-- 40.0% L1 TYPE-CACHE WAY-0 MISS!
  13.98%  2b5adc: mov    QWORD PTR [r9], rax
```
```nasm
; docutils :: _PyObject_GenericGetAttrValue (app = 1.26%, 10-app mean = 0.38%, #17!)
   0.00%  25782a: cmp    r9d, DWORD PTR [r8]
  47.11%  25782d: jne    257880                          ; <-- 47.1% L1 TYPE-CACHE WAY-0 MISS!
```
```nasm
; django_template :: generic_getattr_value (app = 1.04%, 10-app mean = 0.34%, #25!)
  20.39%  258a82: jne    258af0                          ; <-- 20.4% way-0 tag miss!
  50.74%  258ab8: je     258b58                          ; <-- 50.7% way-0 miss / slow dispatch!
```
```nasm
; sqlglot_optimize :: generic_getattr_value_nonfast_entry (app = 0.97%, 10-app = 0.42%, #13!)
  44.80%  256a8b: test   rdx, rdx                        ; <-- 44.8% stall on descriptor check!
```
Packing **4×16B ways into a single 64B cache line** (doubling associativity with zero extra cachelines touched) + inline `GetMethod` (`_PyValue_GetMethod` `0.29%`, #30, `1.18%` `docutils`) + `SetAttr.PolyShape` PIC (`richards` `_PyObject_GenericSetAttrWithDictValue` `2.33%`) directly attacks the entire remaining `Attr` bucket (`sympy` `11.1%`, `docutils` `8.9%`, `sqlalchemy` `7.5%`, `django` `6.2%`, `sqlglot` `5.1%`).

---

### Path #6: Avoidable `Cont/Op` Hit a New Low (`15.94%`), Exposing `dict` (`5.71%`), `_PyValue_Hash` (`0.36%`, #20), `mako` `deque` (`11.5%`), & `123` Un-Inlined `GetItem.Getitem` Sites

1. **`networkx_k_core :: dictiter_next_key_value` PLUNGED −37.7% (`4.96% → 3.09%`, −1.87 pp!)** via Track 10D prefetch/fast path, pushing `networkx_k_core` below `2000 ms` (`1995.2 ms`, −1.98% raw)! Remaining `networkx` cost is pure DRAM-bound dict probing (`_PyDict_TryGetFastBorrow` `14.36%`, `dict_lookup_unicode_miss` `5.40%` — `80.3%` on hash cmp, `insertdict` `4.79%`, `unicodekeys_lookup_unicode_probe1_u32` `4.57%`) + `list_remove` (`5.85%`) + `deduce_unreachable_vec` (`9.69%`).
2. **`_PyValue_Hash` (`0.36%`, #20, hits 9/10 apps; `0.85%` `sqlglot`)** spends **`27.34%` comparing `tp_hash`** + `13.17%` `PyUnicode_Type` check + `12.80%` `PyLong_Type` check + `10.44%` cached `str->hash` check — inlining inline-int and cached-`str` hash checks in Method JIT removes this out-of-line C call across 9/10 apps!
3. **`mako` `deque_join_ascii_fast` dropped −28% (`8.23% → 5.92%`)**, yet `deque_append` (`3.78%`, #18 — **`33.94%` on `cmp [rdi+0x40], rdx` maxlen check + `24.04%` post-INCREF branch + `10.54%` `endbr64`!**) and `deque_clear.part.0` (`1.79%` — **`44.18%` on `sub [rdi], 1; je` + `16.55%` loop!**) STILL account for `5.57%` of `mako`! Inlining the 6-instruction `deque.append` fast path (`rightindex < 63 && maxlen < 0`) in Trace/Method JIT attacks `3.78%` on `mako` immediately.
4. **`123` un-inlined `GetItem.Getitem` sites** across the 8 apps still had `0` sites inlined in Iteration 10.

---

### Path #7: `TRACE=off` (`0.6846×`) Now Beats `TRACE=on` (`0.6865×`) Across ALL 16 Apps Because `trace_policy.c` Linked-Exit Thrash Still Persists (`1,021,567` Exits on `hexiom`!)

Across the 16-app suite, Method JIT alone (`TRACE=off`: **`0.6846×`** vs baseline, **`0.7489×`** on Other 8!) now outperforms `TRACE=on` (`0.6865×` / `0.7583×`!) because `trace_policy.c` still excludes linked side exits from `window_exits`:
- **`hexiom` (`on/off = 1.055×`):** `constraint_pass:142` (`697K` iters / `618K` exits = `88.6%` exit/iter), `Done.remove_unfixed:8` (`174K` iters / `273K` exits!), and `constraint_pass:79` (`250K` iters / `188K` exits = `75.2%`) STILL churn **`1,021,567` linked side exits** (`exits_to_copy = 68,284`, identical to Iter 9!).
- **`docutils` (`1.027×`), `argparse_many_optionals` (`1.030×`), `chameleon` (`1.022×`), `html5lib` (`1.010×`)** pay net trace compile/exit drag (`Compile` rose `+0.38 pp` to `7.91%`: `mj_dom_build` `0.44%` #12, `_PyIR_Assemble` `0.40%` #15, `_PyTraceAlloc_Allocate` `0.34%` #24, `mj_dom_step_ins` `0.33%` #26 — while Track 10D knocked `_PyRegCfg_Compact` out of the Top 25: `0.36% → 0.27%`!).
- Meanwhile `mako` (`0.897×`), `tomli_loads` (`0.996×`), `dulwich_log` (`0.991×`), `networkx_k_core` (`0.993×`), and 29 kernels (`on/off = 0.728×`, `0.934×` excl. `unpack`) show clear positive trace value. Counting `exits_total` in `trace_policy.c`'s mean-trip retirement check is the single highest-ROI surgical fix heading into Iteration 11!
