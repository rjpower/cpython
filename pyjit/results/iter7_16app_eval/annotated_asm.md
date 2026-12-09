# Iteration 7 (`8887ec8c485`) Annotated Assembly & Live JIT-M Disassembly Audit

**Binary:** `tj95-release` @ `8887ec8c485` (`pyjit-golden-20261208-iter7-twotier-pea2-regalloc-pic-trace`)  
**Source Data:** `hot_annotates.txt` (`perf record -F 997 -e cycles:u`, `-X jit_perf_map`, `perf annotate -M intel`, live `/proc/self/mem` x86-64 disassembly of top-40 `py::jit:` methods across 12 apps + targeted `deepcopy_memo` profile).

---

## 1. Live `JIT-M` Instruction Mix (8-App Mean, 64B Frame Offsets)

*(64-byte `_PyInterpreterFrame`: header `[r13+0x00..0x3f]`, `instr_ptr` at `[r13+0x20]`, `return_pc` at `[r13+0x30]`, `slots[0]` at `[r13+0x40]`.)*

| Micro-Category Inside `JIT-M` | Iter 6 Share | **Iter 7 Share** | Delta | Iter 7 % Total Cycles | Notes |
| --- | ---: | ---: | ---: | ---: | --- |
| Guards / branches / tag checks | 27.77% | **31.56%** | +3.79 pp | **5.18%** | Expanded inline 2-way Attr PIC + inline `r12` freelist/alloc guards + Tier-1 unoptimized guards |
| Register ALU / moves / tag shifts | 19.97% | **23.33%** | +3.36 pp | 3.95% | Inline PIC tag/version compares & `r12` freelist pointer math |
| Frame-slot loads/stores (`[r13+>=0x40]`) | 11.93% | **13.67%** | +1.74 pp | 2.20% | Unpromoted Tier-1 methods skip carries & slot forwarding (`sqlalchemy`, `sqlglot`, `argparse`) |
| Object/type/dict/card heap memory loads | 12.41% | **9.50%** | **−2.91 pp** | 1.58% | **Dropped −2.91 pp** via 2-way Attr PIC + Carry v2 / loop pinning |
| Call dispatch / `tstate` / resume stubs | 12.02% | **8.38%** | **−3.64 pp** | 1.32% | **Biggest drop (−3.64 pp)!** Tier-1 skips inline dispatch (shifts back to `ir_tail_*` on `sqlalchemy`) |
| Stack spills / `tpl_slot` (`[rsp+off]`) | 4.16% | **5.41%** | +1.25 pp | 0.84% | Carry v2 / inline PIC register pressure spills |
| Inline RC (`inc`/`dec [reg]`, `owned_mask`) | 7.86% | **4.39%** | **−3.47 pp** | 0.72% | **Second biggest drop (−3.47 pp)!** |
| Dynamic `_PyFb*` / RIP-relative loads | 1.79% | **1.57%** | −0.22 pp | 0.26% | |
| C-helper `call` instructions | 0.96% | **1.45%** | +0.49 pp | 0.23% | |
| Frame header writes (`[r13+<0x40]`) | 1.12% | **0.76%** | −0.36 pp | 0.12% | |

- **Static `ip_stores_top40` & `retpc_stores_top40`:** `zdup` remains **`0`** across all 12 apps. Steady-state hot apps trimmed `ip_stores` (`django` `163→134`, `tomli` `238→215`, `docutils` `386→370`, `sqlglot` `223→208`, `networkx` `245→208`), while `argparse` jumped `47→258` (`retpc 9→97`) because Tier-1 doubled compiled codes (`42→91`).

---

## 2. Top 7 Hottest Remaining Code Paths & Iter 7 Regressions (Annotated x86-64)

### Path #1: Immediate Bug — Mode-1 Partial-Body Inlining Bailout (`deepcopy_memo` `+53.7%`, `deepcopy` `+15.9%`, `deepcopy_reduce` `+10.4%`)

Profiling `deepcopy_memo` (`TRACE=off`, where Iter 7 regressed `+58.7%` raw!) immediately exposed a single catastrophic regression in Track 7B (`2e8e9d7fb8a`):

```text
# perf report on deepcopy_memo (TRACE=off, 743 samples)
  20.82%  python  [.] materialize_one_frame              <-- VIRTUAL FRAME MATERIALIZATION STORM!
  11.01%  python  [.] ir_tail_Return_Empty               <-- INTERPRETER FALLBACK AFTER BAILOUT!
  10.09%  [JIT]   [.] py::jit:_deepcopy_list
   5.28%  python  [.] set_lookkey
   4.17%  python  [.] ir_tail_TestBranch_Set_CONTAINS_TT
   3.64%  python  [.] dict_lookup_general
   3.14%  python  [.] ir_tail_Call_BuiltinFast_LT
   1.85%  python  [.] _PyMethodJit_MaterializeInlined
   ... (~25%+ total cycles burned in ir_tail_* interpreter!)
```

And `-X method_dump=inline` pinpoints the exact sites:
```text
[method-jit:inline] _deepcopy_list  w13 -> deepcopy (9/95 words, owned=1, kind=0, branches=1, writes=0, depth=1, rets=1)
[method-jit:inline] _deepcopy_tuple w7  -> deepcopy (9/95 words, owned=1, kind=0, branches=1, writes=0, depth=1, rets=1)
[method-jit:inline] _deepcopy_dict  w17 -> deepcopy (9/95 words, owned=1, kind=0, branches=1, writes=0, depth=1, rets=1)
[method-jit:inline] _deepcopy_dict  w20 -> deepcopy (9/95 words, owned=1, kind=0, branches=1, writes=0, depth=1, rets=1)
```

**Root Cause:** `copy.deepcopy(x, memo=None)` starts with a 9-word memo-hit fast path (`d = id(x); y = memo.get(d, _nil); if y is not _nil: return y`). Track 7B's Mode-1 builtin-call partial inliner (`method_inline_vframe.c`) now inlines those 9 words into `_deepcopy_list`/`_deepcopy_tuple`/`_deepcopy_dict`. On every memo **miss** (the common case for uncopied elements!), execution hits the non-inlined branch, calls `_PyMethodJit_MaterializeInlined` → `materialize_one_frame` (**`20.82%`**), and **bails out into the `ir_tail_*` interpreter for the remaining 86 words of `deepcopy()`** instead of running Tier-2 JIT `deepcopy`! Fixing this single partial-inline hot-bailout defect recovers `+54%` on `deepcopy_memo`, `+16%` on `deepcopy`, and `+10%` on `deepcopy_reduce`, pulling the 29-kernel geomean straight from `0.483×` down to `~0.464×` (`−2.1%` faster than Iter 6!).

---

### Path #2: Continuation-Table Python Call ABI, Unpromoted Tier-1 `ir_tail_*` Fallbacks & Un-Sunk Tuple Returns (`Calls` `13.52%` + `JIT-M` dispatch `1.44%` + `tuple_dealloc` `1.13%` = `16.09%`)

Out-of-line Python calls remain the **single largest steady-state bottleneck** (`78.3%` of deduplicated Python calls across 8 apps — `2,281 / 2,912`, including **`878` `Call.Exact` + `164` `Call.BoundExact`** — still cross the continuation-table ABI), and Track 7A's Two-Tier policy left warm methods stuck in Tier-1 (`sqlalchemy`: `180` T1 / `100` T2 → `ir_tail_*` jumped `7.59% → 9.64%`, wall time `+8.7%`; `sqlglot`: `93` T1 / `69` T2 → `ir_tail_*` `4.64% → 5.07%`, wall time `+5.6%`):

```nasm
; django_template :: keep_lazy.<locals>.decorator.<locals>.wrapper (fn = 2.192% total, win = 23.82% of fn!)
   4.77%  +0857: shl      r10, 0x3
   0.00%  +085b: cmp      rax, r10
   4.76%  +086b: jmp      QWORD PTR [r11+rax*1]       ; indirect continuation-table jump!
  14.28%  +086f: endbr64                              ; resume-stub IBT/branch-target stall!
   0.00%  +0873: sub      rsp, 0xd8
   0.00%  +087a: mov      r12, rdi
   0.00%  +087d: mov      r13, rsi
```

```nasm
; pprint_pformat :: PrettyPrinter.format (fn = 3.022% total, win = 7.13% of fn)
   6.30%  +0000: endbr64                              ; indirect entry-stub stall
   0.28%  +0004: sub      rsp, 0x18
   0.00%  +0008: mov      r12, rdi
   0.00%  +000b: mov      r13, rsi
   0.55%  +001c: cmp      rcx, rax                    ; depth check
   0.00%  +002f: mov      QWORD PTR [r13+0x30], r11   ; store return_pc
```

```nasm
; pprint_pformat :: _PyRop_RetireFixed (app = 2.01%, 10-app mean = 0.42%)
   9.48%  682f4d: movdqu   xmm1, XMMWORD PTR [rdx-0x10] ; SIMD null-scan over ALL frame slots!
  10.35%  682f5a: movdqa   xmm3, xmm0
   3.73%  682f63: por      xmm0, xmm3
   3.27%  682f67: movq     rax, xmm0
  12.23%  6830ac: jne      682f32                       ; per-slot RC decref
```

```nasm
; sympy_expand :: _PyEval_VectorValue (app = 1.87%, 10-app mean = 0.59%, #6 non-irred C symbol)
  12.02%  3be733: jne      3be749                       ; co_flags check on PyFunction
   4.00%  3be8a3: movzx    edi, WORD PTR [r8+0x3c]      ; frame push & slot zeroing
  12.03%  3be8a8: sub      esi, 0x8
  12.03%  3be80d: pop      r14                          ; epilogue stall after C->Py return
```

**And `#1` non-irreducible C symbol remains `tuple_dealloc` (`1.13%` 10-app mean, `2.12%` `tomli_loads`, `1.66%` `sqlalchemy`, `1.50%` `sympy`):**
Track 7C's unrolled `n==2`/`n==3` fast path cut `tuple_dealloc` slightly (`1.22% → 1.13%`), yet `endbr64` indirect `tp_dealloc` dispatch + element decref + TLS freelist push still dominate because **PEA Phase 2 sunk only `12` sites across all 8 apps** (`10` in `docutils`, `2` in `dulwich`, **`0` in `tomli`, `sqlalchemy`, `sympy`, `django`, `sqlglot`, `pprint`, `argparse`**!) — returning a 2-tuple across a non-inlined `Call.Exact` escapes PEA completely:

```nasm
; tomli_loads :: tuple_dealloc (app = 2.12%, 10-app mean = 1.13%, #1 non-irred C symbol)
  16.21%  2986f0: endbr64                              ; indirect tp_dealloc call stall!
   3.18%  2986f4: test     BYTE PTR [rdi+0x6], 0x10    ; atomic/untracked check
   4.29%  298794: test     cl, 0x1                     ; GC tracked check
   3.24%  2987a1: lea      r8, [PyTuple_Type]
   1.08%  2988e4: mov      rcx, QWORD PTR [rdx+0x20]   ; unrolled n==2 path (new in Iter 7!)
   4.20%  298900: test     rcx, rcx                    ; elem[0] close
   3.29%  298903: je       29891d
```

**Wasted work:** Direct native C-stack `call rel32` / `ret` ABI for monomorphic `Call.Exact`/`Call.BoundExact` + 2-register `(rax, rdx)` tuple-return protocol for callers that immediately `UnpackSequence 2` (or inlining those leaf/parser callees without Mode-1 bailout) attacks **`~16%`** directly.

---

### Path #3: Out-of-Line Allocation/Free Churn — `mi_heap_malloc` (`1.01%`), `mi_free_ex` (`0.98%`), `list_dealloc` (`0.65%`), `_PyObject_MiMalloc` (`0.58%`), `_Py_Dealloc` (`0.43%`) = `3.65%` (+ `tuple_dealloc` `1.13%` = `4.78%`)

Track 7B added `r12`-direct freelist / `mi_heap` pop inside Tier-2 `JIT-M`, trimming `_PyObject_MiMalloc` (`0.66% → 0.58%`) and `mi_heap_malloc` on `sqlglot` (`2.13% → 1.19%`, **−44%!**) and `docutils` (`1.17% → 0.93%`). **Yet `mi_heap_malloc` (`1.01%`, #2), `mi_free_ex` (`0.98%`, #3), `list_dealloc` (`0.65%`, #5), and `_PyObject_MiMalloc` (`0.58%`, #7) remain 4 of the top 7 non-irreducible C symbols** because C helpers (`dict`, `list`, `unicode`, `tuple`, `PyEval`) and Tier-1 methods still call them out-of-line:

```nasm
; django_template :: mi_heap_malloc (app = 1.89%, 10-app mean = 1.01%, #2 non-irred)
   5.49%  275295: mov    rax, QWORD PTR [rdi+rax*8+0x100] ; page = heap->pages_free_direct[wsize]
  28.12%  27529d: mov    rdx, QWORD PTR [rax+0x10]        ; block = page->free
  21.97%  2752a1: test   rdx, rdx
   0.00%  2752a6: mov    rcx, QWORD PTR [rdx]
  44.42%  2752a9: add    WORD PTR [rax+0x20], 0x1         ; page->used++ (stall on [rdx] load!)
```

```nasm
; django_template :: list_dealloc (app = 1.24%, 10-app mean = 0.65%, #5 non-irred)
  50.90%  1e8890: endbr64                                 ; 50.9% on indirect tp_dealloc call stall!
   8.40%  1e88a8: and    eax, 0x2                         ; GC untrack bit clear
   6.95%  1e88d4: test   rdi, rdi                         ; element decref loop
   8.52%  1e88f5: test   BYTE PTR [rbx+0x7], 0x1          ; inline-buffer check
  16.86%  1e8927: je     1e8931                           ; compare ob_item == &inline_buf
```

```nasm
; argparse_many_optionals :: _Py_Dealloc (app = 0.64%, 10-app mean = 0.43%, #18 non-irred)
  74.90%  251764: cmp    QWORD PTR [_PyRuntime+0x2a68], 0 ; 100% of _Py_Dealloc burns checking tracemalloc hook!
  25.10%  25176c: jne    251790
   0.00%  25177f: jmp    QWORD PTR [rsi+0x30]             ; indirect jump to tp_dealloc (causing 50.9% endbr64 stall!)
```

**Wasted work:** Look at `_Py_Dealloc` (`0.43%`) + `list_dealloc` (`50.9%` on `endbr64`) + `tuple_dealloc` (`16.2%` on `endbr64`): **every cold `dec [reg]; je _Py_Dealloc` pays a double-indirection (call `_Py_Dealloc` → check global tracemalloc → indirect `jmp [tp+0x30]` → `endbr64` stall!)**. Specializing JIT-M cold dealloc stubs when the operand's exact type is known (e.g., `PyTuple_Type`, `PyList_Type`, `PyUnicode_Type`) to call `tuple_dealloc`/`list_dealloc`/`unicode_dealloc` directly — or inlining exact-type freelist push for 0-ref small tuples/lists — removes BOTH `_Py_Dealloc` AND the indirect branch stall!

---

### Path #4: Track 7B 2-Way Attr PIC Cuts `_PyObject_GenericGetAttrValue` (−26%) & `_PyType_LookupValueAndVersion` (−34%), Yet `Attr` Holds at `5.47%`

Track 7B's 2-way inline L1/Attr PIC delivered clear C-helper reductions:
- `_PyObject_GenericGetAttrValue`: **`0.62% → 0.46%` (−26%, `1.79% → 1.13%` on `docutils`!)**
- `_PyType_LookupValueAndVersion`: **`0.56% → 0.37%` (−34%!)**
- `generic_getattr_value`: **`0.43% → 0.33%` (−23%)**
- `generic_getattr_value_slow`: **`0.39% → 0.34%` (−13%)** via Track 7C's inline `tp_descr_set != NULL` check!

**Yet the overall `Attr` bucket stayed flat (`5.46% → 5.47%`, 9-app `5.66% → 5.51%`)** because:
1. **`_Py_type_getattro_impl` (`0.51%`, #10, `2.01%` `pprint_pformat`, `1.43%` `sympy`)** was NOT covered by instance PIC — it still executes a 3-way Bloom filter + global L1 hash (`19.79%` stall on `cmp edi, [rax]` at `+2d0877`).
2. **`_PyAttr_FrameClaimable` (`0.34% → 0.45%`, #15, `0.91%` `sympy`, `0.87%` `docutils`)** ROSE `+0.11 pp`!
3. **Unpromoted Tier-1 methods (`sqlalchemy`, `sqlglot`)** have NO 2-way PIC (`_PyValue_GetAttr` rose `0.32% → 0.36%`, `_PyValue_GetMethod` rose `0.19% → 0.27%`).
4. **Megamorphic sites (`docutils::RSTState.runtime_init`)** still miss 2-way PIC and hash into global TLS `_PyTypeCache`:
```nasm
; docutils :: RSTState.runtime_init (fn = 0.942% total, win = 10.34% of fn)
   0.00%  +0819: imul     rdi, r11                     ; global _PyTypeCache hash
   1.04%  +082b: lea      rsi, [rsi+rdi*1]
   0.00%  +0834: mov      ecx, DWORD PTR [rsi]
   8.26%  +0836: cmp      rcx, rdx                     ; L1 cache stall on megamorphic table
```

---

### Path #5: Track 7C Wins Verified on `networkx_k_core` (−10.7% Wall, −5.7% Insns) & Remaining `Cont/Op` Hotspots (`26.22%`, Avoidable `17.14%`)

Every single Track 7C optimization on `networkx_k_core` is directly visible in the assembly:
- **`PyValue_FromObjectBorrow` (`3.91% → 0.00%`, −100%!)**: Completely eliminated via `_PyValue_PointerBorrow` for `DICT_KEYS_UNICODE`!
- **`_PyGC_VisitDecref` (`3.62% → 0.00%` on `networkx`, `0.56% → 0.20%` 10-app, −64%!)**: Completely eliminated via devirtualized `deduce_unreachable_vec` (which now absorbs `9.88%` on `networkx` / `2.33%` on `docutils` / `0.69%` 10-app — note that `deduce_unreachable_vec` is in `Other` in the frozen bucketizer, accounting for `Mem/GC` −0.96 pp and `Other` +0.48 pp!).
- **`list_remove` (`7.00% → 5.26%`, −25%)**: The `76.7%` `INCREF`/`DECREF` RFO stall is **100% GONE**! Look at `hot_annotates.txt` lines 3345 & 3386:
```nasm
; networkx_k_core :: list_remove (5.26%, down from 7.00%!)
   0.00%  1ed26e: cmp    r12, r14                      ; pointer-identity fast check FIRST (zero INCREF!)
   0.00%  1ed271: je     1ed350                        ; found!
   ...
   0.15%  1ed30c: cmp    rax, QWORD PTR [rdi+0x10]     ; exact-str length pre-check (3.95%)
   3.95%  1ed310: jne    1ed3e4
   1.32%  1ed31a: mov    rcx, QWORD PTR [rbp-0x50]     ; cached-hash pre-check (zero INCREF!)
```
- **Remaining `networkx_k_core` giant (`40.6%` single-instruction stall in `_PyDict_TryGetFastBorrow` = `18.04%` of app!):**
```nasm
; networkx_k_core :: _PyDict_TryGetFastBorrow (app = 18.04% — 2,355 samples!)
   0.17%  219da3: mov    rdi, QWORD PTR [rcx+rdi*1]    ; load dk_entries[ix].me_key (L3/DRAM miss!)
  40.58%  219da7: cmp    rdi, r10                      ; <--- 40.6% STALLS ON RANDOM-ACCESS DICT ENTRY LOAD!
```
- **And across the 10 canonical apps (`Avoidable Cont/Op = 17.14%`):**
  - `dict_hash_lookup` (`5.53%`, UP `+0.36 pp`): `dict_get_value_status` (`0.55%`, #8), `_Py_dict_lookup` (`0.49%`, #13, down from `0.62%`), `insertdict` (`0.39%`, #25). In `dict_get_value_status` (`1.19%` `sympy`), **`18.49%`** stalls on `test [rbx+0xa], r12b` (`dk_kind`) and **`11.46%`** on `cmp rax, rsi` (key load).
  - `list_tuple_deque` (`3.08%`): `deque_append` (`3.98%` of `mako`, `0.42%` 10-app, #19) + `dequeiter_next_value` (`3.71%` of `mako`, `0.37%` 10-app, #27) = **`7.69%` of `mako`**! In `deque_append`, `23.33%` + `11.76%` is updating `len`/`state` fields around a simple 10-insn ring-buffer write.
  - `str_vm_ops` (`2.92%`, **DOWN `−0.42 pp`**!): Track 7D's inline Trace-JIT string ops completely annihilated **`_PyRop_EqualStrings` (`0.34% → 0.00%`, `3.44% → 0.00%` on `tomli`!)** and **`_PyRop_UnicodeAsciiChar` (`0.26% → 0.00%`, `2.59% → 0.00%` on `tomli`!)**! Look at `tomli_loads::parse_basic_str` (`7.50%` total) now running inline ASCII equality directly in JIT code:
```nasm
; tomli_loads :: parse_basic_str (fn = 7.503% total, win = 28.83% of fn — inline EqualStrings!)
   2.44%  +0629: je     +0724                         ; pointer identity hit
  14.88%  +0633: cmp    rcx, QWORD PTR [r11+0x10]     ; length compare
   3.04%  +0640: je     +0724
   6.66%  +065f: jne    +070a                         ; compact-ASCII flag check
   0.29%  +066a: movzx  edx, BYTE PTR [r11+0x20]      ; inline byte compare!
```
  - Meanwhile, on `tomli_loads`, **`_PySet_Contains` (`2.03%`)** and **`_PyRop_Bind_builtins_isinstance` (`1.60%`, UP from `0.28%`!)** emerged as the new #2 and #3 C hotspots!

---

### Path #6: Track 7A Compile-Time Diet Cut `mj_compute_tpl_liveness` (−79%) & `mj_dom_build` (−49%), Yet Double-Compilation Inflates `sqlglot`/`sqlalchemy`/`argparse`

Track 7A's compiler-pass diets worked dramatically:
- `mj_compute_tpl_liveness` (`0.63%`) → renamed `_PyMethodJit_ComputeTplLiveness` (`0.13%`): **`−79%`!**
- `mj_dom_build` (`0.67% → 0.34%`): **`−49%`!**
- `_PyCfg_LowerCode` (`0.42% → 0.25%`): **`−40%`!**
- `_PyRegCfg_Compact` (`0.39% → 0.23%`): **`−41%`!**
- `Compile` 10-app mean plunged **`9.86% → 7.97%` (−1.89 pp!)**, driven by `argparse` (`31.4% → 15.5%`), `django` (`12.2% → 10.2%`), `mako` (`7.3% → 6.0%`), `sqlalchemy` (`11.7% → 10.9%`), `dulwich` (`8.2% → 7.7%`).

**However, TWO structural flaws remain in Track 7A:**
1. **Heavy Double-Compilation (`586 / 873 = 67%` of Tier-1 methods immediately promote to Tier-2!):** On `sqlglot_optimize`, `53` of `93` Tier-1 methods double-compile to Tier-2 (`compiles 171 → 256`, `Compile` **ROSE `14.2% → 15.8%`**!), and on `argparse`, `compiles` surged **`46 → 159` (`3.5×`!)**, pushing wall time `+5.4%`. `_PyTraceAlloc_Allocate` (`0.33% → 0.44%`, #16) and `_PyIR_Assemble` (`0.50%`, #12) + `compact_op` (`0.40%`, #23) + `_PyMethodJit_EmitMethod` (`0.39%`, #24) absorb the extra Tier-1 emits.
2. **Stuck-at-Tier-1 Warm Methods (`tier2_promote = 2048` too high for call-heavy OOP apps):** `sqlalchemy_declarative` leaves `~80` warm methods (`180` T1 vs `100` T2) permanently in Tier-1 (`no inlining, no inline_hot_dispatch, no carries`), causing `ir_tail_*` to jump `7.59% → 9.64%` (`+2.05 pp`) and wall time to regress `+8.7%`!

---

### Path #7: `hexiom` Linked-Exit Thrash (`TRACE=off −3.72%`, Yet `TRACE=on +2.77%`, `on/off = 1.122×`)

Track 7B Carry v2 + loop pinning accelerated `hexiom` `TRACE=off` by **`−3.72%`** (`3.94 → 3.80 ms`, IPC `1.773 → 1.894`, branch-misses `2.43% → 2.08%`). Track 7D cut `hexiom`'s side traces (`22 → 13`) and trace compile time (`5.45 → 3.50 ms`, −36%), **yet `hexiom` `TRACE=on` worsened to `4.26 ms` (`on/off = 1.122×`)** because `constraint_pass:142` (`1.04M` iters / `922K` exits = **`88.8%` exit/iter**) and `constraint_pass:79` (`373K` iters / `280K` exits = **`75.1%` exit/iter**) stay active forever: their `1.26M` exits are **linked side exits** (`exits_linked = 1,260,129` vs `exits_to_copy = 101,113`), which bypass `window_exits` mean-trip accounting! Including `exits_total` (not just unlinked `window_exits`) in the mean-trip gate immediately retires both trees and unlocks `hexiom`'s `3.80 ms` (`0.60×` vs CPython!) speed under `TRACE=on`.
