# Iteration 8 (`d60c27dac36`) Annotated Assembly & Live JIT-M Disassembly Audit

**Binary:** `tj95-release` @ `d60c27dac36` (`pyjit-golden-20261208-iter8-directcall-tuple2-pea-ir-runtime`)  
**Source Data:** `hot_annotates.txt` (`perf record -F 997 -e cycles:u`, `-X jit_perf_map`, `perf annotate -M intel`, live `/proc/self/mem` x86-64 disassembly of top-40 `py::jit:` methods across 13 runs + targeted `richards` `TRACE=off` profile).

---

## 1. Live `JIT-M` Instruction Mix (8-App Mean, 64B Frame Offsets)

*(64-byte `_PyInterpreterFrame`: header `[r13+0x00..0x3f]`, `instr_ptr` at `[r13+0x20]`, `return_pc` at `[r13+0x30]`, `slots[0]` at `[r13+0x40]`. Native Iter 8 Python `call r11` / `ret` instructions are attributed to `call_dispatch_tstate` so `c_helper_call` remains strictly C-helper calls.)*

| Micro-Category Inside `JIT-M` | Iter 6 Share | Iter 7 Share | **Iter 8 Share** | Delta (`I8 − I7`) | Iter 8 % Total Cycles | Notes |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Guards / branches / tag checks | 27.77% | 31.56% | **31.96%** | +0.40 pp | **5.14%** | Inline `fast_entry` depth/null/drain guards + Attr PIC + `r12` alloc guards |
| Register ALU / moves / tag shifts | 19.97% | 23.33% | **24.70%** | +1.37 pp | **4.13%** | Direct Tier-2 expansion across previously Tier-1 warm methods |
| Frame-slot loads/stores (`[r13+>=0x40]`) | 11.93% | 13.67% | **15.11%** | +1.44 pp | **2.38%** | Direct temp-slot return stores & warm-method slot traffic |
| Object/type/dict/card heap memory loads | 12.41% | 9.50% | **8.74%** | **−0.76 pp** | **1.43%** | **Down another −0.76 pp** (−3.67 pp since Iter 6!) |
| Call dispatch / `tstate` / resume stubs | 12.02% | 8.38% | **6.22%** | **−2.16 pp** | **1.03%** | **Biggest drop (−2.16 pp, −5.80 pp since Iter 6!)** via `fast_entry` (`1,066` `call r11` sites across 8 apps) |
| Stack spills / `tpl_slot` (`[rsp+off]`) | 4.16% | 5.41% | **5.42%** | +0.01 pp | **0.84%** | Flat despite `fast_mode` stack byte |
| Inline RC (`inc`/`dec [reg]`, `owned_mask`) | 7.86% | 4.39% | **3.80%** | **−0.59 pp** | **0.67%** | **Down another −0.59 pp** (−4.06 pp since Iter 6!) |
| Dynamic `_PyFb*` / RIP-relative loads | 1.79% | 1.57% | **2.23%** | +0.66 pp | **0.35%** | More methods at Tier-2 with baked `_PyFb*` guards |
| C-helper `call` instructions | 0.96% | 1.45% | **1.00%** | **−0.45 pp** | **0.16%** | **Dropped −31%** via inline `AttrFrameClaimable`, `Set.Contains`, `tuples[1]` recycle |
| Frame header writes (`[r13+<0x40]`) | 1.12% | 0.76% | **0.81%** | +0.05 pp | **0.13%** | `Frame.return_pc` kept live across `fast_entry` calls (`d60c27dac36`) |

- **Static `ip_stores_top40`, `retpc_stores_top40`, & `fast_entry` Coverage:** `zdup` remains **`0`** across all 13 runs. Across the 8 canonical census apps, **`793` hot Tier-2 units** (`88.2%` of `899` unique compiled methods) emit `fast_entry`, **`51` units** emit `fast_entry_tuple2` (plus **`9` parser functions in `tomli_loads`** and `1` in `mako`), and **`1,066` callsites** emit native `call r11` (`+69` in `tomli_loads`, `+46` in `mako`). However, live `memory_in_use` grew **`+5.4%` to `+14.3%`** on all 13/13 runs (e.g., `sqlalchemy 2998→3319 KB`, `docutils 4118→4340 KB`, `sympy 1755→1894 KB`, `django 850→949 KB`, `tomli 624→713 KB`), and `ip_stores_top40` / `retpc_stores_top40` rose on `sqlalchemy` (`520→626` / `134→209`), `sqlglot` (`208→264` / `88→109`), and `argparse` (`258→351` / `97→110`) because all warm methods now compile directly to Tier-2 with dual prologues + live `Frame.return_pc` stores.

---

## 2. Top 7 Hottest Remaining Code Paths & Iter 8 Structural Findings (Annotated x86-64)

### Path #1: `fast_entry` / Code-Size / IPC Tax — Why 13/13 Apps Cut Instructions Yet 11/13 Dipped IPC (and `richards` Regressed `+12.3%`, `chaos` `+6.3%`, `hexiom_off` `+5.3%`)

Track 8A's `fast_entry` + `fast_entry_tuple2` cut Python call dispatch inside `JIT-M` by **−2.16 pp** (`8.38% → 6.22%`), cut `tomli_loads` `tuple_dealloc` by **−41%** (`2.12% → 1.25%`), and helped every single one of the 13 `perf stat` runs drop total instructions (`argparse −6.3%`, `dulwich −5.4%`, `sqlalchemy −3.0%`, `mako −2.5%`, `tomli −2.3%`, `django −1.9%`, `pprint −1.5%`, `sqlglot −1.3%`, `docutils −0.9%`).

**Yet live disassembly exposes why `fast_entry` still pays heavy callsite/prologue overhead and bloats hot code `+5%–14%`:**

```nasm
; mako :: _compile (fn = 0.184% total, win = 51.40% of fn — dual prologue + callee saves!)
   0.00%  +0000: endbr64                             ; tail-call entry 0 (fast_mode = 0)
   0.00%  +0004: sub      rsp, 0x138
   0.00%  +000b: mov      BYTE PTR [rsp+0x110], 0x0  ; extra fast_mode=0 store on tail entry
   0.00%  +0013: mov      r12, rdi
   0.00%  +0016: mov      r13, rsi
   0.00%  +0019: jmp      +003d
   0.00%  +001e: endbr64                             ; native fast_entry (fast_mode = 1)
  51.40%  +0022: mov      eax, 0x1                   ; <-- stall entering fast_entry!
   0.00%  +0027: push     rbx                        ; STILL pushes callee-saved regs!
   0.00%  +0028: push     r13
   0.00%  +002a: push     r14
   0.00%  +002c: sub      rsp, 0x120                 ; STILL allocates full 288B C stack frame!
   0.00%  +0033: mov      BYTE PTR [rsp+0x110], al   ; fast_mode = 1
   0.00%  +003a: mov      r13, rdi
```

And at every caller site (`sqlglot_optimize :: _norm_args`, `2.419%` total):
```nasm
; sqlglot_optimize :: _norm_args (fn = 2.419% total, win = 13.15% of fn — callsite setup!)
   4.15%  +0adc: mov      QWORD PTR [r13+0x30], r11  ; STILL writes Frame.return_pc (kept live by d60c27dac36!)
   8.99%  +0ae0: mov      QWORD PTR [r12+0x48], rcx  ; STILL writes tstate->current_frame!
   0.00%  +0aef: mov      QWORD PTR [r13+0x20], r11  ; STILL writes Frame.instr_ptr!
   0.00%  +0af3: mov      rdi, rcx
   0.00%  +0af6: movabs   r10, 0x34c4b0f1ba8         ; 10-byte immediate load of exec
   0.00%  +0b00: mov      eax, DWORD PTR [rdi+0x38]  ; load child->depth
   0.00%  +0b03: cmp      eax, 0x40                  ; bounded C-stack recursion guard (< 64)
   0.00%  +0b06: jae      fallback_lbl
   0.00%  +0b0c: mov      r11, QWORD PTR [r10-0x30]  ; indirect load exec->jit_fast_entry
   0.00%  +0b10: test     r11, r11                   ; null check before `call r11`
```

And in **`richards`** (`TRACE=off`: `0.242× → 0.267×`, **+10.3%**, `TRACE=on`: `0.241× → 0.270×`, **+12.3%!**), profiling `schedule` (`18.41%`, `4,108 B`), `Task.runTask` (`14.17%`, `5,932 B`), and `Task.qpkt` (`9.98%`, `4,109 B`) reveals the exact two causes:
1. `Task.runTask` (`+16f0`) STILL enters via the continuation-table resume stub (`endbr64; sub rsp, 0xb8; mov BYTE PTR [rsp+0x80], 0; mov r12, rdi; mov r13, rsi; jmp ...`) — paying the extra `fast_mode=0` store on every resume AND larger hot units (`Task.runTask` 5.9 KB, `schedule` 4.1 KB, `Task.qpkt` 4.1 KB)!
2. Track 8D's `emit_attr_pic_ladder` moved secondary PIC ways into `.cold` (`512 MB` away!), and in `richards`'s 4-subclass polymorphic scheduler (`IdleTask`/`WorkTask`/`HandlerTask`/`DeviceTask`), `schedule` (`+0433`, `+04ca`, `+0643`) and `Task.runTask` (`+00f0`, `+0484`) spend **`25%+` of JIT-M cycles** in polymorphic shape/attr PIC ladders and jumping to `.cold` (`je 0x63ee63df9237`)!

**Wasted work:** Eliminating redundant `fast_entry` frame/callee-save overhead for small/leaf methods, direct-patching monomorphic `call rel32` to `jit_fast_entry` (killing `movabs r10 + load + test + call r11`), keeping 2-way inline PIC hot for truly polymorphic sites, and shrinking hot code size recovers both `richards`/`chaos`/`hexiom_off` AND `+3%–5%` IPC across all 16 apps.

---

### Path #2: Allocator & Deallocator Churn Now Dominates the Top 5 — `mi_heap_malloc` (`1.14%`, #1), `mi_free_ex` (`1.09%`, #2), `tuple_dealloc` (`0.95%`, #3), `_PyObject_MiMalloc` (`0.66%`, #5), `list_dealloc` (`0.51%`, #8), `_Py_Dealloc` (`0.40%`, #19) = `4.75%` (+ `deduce_unreachable_vec` `0.72%`, #4)

Track 8A's `fast_entry_tuple2` + Track 8D's inline `r12` `tuples[1]` recycle and unrolled `list_dealloc` delivered clear wins:
- **`tuple_dealloc` dropped from `#1` (`1.13%`) to `#3` (`0.95%`, −16%)**, and plunged **−41% (`2.12% → 1.25%`) on `tomli_loads`** where all 9 parser functions gained `fast_entry_tuple2`!
- **`list_dealloc` dropped −22% (`0.65% → 0.51%`)**, with its `50.9%` `endbr64` stall on `django` falling to `7.52%` on `docutils`!
- **`Mem/GC` bucket fell −0.51 pp (`12.04% → 11.53%`)** (now down **−4.01 pp** from Stage 6's `15.54%`!).

**Yet FOUR of the Top 5 non-irreducible C symbols remain allocation/deallocation/GC**, because C helpers (`dict`, `list`, `unicode`, `tuple`, `PyFunction_NewWithQualName`) still hit mimalloc out-of-line, **PEA Phase 2 still sunk only `16` sites across all 8 apps** (`13` `docutils`, `2` `sqlalchemy`, `1` `sqlglot`, **`0` in 5 of 8 apps + `0` in `tomli`/`mako`!**), and `_Py_Dealloc` still pays an indirect call stall on every dealloc:

```nasm
; sqlglot_optimize :: mi_heap_malloc (app = 1.70%, 10-app mean = 1.14%, #1 non-irred!)
   6.18%  277780: endbr64
   6.65%  27779d: mov    rdx, QWORD PTR [rax+0x10]       ; block = page->free
  32.08%  2777a1: test   rdx, rdx
   0.00%  2777a6: mov    rcx, QWORD PTR [rdx]            ; load next free ptr (L1d miss!)
  55.08%  2777a9: add    WORD PTR [rax+0x20], 0x1        ; 55.1% stall waiting on [rdx] load!
```

```nasm
; sqlglot_optimize :: mi_free_ex (app = 1.83%, 10-app mean = 1.09%, #2 non-irred!)
   5.74%  278bd6: mov    r8, QWORD PTR [rsi+0x118]       ; segment->thread_id
  26.99%  278bdd: sub    rax, rsi                        ; 27.0% stall on segment header load
   5.70%  278bf3: mov    eax, DWORD PTR [rsi+rax*1+0x124]
  23.15%  278bfa: sub    rdi, rax                        ; 23.2% stall computing page ptr
   6.17%  278c15: jne    mi_free_generic_mt
  16.36%  278c1b: jne    mi_free_generic_local           ; page->flags check
```

```nasm
; tomli_loads :: tuple_dealloc (app = 1.25%, down from 2.12%!; 10-app mean = 0.95%, #3)
  24.27%  29abf0: endbr64                                ; 24.3% indirect tp_dealloc call stall!
   5.54%  29abf8: jne    29ad18                          ; atomic-elements fast path
   5.67%  29ac94: test   cl, 0x1                         ; GC untrack check
   5.76%  29ad84: cmp    rdx, 0x7cf                      ; TLS freelist cap check
```

```nasm
; django_template :: _Py_Dealloc (app = 0.63%, 10-app mean = 0.40%, #19)
  16.65%  253c60: endbr64
  50.15%  253c64: cmp    QWORD PTR [_PyRuntime+0x2a68], 0 ; 50.2% checking global tracemalloc hook!
  16.60%  253c6c: jne    py_dealloc
  16.60%  253c72: mov    rsi, QWORD PTR [rdi+0x8]
   0.00%  253c7f: jmp    QWORD PTR [rsi+0x30]             ; indirect jump -> 24.3% endbr64 stall!
```

**Wasted work:** Direct typed dealloc calls (`tuple_dealloc`/`list_dealloc`/`unicode_dealloc`/`dict_dealloc`) + inline `r12` freelist push in JIT cold-close stubs (bypassing `_Py_Dealloc` and indirect `tp_dealloc`) + interprocedural/non-escaping-arg PEA + small-object per-thread freelist fast paths for C helpers attack **`~12.25%`** (`Mem/GC` + `deduce_unreachable_vec`).

---

### Path #3: Remaining `Calls` & `ir_tail_*` Bottlenecks (`14.22%` 10-App Mean, `ir_tail_*` = `4.98%`)

Two-tier removal slashed **`sqlalchemy_declarative`'s `ir_tail_*` by −2.94 pp (`9.64% → 6.70%`)** and `Calls` by **−2.0 pp (`19.0% → 17.0%`)**, while Track 8D cut `call_bind_simple` **−68%** (`0.50% → 0.16%`, splitting rare path into `call_bind_simple_extra` `0.33%`), `_PyRop_CallNative` **−21%** (`0.43% → 0.34%`), `ir_tail_Return_Empty` **−17%** (`0.41% → 0.34%`), and `_PyEval_VectorValue` **−10%** (`0.59% → 0.53%`).

**Yet four stubborn call/interpreter paths pushed 10-app `Calls` from `13.52% → 14.22%`:**

1. **`pprint_pformat` `ir_tail_*` (`7.58% → 8.70%`!) & `_PyRop_RetireFixed` (`2.21%`):**
```nasm
; pprint_pformat :: ir_tail_Call_Exact (app = 2.03%, 10-app mean = 0.46%, #13!)
   6.52%  3c9c85: je     3c9c98                          ; PyFunction_Type check
   6.20%  3c9ce7: setne  dil                             ; default/closure slot check
   3.24%  3c9cf0: movzx  r11d, WORD PTR [r14+0x20]       ; nslots load + frame push in interpreter!
```
```nasm
; pprint_pformat :: _PyRop_RetireFixed (app = 2.21%, 10-app mean = 0.42%, #17)
   6.44%  68a94d: movdqu xmm1, XMMWORD PTR [rdx-0x10]    ; SIMD null-scan over ALL frame slots
  11.35%  68a95a: movdqa xmm3, xmm0
   7.60%  68a963: por    xmm0, xmm3
   5.67%  68a967: movq   rax, xmm0
   5.65%  68a96c: test   rax, rax
   8.65%  68aaac: jne    68a932                          ; per-slot decref
```
   Combined with `ir_tail_ForIter_Generic` (`1.61%`) and `ir_tail_LocalRead_Bound_TL` (`1.09%`), `pprint_pformat` spends **`8.70%`** in the interpreter because unlowered `ForIter.Generic` / `Call.Exact` sites bounce out of JIT-M!

2. **`sympy_expand :: ir_tail_start_frame` (`0.96% → 1.45%`, 10-app `0.36%`, #23!):**
```nasm
; sympy_expand :: ir_tail_start_frame (app = 1.45%, 10-app mean = 0.36%, #23!)
  10.09%  401a7b: mov    ecx, eax                        ; decode handler family
   8.39%  401a8c: je     401a9a
  35.10%  401ad1: test   rsi, rsi                        ; 35.1% STALL LOADING unit->rejoin_bits!
  25.19%  401aee: bt     rsi, rax                        ; 25.2% STALL TESTING REJOIN BIT!
   8.38%  401b07: mov    rcx, r12                        ; indirect jmp rax to JIT entry
```
   `60.3%` of `ir_tail_start_frame` is chasing `exec->jit_unit->rejoin_bits` on C-to-Python vectorcall re-entry (`_PyEval_VectorValue`, `1.68%` on `sympy` where `18.89%` is `cmp r10, r9` and `15.82%` is `sub edx, 8`). Having `_PyEval_VectorValue` jump directly to `exec->jit_fast_entry` / `compiled_entry[0]` eliminates the `ir_tail_start_frame` bounce completely!

3. **`tomli_loads :: call_bind_general` (`0.75% → 1.13%`, 10-app `0.42%`, #16):**
   Calls with default/keyword arguments (e.g., `parse_value(..., flags=...)`) bypass `fast_entry` and allocate a `0x138`-byte C stack frame in `call_bind_general` (`8.45%` on frame-slots setup, `8.42%` on stack-chunk check) — alongside `PyFunction_NewWithQualName` (`0.97%` on `tomli`!).

4. **`mako :: _PyRop_frame_Materialize` (`1.81%`):**
   `29.61%` stalls copying frame constant image (`movups XMMWORD [rdi], xmm0`) and `15.28%` pushing the frame top pointer (`mov [r9+0x108], rbx`) on trace-side materialization.

---

### Path #4: Avoidable `Cont/Op` Holds at `17.14%` — `mako` `deque`/`str` (`11.12%`), `tomli` `_PySet_Contains` (`2.31%`), `pprint` `%`-format & `issubclass` (`5.49%`), and `networkx` `dict` (`31.1%`)

Track 8D delivered a dramatic **−84% cut in `dict_get_value_status` (`0.55% → 0.09%`)** (splitting collision/miss handling cleanly into `_PyDict_GetValue` `0.30%` + `dict_lookup_unicode_miss` `0.28%`, cutting the `dict_hash_lookup` subcategory **−0.24 pp `5.53% → 5.30%`**) and a **−28% cut in `_PyRop_Bind_builtins_isinstance` (`0.36% → 0.26%`, completely gone from `tomli_loads` top 14!)**.

**Four glaring avoidable `Cont/Op` targets remain in the assembly:**

1. **`mako` (`11.12%` in 3 C helpers!):**
   - `deque_append` (`4.65%`, #12): `21.25%` masking `rdi` (`and rdi, ~1`) + `22.76%` `INCREF` + `9.66%` maxlen compare around a 6-insn ring-buffer write!
   - `dequeiter_next_value` (`3.60%`, #24): `17.56%` state check + `32.38%` `mov [rdi+0x30], rdx` + `37.68%` `INCREF` stall!
   - `_PyValue_Str` (`2.87%`, #20): **Calls `PyErr_CheckSignals()` AND checks C-stack margin (`24.46%` at `jb _Py_CheckRecursiveCall`) on EVERY `str(x)` call**, even for exact `str` or inline `int`!
```nasm
; mako :: _PyValue_Str (app = 2.87%, 10-app mean = 0.40%, #20!)
  12.82%  25225e: sub    rsp, 0x10
   0.00%  252262: call   PyErr_CheckSignals              ; UNCONDITIONAL signal check on every str(x)!
  24.46%  25234e: jb     _Py_CheckRecursiveCall          ; 24.5% stall on C-stack margin check!
   0.00%  25236e: call   rax                             ; indirect tp_str call
  12.20%  252374: mov    r8, rax
```

2. **`tomli_loads :: _PySet_Contains` (`2.31%`, #1 non-JIT symbol on `tomli_loads`!):**
```nasm
; tomli_loads :: _PySet_Contains (app = 2.31%)
  11.30%  29157f: je     set_contains_borrowed_slow      ; ASCII bitmap flag check
   7.24%  2915a0: cmp    QWORD PTR [rdx+0x10], 0x1       ; len == 1
  11.30%  2915b0: jne    ret0                            ; compact ASCII check
  13.39%  2915b2: movzx  edx, BYTE PTR [rdx+0x20]        ; load 1st byte
  33.00%  2915ca: shr    rax, cl                         ; 33.0% bitmap shift!
  14.52%  2915d0: ret                                    ; 14.5% return overhead (out-of-line C call!)
```
   It IS hitting the ASCII bitmap fast path — **paying C-call entry/exit + re-checking `PyUnicode_Type`/`len==1`/ASCII on every single character** because Method JIT sites calling `ch in BARE_KEY_CHARS` (or non-const set refs) still call `_PySet_Contains` out-of-line instead of inlining the 6-instruction bitmap test!

3. **`networkx_k_core` `dict` memory-latency wall (`31.1%` total):**
   - Track 8D's probe-0 split moved `_PyDict_TryGetFastBorrow` from `18.04% → 13.66%` (`51.06%` on `cmp [rdx], r10` + `42.14%` on `movsxd r8, [r9+rax*4+0x20]` = pure DRAM/L3 random-access latency!) with collisions split to `dict_lookup_unicode_miss` (`5.37%`, **`84.88%` on `cmp rdx, [rdi+0x18]`** even with `prefetcht2`!).
   - **`dictiter_next_key_value` (`5.51%`)** still allocates a **`0x68`-byte stack frame with a `__stack_chk_fail` stack canary** (`fs:0x28`) on every iteration! Removing that stack canary + inlining dict iteration in Trace/Method JIT is pure free speed.

4. **`pprint_pformat`:** `_PyUnicode_FormatValue` (`2.45%`, #18, **`sub rsp, 0x208` + stack canary + `_PyUnicodeWriter_Init`** for simple `"%s: %s"`!) + `builtin_issubclass`/`object_issubclass` (`3.04%` combined — zero primary-supers fast path!).

---

### Path #5: `Attr` (`5.38%`) — Track 8D Slashed `_PyAttr_FrameClaimable` (−62%) & `_Py_type_getattro_impl` (−29%), Leaving L1 Tag Misses & Descriptor Dispatch

Track 8D delivered crisp wins on its exact targets:
- `_PyAttr_FrameClaimable`: **`0.45% → 0.17%` (−62%!)** — dropped completely out of Top 25!
- `_Py_type_getattro_impl`: **`0.51% → 0.36%` (−29%!)** — dropped out of Top 25 (`pprint 2.01→1.77%`, `sympy 1.43→0.96%`, though `sympy`'s custom metaclasses spilled `0.92%` into `type_getattro_slow`!).

**Remaining `Attr` hotspots (`5.38%` 10-app; `12.4%` `sympy`, `9.1%` `docutils`, `8.0%` `sqlalchemy`):**
- `_PyObject_GenericGetAttrValue` (`0.50%`, #10, `42.71%` on `cmp r9d, [r8]` L1 cache tag miss + `16.58%` way-2 tag miss).
- `_PyType_LookupValueAndVersion` (`0.43%`, #14, `47.94%` on `cmp edx, [rax]` L1 tag miss + `28.95%` output store).
- `generic_getattr_value_nonfast_entry` (`0.36%`, #22, `12.94%` + `12.84%` + `10.37%` dispatching `PyMemberDescr`/`PyGetSetDescr` descriptors!).
- `generic_getattr_value` (`0.36%`, #25, `30.38%` L1 tag miss + `20.88%` descriptor-kind branch).

---

### Path #6: Track 8C Bytecode→IR Diet Slashed `compact_op` (−100%) & `_PyIR_Assemble` (−22%), Leaving `mj_dom_build` & `_PyTraceAlloc_Allocate`

Track 8C + removing Tier-1 double compilation cut `Compile` from `7.97% → 7.62%` (`argparse 15.5→12.5%`, `sqlglot 15.8→15.0%`, `dulwich 7.7→7.4%`, `mako 6.0→5.6%`, `tomli 2.4→2.1%`), with:
- `compact_op`: **`0.40% → 0.00%` (−100%!)** (`compact_op_slow` only `0.12%` → **−70% net!**)
- `_PyIR_Assemble`: **`0.50% → 0.39%` (−22%!)**
- `_PyMethodJit_EmitMethod`: **`0.39% → 0.28%` (−28%!)**
- `_PyMethodJit_WcAnalyzeTemplate`: **`0.27% → 0.19%` (−30%!)**

**Top 2 remaining compiler hotspots (both carrying stack canaries and multi-KB stack frames!):**
- **`mj_dom_build` (`0.47%`, #11, UP from `0.34%` due to more Tier-2 compiles):** `sub rsp, 0x268` + `rep stosq` + stack canary + a 60-instruction scalar-gather SSE loop (`56a750..56a894`) striding `0x980` bytes across `MJBlock` structs! Skipping dominator computation entirely on acyclic / single-predecessor CFGs eliminates most calls.
- **`_PyTraceAlloc_Allocate` (`0.43%`, #15, `1.02%` `django`):** `sub rsp, 0xec8` (`3,784 B` stack frame!) + stack canary + `_PyJitZone_AllocRaw` on every block.

---

### Path #7: `hexiom` Linked-Exit Thrash Still Present (`trace_policy.c` Unchanged in Iter 8)

`hexiom` `TRACE=on` improved `−1.84%` (`4.26 → 4.18 ms`, `0.669×` vs baseline), narrowing `on/off` from `1.122× → 1.046×` — **but only because `hexiom` `TRACE=off` regressed `+5.29%` (`3.80 → 4.00 ms`, `L1d MPKI 13.45 → 15.45`)**. `trace_summary()` confirms that `trace_policy.c` was not updated in Iter 8: `constraint_pass:142` (`697K` iters / `618K` exits = `88.6%` exit/iter), `Done.remove_unfixed:8` (`174K` iters / `273K` exits!), and `constraint_pass:79` (`250K` iters / `188K` exits = `75.2%` exit/iter) still churn **`1.02M` linked side exits** (`exits_linked = 1,021,567` vs `exits_to_copy = 68,288`) excluded from `window_exits` mean-trip retirement!
