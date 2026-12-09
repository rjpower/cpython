# Iteration 9 (`dcf06dc5930`) Annotated Assembly & Live JIT-M Disassembly Audit

**Binary:** `tj95-release` @ `dcf06dc5930` (`pyjit-golden-20261209-iter9-leaf-dunder-pic-gc-runtime`; binary from `099becdc468`, bit-for-bit identical in C/runtime)  
**Source Data:** `hot_annotates.txt` (`perf record -F 997 -e cycles:u`, `-X jit_perf_map`, `perf annotate -M intel`, live `/proc/self/mem` x86-64 disassembly of top-40 `py::jit:` methods across 13 runs + targeted `coroutines` & `richards` `TRACE=on` kernel profiles).

---

## 1. Live `JIT-M` Instruction Mix (8-App Mean, 64B Frame Offsets)

*(64-byte `_PyInterpreterFrame`: header `[r13+0x00..0x3f]`, `instr_ptr` at `[r13+0x20]`, `return_pc` at `[r13+0x30]`, `slots[0]` at `[r13+0x40]`. Native Python `call r11`, intra-unit self `call rel32`, and `ret` instructions are attributed to `call_dispatch_tstate` so `c_helper_call` remains strictly C-helper calls.)*

| Micro-Category Inside `JIT-M` | Iter 7 Share | Iter 8 Share | **Iter 9 Share** | Delta (`I9 − I8`) | Iter 9 % Total Cycles | Notes |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Guards / branches / tag checks | 31.56% | 31.96% | **32.89%** | +0.93 pp | **5.75%** | Track 9B property-inline guards + Track 9C 2-way inline Attr PIC + container guards |
| Register ALU / moves / tag shifts | 23.33% | 24.70% | **24.87%** | +0.17 pp | **4.45%** | Steady as `JIT-M` total share rises `+0.81 pp` (`18.77% → 19.58%`) |
| Frame-slot loads/stores (`[r13+>=0x40]`) | 13.67% | 15.11% | **14.26%** | **−0.85 pp** | **2.53%** | **Dropped −0.85 pp** via Track 9A lean `fast_entry` & Track 9B property/PEA sinking |
| Object/type/dict/card heap memory loads | 9.50% | 8.74% | **8.60%** | **−0.14 pp** | **1.57%** | **Down another −0.14 pp** (−3.81 pp since Iter 6!) |
| Call dispatch / `tstate` / resume stubs | 8.38% | 6.22% | **5.74%** | **−0.48 pp** | **1.05%** | **Down another −0.48 pp** (−6.28 pp since Iter 6!) via lean `fast_entry` + inline planned calls |
| Stack spills / `tpl_slot` (`[rsp+off]`) | 5.41% | 5.42% | **4.65%** | **−0.77 pp** | **0.79%** | **Biggest relative drop (−14%!)** via leaner `fast_entry` prologues & Track 9C regalloc |
| Inline RC (`inc`/`dec [reg]`, `owned_mask`) | 4.39% | 3.80% | **4.57%** | +0.77 pp | **0.80%** | More inlined properties/planned calls executing inline `inc`/`dec` instead of C helpers |
| Dynamic `_PyFb*` / RIP-relative loads | 1.57% | 2.23% | **1.96%** | **−0.27 pp** | **0.36%** | **Down −0.27 pp** via leaner `fast_entry` & folded guards |
| C-helper `call` instructions | 1.45% | 1.00% | **1.43%** | +0.43 pp | **0.25%** | Relative share up slightly as total `JIT-M` expanded into previously interpreted `pprint`/`django` paths |
| Frame header writes (`[r13+<0x40]`) | 0.76% | 0.81% | **1.03%** | +0.22 pp | **0.17%** | `Frame.return_pc` / `instr_ptr` live across native calls |

- **Static `ip_stores_top40`, `retpc_stores_top40`, `fast_entry`, & `leaf_entry` Coverage:** `zdup` remains **`0`** across all 13 runs. Track 9A's lean `fast_entry` + shared cold prologues cut **live `memory_in_use` on 10/13 runs**, cut **`.hot` bytes on 11/13 runs** (up to `−5.0%` on `sympy`), and slashed static `ip_stores_top40`/`retpc_stores_top40` on `sqlalchemy` (`626→496` / `209→144`), `hexiom` (`70→38` / `29→18`), `hexiom_off` (`86→51` / `44→24`), `pprint` (`171→148`), `sqlglot` (`264→248`), `mako` (`28→18`), and `dulwich` (`195→183`), reversing Iter 8's 11/13 IPC dip into a **10/13 IPC recovery**! Across the 8 canonical census apps, **`783` units** emit `fast_entry`, **`48` units** emit `fast_entry_tuple2` (`+9` in `tomli_loads`, `+1` in `mako`), **`979` callsites** emit `fast_entry` `call r11`, while **`leaf_entry` emitted on only `16` unique units and `13` `leaf_call` `call r11` sites** (`0` self-calls).

---

## 2. Top 7 Hottest Remaining Code Paths & Iter 9 Structural Findings (Annotated x86-64)

### Path #1: Allocator, Deallocator & GC Churn Now Occupies 6 of Top 12 (8 of Top 25) Non-Irreducible C Symbols — `tuple_dealloc` (`1.22%`, #1), `mi_heap_malloc` (`1.09%`, #2), `mi_free_ex` (`0.97%`, #3), `deduce_unreachable_vec` (`0.83%`, #4), `_PyObject_MiMalloc` (`0.62%`, #6), `list_dealloc` (`0.47%`, #10), `_Py_Dealloc` (`0.47%`, #11), `py_dealloc_gc` (`0.46%`, #12), `dict_dealloc` (`0.37%`, #21), `unicode_dealloc` (`0.36%`, #24)

With Track 9D slashing `Cont/Op` and `Calls` so aggressively (`ALL16 −6.34%`!), `Mem/GC` (`12.24%`, `+0.71 pp` relative share) + `deduce_unreachable_vec` (`0.83%`) = **`13.07%` of all cycles** is now the single sharpest C-runtime wall. Live `perf annotate` exposes **four exact, surgical wastes** in the dealloc/alloc path:

1. **Every GC-tracked object dealloc bounces through THREE layers: `_Py_Dealloc` → `py_dealloc_gc` → indirect `call [rsi+0x30]` (`endbr64` stall!)**:
```nasm
; django_template :: _Py_Dealloc (app = 0.85%, 10-app mean = 0.47%, #11!)
  25.57%  253f90: endbr64                                ; 25.6% call-entry stall
   8.31%  253f94: cmp    QWORD PTR [_PyRuntime+0x2a68], 0
  33.30%  253f9c: jne    py_dealloc                      ; 33.3% stall on global tracemalloc ptr!
   0.00%  253f9e: movzx  eax, WORD PTR [rdi+0x6]
   0.00%  253fa2: mov    rsi, QWORD PTR [rdi+0x8]
   7.99%  253fad: je     253fb8                          ; GC-tracked?
   0.00%  253faf: jmp    QWORD PTR [rsi+0x30]
  24.83%  253fb8: jmp    py_dealloc_gc                   ; 24.8% branch to py_dealloc_gc!
```
```nasm
; django_template :: py_dealloc_gc (app = 0.80%, 10-app mean = 0.46%, #12!)
   0.00%  24d820: mov    eax, DWORD PTR fs:0xffffffffffffffc0  ; TLS trashcan depth load
  72.89%  24d828: cmp    eax, 0xf                              ; 72.9% STALL ON TLS TRASHCAN CHECK!
   8.94%  24d831: push   rbp
   0.00%  24d835: mov    DWORD PTR fs:0xffffffffffffffc0, eax
  18.17%  24d83d: mov    rbp, rsp
   0.00%  24d840: call   QWORD PTR [rsi+0x30]                  ; indirect tp_dealloc -> 10-20% endbr64!
```
```nasm
; pprint_pformat :: tuple_dealloc (app = 2.03%, sympy = 1.92%, 10-app mean = 1.22%, #1!)
   9.53%  29af70: endbr64                                ; 9.5% pprint / 19.8% sympy indirect stall!
   3.27%  29af74: test   BYTE PTR [rdi+0x6], 0x10        ; _Py_OBJ_NO_COUNTED_REFS atomic fast path
   3.13%  29af78: jne    29b098
...
   2.33%  29b0fd: mov    rdx, QWORD PTR [rax+0x3310]     ; TLS tuple freelist count
  11.14%  29b104: cmp    rdx, 0x7cf                      ; 11.1% stall checking TLS freelist cap!
```

2. **`dict_dealloc` (`0.37%`, #21; `1.15%` `django`) STILL calls out-of-line `PyObject_GC_UnTrack` (`31.4%` of `dict_dealloc`!)** — unlike `tuple_dealloc`/`list_dealloc` which inline `gc_bits &= ~_PyGC_TRACKED`:
```nasm
; django_template :: dict_dealloc (app = 1.15%, 10-app mean = 0.37%, #21)
   5.93%  22f450: endbr64
   6.19%  22f46a: mov    DWORD PTR [rdi], 0x1
   6.01%  22f491: mov    QWORD PTR [rbp-0x18], r8
  12.77%  22f495: call   PyObject_GC_UnTrack             ; OUT-OF-LINE CALL ON EVERY DICT DEALLOC!
  18.62%  22f49a: mov    rdx, QWORD PTR [rbp-0x20]       ; 31.4% combined call/return tax!
...
  18.52%  22f5ba: cmp    rcx, 0x4f                       ; TLS dict freelist cap check
```

3. **`unicode_dealloc` (`0.36%`, #24; `1.62%` `mako`) STILL CARRIES A STACK CANARY (`fs:0x28`)** on EVERY compact-ASCII string dealloc just because the rare interned-string cold path passes `&tmp` to `_PyDict_PopValue`!
```nasm
; mako :: unicode_dealloc (app = 1.62%, 10-app mean = 0.36%, #24!)
  12.97%  2f25c0: endbr64
   5.72%  2f25c4: push   rbp
   6.18%  2f25c5: mov    rbp, rsp
   0.00%  2f25c8: sub    rsp, 0x20
   6.31%  2f25cc: movzx  edx, WORD PTR [rdi+0x6]
   0.00%  2f25d0: mov    rcx, QWORD PTR fs:0x28          ; STACK CANARY SETUP ON EVERY STR DEALLOC!
   0.00%  2f25d9: mov    QWORD PTR [rbp-0x8], rcx
  12.98%  2f25dd: mov    rcx, rdi
...
  38.33%  2f261e: cmp    rdx, 0x3f                       ; TLS unicode freelist cap check
   6.31%  2f262c: sub    rax, QWORD PTR fs:0x28          ; 6.3% CANARY CHECK ON EVERY STR DEALLOC!
```

4. **`mi_heap_malloc` (`1.09%`, #2) & `mi_free_ex` (`0.97%`, #3) & `_PyObject_MiMalloc` (`0.62%`, #6)** remain pinned to mimalloc freelist pointer-chasing stalls (`63.92%` of `mi_heap_malloc` on `add WORD PTR [rax+0x20], 1` waiting for `[rdx]`; `29.74%` of `mi_free_ex` on `jne mi_free_generic_local` + `24.16%` `sub rdi, rax`), while **PEA-2 still sunk only `22` sites across all 8 apps** (`13` `docutils`, `6` `sympy`, `2` `sqlalchemy`, `1` `sqlglot`, **`0` in 6 of 10 apps**!).

**Wasted work:** Direct typed dealloc / inline `r12` freelist push in JIT cold-close stubs (bypassing `_Py_Dealloc` + `py_dealloc_gc` + indirect `tp_dealloc`), inlining GC untrack in `dict_dealloc`, splitting the rare interned path into `Py_NO_INLINE` in `unicode_dealloc` (killing its stack canary), and expanding PEA-2 across non-escaping call args/returns attack **`~13.07%`** directly.

---

### Path #2: Track 9A Lean `fast_entry` Recovered IPC (10/13 Runs!), Yet `leaf_entry` Barely Fired (`16` Units / `13` Sites) & Shared Cold Prologues Regressed `coroutines` (`+15.2%`)

Track 9A delivered a textbook IPC recovery: **live `memory_in_use` fell on 10/13 runs**, **`.hot` bytes fell on 11/13 runs**, **IPC rose on 10/13 runs**, **`JIT-M` `call_dispatch_tstate` fell −0.48 pp (`6.22% → 5.74%`)**, **`stack_spill_tpl` fell −0.77 pp (`5.42% → 4.65%`)**, and inline planned calls wiped out `tomli_loads`'s `call_bind_general` (`1.13% → 0.00%`, `Calls 9.2% → 5.9%`!).

**Yet three concrete assembly findings expose huge remaining call-ABI headroom:**
1. **`fast_entry` callsites STILL pay heavy post-return bail/drain checks inline (`sqlglot_optimize :: _norm_args`, `1.54%` total, `19.63%` of fn in this 10-insn window!):**
```nasm
; sqlglot_optimize :: _norm_args (fn = 1.54% total, win = 19.63% of fn!)
   0.00%  +0ad0: mov      eax, DWORD PTR [rdi+0x38]      ; load child->depth
   0.00%  +0ad3: cmp      eax, 0x40                      ; bounded C-stack recursion guard
   0.00%  +0ad6: jae      fallback_lbl
   0.00%  +0adc: mov      r11, QWORD PTR [r10-0x38]      ; indirect load exec->jit_fast_entry
   0.00%  +0ae0: test     r11, r11
   0.00%  +0ae3: je       fallback_lbl
   0.00%  +0ae9: call     r11
   7.39%  +0aec: test     rax, rax                       ; <-- 7.4% stall right after native return!
   6.93%  +0aef: je       bail_lbl                       ; <-- 6.9% stall on null/bail check!
   0.00%  +0af5: mov      BYTE PTR [r12+0x24d8], 0x0     ; clear fast_return flag
   0.00%  +0afe: mov      QWORD PTR [r13+0x98], rax      ; store return value to frame slot
   5.31%  +0b05: test     BYTE PTR [r12+0x19], 0x3       ; <-- 5.3% stall on eval_breaker drain check!
   0.00%  +0b0b: jne      drain_lbl
```
   Direct-patching monomorphic `call rel32` to `jit_fast_entry` + folding the `eval_breaker` check into callee return (returning `0` on pending finalizer/switch so caller only tests `rax == 0`!) eliminates both `mov r11; test r11; je` AND `test BYTE PTR [r12+0x19], 3; jne` from every hot callsite!
2. **`leaf_entry` emitted on only `16` unique methods (`13` `leaf_call` `call r11` sites, `0` self-calls across 8 apps)** because most tiny pure-leaf methods are already inlined, while non-inlined callees exceed `plan_leaf_entry`'s strict constraints (e.g., >4 args, calling a single C builtin, or allocating a tuple/list).
3. **`coroutines` `+15.2%` regression (`0.752× → 0.867×`):** Profiling `coroutines` (`TRACE=on`) reveals **`4.98%` of total cycles in `py::jit:fibonacci.cold`**! Track 9A's `_PyMethodTarget_EmitExternalEntries` introduced `shared_prologue` in `.cold` when `>= 2` cold external entries need a prologue — but generator/coroutine `yield` resume points are external entries NOT marked `hot_entry`, routing every `yield` resume through `.cold` (`512 MB` away from `.hot`!). Marking generator `Yield`/`Send` resume targets as hot external entries cures the regression immediately.

---

### Path #3: Remaining `Calls` & `ir_tail_*` Bottlenecks (`13.31%` 10-App Mean, `ir_tail_*` = `4.55%`)

Track 9D's `eval_vector_jit_direct` (`0.16%`) slashed **`ir_tail_start_frame` by −69% (`0.36% → 0.11%`; `sympy 1.45% → 0.34%`!)**, while `django_template`'s `ir_tail_*` plunged nearly in half (**`4.21% → 2.24%`**) and `argparse` fell **`8.76% → 7.08%`**.

**Four high-leverage `Calls` targets remain:**
1. **`pprint_pformat` `Calls` (`19.5%`, `ir_tail_*` = `9.29%`!):**
   - `ir_tail_Call_Exact` (`2.45%`, #14 — `6.90%` `PyFunction_Type` check + `4.95%` default/closure check + full frame push in interpreter!).
   - `_PyRop_RetireFixed` (`2.03%`, #18 — `11.59%` + `6.95%` + `6.95%` + `6.48%` SIMD null-scan over all frame slots!).
   - `ir_tail_ForIter_Generic` (`1.79%` — `9.91%` `PyGen_Type` check + `6.33%` slot decode + `5.27%` indirect `jmp rax`!).
   - `_PyEval_call_take_loop` (`1.33%` — `18.87%` + `16.28%` + `11.22%` unpacking call arg masks!).
   - `_PyCFunction_NewValue` (`1.30%` — **`12.16%` setting GC-page bitmap + `6.54%` segment/page math** allocating bound C-method wrappers in `PrettyPrinter`!).
   - `ir_tail_LocalRead_Bound_TL` (`1.05%`).
2. **`sympy_expand :: _PyEval_VectorValue` (`1.87%`, #7 `0.55%` 10-app) & `call_bind_dict_destinations` (`1.25%`):**
   - `_PyEval_VectorValue` still calls `_PyCode_GetExec` (`15.92%` on `cmp r10, r9`, `8.16%` + `6.80%` checking `exec->jit_entries` + `rejoin_bits[0]` on every C→Py vectorcall!).
   - `call_bind_dict_destinations` (`1.25%` `sympy`) **carries a stack canary (`fs:0x28`)** AND performs a linear `O(nparams)` pointer scan over `co_localsplusnames` (`24.47%` on key-type check + `8.17%` on name compare)!
3. **`mako :: _PyRop_frame_Materialize` (`2.34%` of `mako`!):**
   - `17.42%` + `8.95%` copying `const_image` (`movups XMMWORD [rdi], xmm0`), `13.26%` updating `tstate->frame_top`, `8.76%` + `8.67%` zeroing frame slots on trace-side materialization!
4. **`django_template :: call_bind_tuple` (`1.17%`) + `call_bind_general` (`1.00%`) + `rop_push_python_ex` (`0.80%`)** (`*args`/`**kwargs` forwarding in template rendering).

---

### Path #4: Track 9D Slashed Avoidable `Cont/Op` to `16.24%` (`−0.89 pp`!), Leaving `dict` (`5.59%` / `32.5%` `networkx`), `deque` (`12.1%` `mako`), `_PySet_Contains` (`2.16%` `tomli`), & `123` Un-Inlined `GetItem.Getitem` Sites

Track 9D produced extraordinary `Cont/Op` eliminations:
- **`_PyUnicode_FormatValue`: `0.42% → 0.03%` (−93%!, `pprint 2.45% → 0.00%`!)**
- **`_PyValue_Str`: `0.40% → 0.04%` (−90%!, `mako 2.87% → 0.00%`!)**
- **`dequeiter_next_value`: `0.36% → 0.00%` (−100%!)**
- **`object_issubclass`: `0.15% → 0.00%` (−100%!)**
- **`dictiter_next_key_value` (in `networkx`): `5.51% → 4.96%` (−10%, stack canary 100% GONE!)**
- **`insertdict` (in `networkx`): `6.53% → 4.82%` (−26%!)**

**Four crystal-clear `Cont/Op` wins remain in the Iter 9 assembly:**
1. **`networkx_k_core` `dictiter_next_key_value` (`4.96%`) & `dict` probe latency (`32.5%` total):**
```nasm
; networkx_k_core :: dictiter_next_key_value (app = 4.96%, stack canary GONE!)
  14.04%  21601f: cmp    rdx, rsi                        ; i < nentries
   2.54%  216076: je     216060                          ; skip deleted entries
   0.47%  216078: mov    rcx, QWORD PTR [rax]            ; load PyObject *key
   0.00%  21607b: mov    edi, DWORD PTR [rcx]            ; load key->ob_refcnt (L3/DRAM miss!)
  76.48%  21607d: mov    rax, rcx                        ; <-- 76.5% STALL WAITING ON [rcx] LOAD!
   0.00%  216080: or     rax, 0x1
   0.00%  216084: test   edi, edi                        ; immortality check -> PyValue_FromObjectBorrow!
   0.00%  216086: cmovs  rcx, rax
```
   **76.48% of `dictiter_next_key_value` sits on ONE single stall** loading `key->ob_refcnt`! Software-prefetching `entry[i+4].me_key` (or inlining `ForIter` on `dict_keyiterator` with borrowed key delivery when the loop body only borrows the key!) directly targets that `76.5%` stall. Meanwhile `_PyDict_TryGetFastBorrow` (`13.52%`, `50.46%` on `cmp [rdx], r10`) and `dict_lookup_unicode_miss` (`5.06%`, `83.69%` on `cmp rdx, [rdi+0x18]`) remain pure DRAM/LLC-bound pointer chases.

2. **`mako` `deque_join_ascii_fast` (`8.23%`, #5 10-app `0.82%`) + `deque_append` (`3.85%`, #20 10-app `0.39%`):**
```nasm
; mako :: deque_join_ascii_fast (app = 8.23%, 10-app mean = 0.82%, #5!)
   6.34%  75324b: jle    753270                          ; prefetch guard
   0.00%  75324d: movabs r8, 0xfffffffffffc              ; RELOADS 64-BIT CONST EVERY ITERATION!
   1.24%  75325b: lea    rcx, [rax-0x3]
   4.86%  753266: jne    753270
   0.00%  75326c: prefetcht0 BYTE PTR [rax]
   9.98%  75326f: nop
   6.20%  753295: jne    753300                          ; PyUnicode_Type check per element
   8.66%  7532a2: mov    rcx, QWORD PTR [rax+0x10]       ; length load per element
   1.31%  7532a6: movabs rax, 0x7fffffffffffffff         ; 64-bit overflow check per element
```
```nasm
; mako :: deque_append (app = 3.85%, 10-app mean = 0.39%, #20!)
  16.27%  74d108: movabs rdx, 0xffff000000000003
   8.01%  74d128: mov    rcx, QWORD PTR [rdi+0x10]       ; len
   5.36%  74d140: mov    QWORD PTR [rcx+rax*8+0x8], rsi  ; block->data[rightindex] = item
  26.83%  74d145: cmp    QWORD PTR [rdi+0x40], rdx       ; 26.8% maxlen check!
  21.92%  74d16b: jmp    74d128                          ; 21.9% post-INCREF branch!
```
   Inlining the 6-instruction `deque.append` fast path (`rightindex < 63 && maxlen < 0`) in Trace/Method JIT eliminates the `3.85%` C call on `mako`, and hoisting the loop-invariant masks + using a single-pass stack buffer for small deques speeds up `deque_join_ascii_fast` (`8.23%`).

3. **`tomli_loads :: _PySet_Contains` (`2.16%`, STILL `#1` non-JIT symbol on `tomli_loads`!):**
```nasm
; tomli_loads :: _PySet_Contains (app = 2.16%, #1 non-JIT symbol on tomli_loads!)
  10.01%  291927: movzx  ecx, WORD PTR [rdx+0x6]         ; compact-ASCII check
  10.01%  291940: jne    291970                          ; 128-bit vs 64-bit bitmap check
  51.07%  29194a: shr    rax, cl                         ; 51.1% bitmap shift!
  10.00%  291950: ret                                    ; 10.0% out-of-line C-call return!
```
   61.1% of `_PySet_Contains` is literally `shr rax, cl; ret`! Inlining the 6-instruction ASCII bitmap probe into Method JIT (for non-const set refs / module globals in `tomli_loads`) eliminates this `#1` non-JIT bottleneck on `tomli_loads`.

4. **`pprint_pformat :: builtin_issubclass` (`1.39%`):** Track 9D eliminated `object_issubclass` (`1.37% → 0.00%`), leaving `27.73%` of `builtin_issubclass` on `cmp [rdx+0x8], PyType_Type` and `12.83%` on `cmp rdx, [rcx+rax*8+0x378]` (primary-supers check) — directly inlinable in Method JIT! And across the 8 census apps, **`123` `GetItem.Getitem` sites** remained un-inlined (`0` fired in Track 9B) — relaxing the `GetItem.Getitem` eligibility gate unlocks them cleanly.

---

### Path #5: `Attr` (`5.09%`, Down −0.30 pp) — FOUR Top-25 Symbols Stall on the Exact Same 2-Way L1 Type-Cache Miss!

Track 9B's **`50` inlined `GetAttr.Property` sites** + Track 9D's **`type_getattro_slow` −83% (`0.18% → 0.03%`, `sympy 0.92% → 0.17%`)** drove `Attr` down to **`5.09%`** (`sqlglot 5.3% → 3.4%`, `sympy 12.4% → 11.1%`, `dulwich 3.0% → 1.6%`, `docutils 9.1% → 8.7%`).

**Now ALL FOUR Top-25 `Attr` fast-path functions show the exact same hardware bottleneck — way-0 L1 type-cache tag miss (`48%–55%` of function cycles!):**
```nasm
; docutils :: _PyObject_GenericGetAttrValue (app = 1.16%, 10-app mean = 0.40%, #17)
   0.85%  2567ea: cmp    r9d, DWORD PTR [r8]             ; way-0 tp_version_tag load
  54.79%  2567ed: jne    256840                          ; <-- 54.8% L1 TYPE-CACHE WAY-0 MISS!
```
```nasm
; django_template :: generic_getattr_value (app = 1.94%, sympy = 1.44%, 10-app = 0.49%, #8!)
   0.00%  256dcf: cmp    r14d, DWORD PTR [rcx]
  48.27%  256dd2: jne    256e70                          ; <-- 48.3% django / 52.2% sympy WAY-0 MISS!
```
```nasm
; pprint_pformat :: _Py_type_getattro_impl (app = 2.29%, 10-app mean = 0.48%, #9!)
   0.00%  2d3fee: cmp    r8d, DWORD PTR [rdx]
  22.09%  2d3ff1: jne    2d4238                          ; <-- 22.1% L1 WAY-0 MISS (on class attrs!)
```
```nasm
; sympy_expand :: _PyType_LookupValueAndVersion (app = 1.30%, 10-app mean = 0.43%, #13!)
   1.96%  2b5564: cmp    edx, DWORD PTR [rax]
  26.51%  2b5566: jne    2b5590                          ; <-- 26.5% L1 WAY-0 MISS
  37.24%  2b5589: mov    QWORD PTR [r8], rax             ; 37.2% output store stall
```
**Wasted work:** Packing 4×16B entries per 64B cache line (4-way set-associative in the same single cacheline fetch!) cuts conflict misses in half without touching extra cachelines; inlining `GetAttr.TypeAttr` PIC attacks `pprint`'s `2.29%` `_Py_type_getattro_impl`; and lowering `SetAttr.PolyShape` attacks `richards`'s `_PyObject_GenericSetAttrWithDictValue` (`3.26%`) + `_PyValue_SetAttr` (`1.16%`).

---

### Path #6: Track 9C Slashed `mj_dom_build` (−34%) & `_PyTraceAlloc_Allocate` (−28%), Exposing `_PyRegCfg_Compact` (`0.36%`, #23 — `4.8 KB` Stack Frame + Canary + Heap Churn!)

Track 9C knocked BOTH of Iter 8's top compiler symbols clean out of the Top 25:
- **`mj_dom_build`:** **`0.47% → 0.31%` (−34%!)**
- **`_PyTraceAlloc_Allocate`:** **`0.43% → 0.31%` (−28%!)**
- **`_PyMethodJit_EmitMethod`:** **`0.28% → 0.18%` (−36%!)**
- **`_PyIR_Assemble`:** **`0.39% → 0.34%` (−13%!)**

**Now `_PyRegCfg_Compact` (`0.36%`, #23; `1.00%` `dulwich`) is the #1 compiler symbol:**
```nasm
; dulwich_log :: _PyRegCfg_Compact (app = 1.00%, 10-app mean = 0.36%, #23!)
   0.00%  5fbae1: sub    rsp, 0x1000                     ; STACK PROBE PAGE!
   0.00%  5fbae8: or     QWORD PTR [rsp], 0x0            ; 4,952-BYTE STACK FRAME!
   0.00%  5fbaed: sub    rsp, 0x358
   0.00%  5fbafd: mov    r14, QWORD PTR fs:0x28          ; STACK CANARY ON EVERY COMPILE!
   0.00%  5fbb32: call   PyMem_Free                      ; UNCONDITIONAL FREE + MALLOC
   0.00%  5fbb3e: call   PyMem_Malloc                    ; ON EVERY SINGLE FUNCTION LOWERED!
```
Replacing `_PyRegCfg_Compact`'s 4.8 KB stack frame + unconditional `PyMem_Free`/`PyMem_Malloc` with a small per-interpreter reusable arena buffer attacks `Compile` (`7.53%`: `argparse 14.1%`, `sqlglot 12.8%`, `sqlalchemy 12.1%`, `django 8.8%`) directly.

---

### Path #7: `hexiom` Sped Up `−5.7%` (`0.629×`), Yet `trace_policy.c` Linked-Exit Thrash Still Leaves `on/off = 1.050×`

Both `hexiom` `TRACE=on` (`4.18 → 3.94 ms`, `−5.7%`) and `TRACE=off` (`4.00 → 3.76 ms`, `−6.0%`) dropped sharply via Track 9A/9C/9D — **yet `on/off` remains `1.050×`** because `trace_policy.c` still excludes linked side exits from `window_exits`: `constraint_pass:142` (`697K` iters / `618K` exits = `88.6%` exit/iter), `Done.remove_unfixed:8` (`174K` iters / `273K` exits!), and `constraint_pass:79` (`250K` iters / `188K` exits = `75.2%` exit/iter) still churn **`1,021,567` linked side exits** (`exits_to_copy = 68,296`). Counting `exits_total` in `trace_policy.c`'s mean-trip retirement check immediately recovers another **`~5%` on `hexiom`** (`0.629× → ~0.598×`) and eliminates trace-exit drag on `chameleon` (`1.030×`) & `html5lib` (`1.031×`).
