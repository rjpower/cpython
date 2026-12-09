# Iteration 6 (`a1598f9c803`) Annotated Assembly & Live JIT-M Disassembly Audit

**Binary:** `tj95-release` @ `a1598f9c803` (`pyjit-golden-20261208-iter6-opt3-builtins-weakref64-dict-reentry`)  
**Source Data:** `hot_annotates.txt` (`perf record -F 997 -e cycles:u`, `-X jit_perf_map`, `perf annotate -M intel`, live `/proc/self/mem` x86-64 disassembly of top-40 `py::jit:` methods across 12 apps).

---

## 1. Live `JIT-M` Instruction Mix (8-App Mean, 64B Frame Offsets)

*(64-byte `_PyInterpreterFrame`: header `[r13+0x00..0x3f]`, `instr_ptr` at `[r13+0x20]`, `return_pc` at `[r13+0x30]`, `slots[0]` at `[r13+0x40]`.)*

| Micro-Category Inside `JIT-M` | Iter 5 Share | **Iter 6 Share** | Delta | Iter 6 % Total Cycles | Notes |
| --- | ---: | ---: | ---: | ---: | --- |
| Guards / branches / tag checks | 31.68% | **27.77%** | **−3.91 pp** | **4.35%** | **Biggest drop!** Optimizer v3 body-gate hoisting + cold-rejoin kill |
| Register ALU / moves / tag shifts | 20.99% | **19.97%** | **−1.02 pp** | 3.32% | De-retagged `ForIter` indices (no more `shl 16; shr 16; or 0x10000...`!) |
| Object/type/dict/card heap memory loads | 10.39% | **12.41%** | +2.02 pp | 1.35% | Inline UCS4 `GetItem.Str` + inline `Call.Init` + dict probe-0 |
| Call dispatch / `tstate` / resume stubs | 8.66% | **12.02%** | **+3.36 pp** | **1.29%** | Track 6B inlined `frame.Allocate`/`PushHead`/resume stubs into JIT-M (cut `Calls` −1.0 pp) |
| Frame-slot loads/stores (`[r13+>=0x40]`) | 15.24% | **11.93%** | **−3.31 pp** | **1.89%** | **Second biggest drop!** Post-`own.Close` slot forwarding worked! |
| Inline RC (`inc`/`dec [reg]`, `owned_mask`) | 5.93% | **7.86%** | +1.93 pp | 0.70% | More work stays inside JIT-M |
| Stack spills / `tpl_slot` (`[rsp+off]`) | 3.86% | **4.16%** | +0.30 pp | 0.67% | Larger multi-return inlined bodies |
| Dynamic `_PyFb*` / RIP-relative loads | 1.68% | **1.79%** | +0.11 pp | 0.28% | |
| Frame header writes (`[r13+<0x40]`) | 0.51% | **1.12%** | +0.61 pp | 0.18% | Inline `frame.Allocate` + `return_pc` writes moved from C into JIT-M |
| C-helper `call` instructions | 1.07% | **0.96%** | −0.11 pp | 0.16% | |

- **Static `ip_stores_top40` & `retpc_stores_top40`:** `zdup` remains **`0`** across all 12 apps. `sqlalchemy_declarative` dropped `ip_stores` **`572 → 485`** and `retpc_stores` **`176 → 143`**; most other apps rose slightly (`+5–38`) as 2 MB hot-only budget + multi-return inlining expanded top-40 function bodies (`docutils` `348 → 386`, `sympy` `376 → 402`, `sqlglot` `205 → 223`).

---

## 2. Top 6 Hottest Remaining Code Paths (Annotated x86-64)

### Path #1: Continuation-Table Python Call ABI & Un-Sunk Tuple Returns (`Calls` `13.69%` + `JIT-M` dispatch `1.47%` + `tuple_dealloc` `1.22%` = `16.38%`)

Track 6B inlined `frame.Allocate` and `PushHead` into `JIT-M` (dropping `ir_tail_*` by `−1.49 pp` on steady-state apps), **but `83.8%` of Python calls (`3,801 / 4,534`, including `1,757` monomorphic `Call.Exact`/`Call.BoundExact`) STILL use the indirect continuation-table ABI**:

```nasm
; pprint_pformat :: PrettyPrinter.format (fn = 3.20% total, window = 11.13% of fn!)
  0.26%  +03e4: mov      QWORD [r12+0x108], r13       ; pop frame stack pointer
  0.00%  +03ec: mov      rax, QWORD [rsp]             ; caller frame
  0.00%  +03f0: movzx    ecx, WORD [rax+0x3c]         ; caller->return_slot
  2.07%  +03f4: mov      rdx, QWORD [rsp+0x8]         ; return value
  0.00%  +03f9: mov      rsi, QWORD [rax+rcx*8+0x40]  ; old value in caller slot
  5.70%  +03fe: mov      QWORD [rax+rcx*8+0x40], rdx  ; store return value to caller slot
  0.25%  +0403: test     rsi, rsi                     ; own.Close old slot
  1.05%  +0406: je       ...
  0.00%  +0408: test     QWORD [rip+owned_mask], rsi
  0.00%  +0419: mov      rcx, QWORD [rax+0x30]        ; load caller->return_pc
  0.52%  +041d: mov      rdx, QWORD [r12+0x18]        ; check eval_breaker
  0.50%  +0422: test     edx, 0x200
  0.00%  +042e: mov      rsi, rax                     ; indirect jump back to resume stub!
```

And every resume/entry stub STILL pays `endbr64; sub rsp, N; mov r12, rdi; mov r13, rsi`:
- `dulwich::_parse_message` (`+058f`, **`8.15%`** of fn: `endbr64; sub rsp, 0xa8; mov r12, rdi; mov r13, rsi`)
- `hexiom::constraint_pass` (`+21ef`, **`6.66%`** of fn: `endbr64; sub rsp, 0x118; mov r12, rdi; mov r13, rsi`)
- `docutils::Element.__init__` (`+0000`, **`3.43%`** of fn: `endbr64; sub rsp, 0xd8; mov r12, rdi; mov r13, rsi; mov [r13+0x30], return_pc`)
- `pprint::PrettyPrinter._safe_repr.cold` (`+54ac..54c4`, **`14.37%`** of cold fn: `add rsp, 0x128; jmp` trampolines)
- `call_bind_simple` (`0.46%` 10-app, `1.67%` `django`): `18.89%` checking default-arg counts + `12.40%` computing frame size before pushing a frame.

**Paired with `#1` non-irreducible C symbol `tuple_dealloc` (`1.22%` 10-app, `2.25%` `tomli_loads`, `10/10` apps!):**

```nasm
; tomli_loads :: tuple_dealloc (app = 2.25%, 10-app mean = 1.22%)
 21.92%  298800: endbr64                              ; indirect tp_dealloc call stall!
  3.19%  298804: test   BYTE [rdi+0x6], 0x10          ; check freelist / tracked flag
  3.16%  29882f: movzx  edx, BYTE [rdi+0x5]           ; GC tracked check
  0.00%  298850: mov    rdi, QWORD [rdx+rax*8+0x20]   ; element load
 13.51%  298855: test   rdi, rdi
  4.24%  29885a: test   rdi, rsi                      ; owned_mask check
  0.00%  29885f: sub    DWORD [rdi], 0x1              ; element decref
  9.31%  298862: je     _Py_Dealloc
  5.06%  298868: sub    rax, 0x1; jae 298850
  9.30%  29894b: mov    rcx, QWORD [rax+0x3300]       ; TLS freelist numfree load (fs:[-0x20])
  9.52%  298952: cmp    rcx, 0x7cf                    ; cap check (2000)
  6.31%  298974: mov    QWORD [rax+0x3300], rcx       ; store numfree
```

**Wasted work:** On `tomli_loads`, `tuple_dealloc` (`2.25%`) + `_PyRop_TupleTrack` (`1.33%`) = **`3.58%`** is pure churn from parser helpers returning `(pos, value)` 2-tuples across non-inlined `Call.Exact` calls. A direct C-stack `call rel32` / `ret` ABI (callee-saved `r12`/`r13`, direct register return + optional `(rax, rdx)` 2-tuple return protocol for `Call.Exact` callers that immediately `UNPACK_SEQUENCE 2`) eliminates BOTH the continuation-table overhead AND the tuple allocation/deallocation churn!

---

### Path #2: Compile-Time Inflation — `mj_dom_build` (`0.67%`) + `mj_compute_tpl_liveness` (`0.63%`) + `_PyIR_Assemble` (`0.58%`) + `_PyRegCfg_Compact` / `compact_op` (`0.78%`) (`Compile` `9.86%` 10-app!)

Expanding hot-only code coverage (`docutils` `236 → 390` codes, `sqlalchemy` `234 → 382` codes) + multi-return inlining (`+154` sites) drove `Compile` UP **`+1.50 pp` (`8.35% → 9.86%`)**. Look at `mj_dom_build` (`#4` non-irreducible C symbol overall!):

```nasm
; argparse_many_optionals :: mj_dom_build (app = 2.12%, 10-app mean = 0.67%, 9/10 apps!)
  0.00%  551eed: sub    rsp, 0x1000                   ; 5 KB stack probe on EVERY call!
  0.00%  551ef4: or     QWORD [rsp], 0x0
  0.00%  551ef9: sub    rsp, 0x3f8
  0.00%  551f4f: rep    stos QWORD [rdi], rax         ; zero 0x2e0 bytes BEFORE checking nblocks <= 2!
  0.00%  551f56: cmp    r15d, 0x2; jbe exit
  ...
  0.00%  551fb7: call   _PyJitZone_Alloc              ; alloc #1 (reachable)
  0.00%  551fdd: call   _PyMethodJit_ComputeReachability
  ...
  0.00%  55206d: call   _PyJitZone_Alloc              ; alloc #2..#7 (6 more separate zone allocs!)
```

And `mj_compute_tpl_liveness` (`0.63%`, `2.74%` `argparse`):
```nasm
; argparse_many_optionals :: mj_compute_tpl_liveness (app = 2.74%, 10-app mean = 0.63%)
 12.20%  5654b7: jne    5654a0                        ; bit-by-bit loop building exit live mask (could be ((1ULL<<n)-1)<<base!)
  0.00%  56551a: movzx  ecx, WORD [rax+0x6]
 46.57%  56551e: cmp    cx, 0xffff                    ; hot inner backward scan over EVERY IR op of EVERY block!
 10.56%  565522: je     565534
```

**Wasted work:** Cold methods that run `<100` times pay full Tier-2 dominance (`mj_dom_build`), whole-CFG liveness (`mj_compute_tpl_liveness`), multi-return inlining, PEA, and register compaction (`_PyRegCfg_Compact` `0.39%` + `compact_op` `0.39%` = `0.78%`). A **Two-Tier Method JIT** (fast Tier-1 baseline compile skipping dom/liveness/inlining/PEA, promoting to Tier-2 only after `~256–512` calls or hot loop backedges) + coalescing `mj_dom_build`'s 7 allocations and replacing `mj_compute_tpl_liveness`'s bit-by-bit shift loop with a single bitmask shifts `Compile` from `~9.9%` down toward `~3–4%`!

---

### Path #3: Polymorphic Attr Lookups Still Hitting Global TLS `_PyTypeCache` (`Attr` `5.46%` + JIT-M attr guards `~1.5%`)

Track 6C cut `_PyObject_GenericGetAttrValue` by `−35%` (`0.95% → 0.62%`), yet the 6 attr C helpers (`_PyObject_GenericGetAttrValue` `0.62%`, `_PyType_LookupValueAndVersion` `0.56%`, `_Py_type_getattro_impl` `0.47%`, `generic_getattr_value` `0.43%`, `generic_getattr_value_slow` `0.39%`, `generic_getattr_value_nonfast_entry` `0.37%`) STILL total **`2.84%`** alone (`Attr` bucket **`5.46%`**, `11.7%` `sympy`, `11.1%` `docutils`):

```nasm
; docutils :: _PyObject_GenericGetAttrValue (app = 1.79%, 10-app mean = 0.62%)
  6.93%  254279: test   r9d, r9d                      ; tp_version_tag != 0
  4.77%  2542c7: add    r8, r10                       ; L1 type-cache bucket ptr (hash = imul 0x9e3779b97f4a7c15)
 38.23%  2542cd: jne    254320                        ; L1 cache miss/stall on [r8] (tag compare)!
  4.83%  2542ee: je     generic_getattr_value_nonfast_entry ; managed values valid check
 12.33%  254316: ret                                  ; after add DWORD [rax], 1 (INCREF!)
```

```nasm
; sympy_expand :: _PyType_LookupValueAndVersion (app = 1.31%, 10-app mean = 0.56%)
  5.55%  2b2b6b: mov    rcx, QWORD [rax+0x1f6c0]      ; TLS type-cache ptr
 38.31%  2b2ba6: jne    2b2bd0                        ; L1 cache tag stall on [rax]
 40.64%  2b2bc9: mov    QWORD [r8], rax               ; stall right after add DWORD [rax], 1 (INCREF!)
```

```nasm
; docutils :: RSTState.runtime_init (JIT-M fn = 0.582% total, window = 11.30% of fn)
  0.00%  +030a: imul     rsi, r11                     ; inline global _PyTypeCache hash in JIT-M!
  1.62%  +0318: shl      rsi, 0x6
  8.21%  +0322: cmp      rcx, rax                     ; L1 cache stall on [rdx] (megamorphic hash table!)
```

And in `generic_getattr_value_slow` (`0.39%`, `1.21%` `sympy`), **`25.98%`** (`5.99% + 19.99%`) is checking `[tp+0x110]` (`tp_descr_get`) and calling out-of-line `PyDescr_IsData` instead of checking a single `Py_TPFLAGS_IS_DATA_DESCR` bit!
**Wasted work:** An **inline 2–4 entry polymorphic attr PIC** in JIT-M (checking 2–4 baked `(tp_version, slot_offset)` pairs directly in code/inline-table before hashing into the global 2,048-entry TLS `_PyTypeCache`) plus an inline `type` attr fast path (`_Py_type_getattro_impl` `1.96%` on `pprint`) eliminates both L1 cache thrashing and C call/INCREF round-trips.

---

### Path #4: Out-of-Line `mi_heap_malloc` (`1.04%`) + `mi_free_ex` (`1.01%`) + `_PyObject_MiMalloc` (`0.66%`) + `PyUnicode_New.part.0` (`0.53%`) = `3.24%`

Look at how tiny the hot path of `mi_heap_malloc` (`1.04%`) and `_PyObject_MiMalloc` (`0.66%`) is:

```nasm
; sqlglot_optimize :: mi_heap_malloc (app = 2.13%, 10-app mean = 1.04%, 9/10 apps!)
  5.17%  2755c4: cmp    rsi, 0x400                    ; small alloc check (<= 1024B)
  0.00%  2755cd: lea    rax, [rsi+0x7]; shr rax, 0x3  ; size class (CONSTANT at JIT emit time!)
  0.00%  2755d5: mov    rax, QWORD [rdi+rax*8+0x100]  ; page = heap->pages_free_direct[wsize]
 25.13%  2755dd: mov    rdx, QWORD [rax+0x10]         ; block = page->free
  4.89%  2755e1: test   rdx, rdx; je _mi_malloc_generic
  0.00%  2755e6: mov    rcx, QWORD [rdx]              ; next = block->next
 64.81%  2755e9: add    WORD [rax+0x20], 0x1          ; page->used++ (stall waiting on [rdx]!)
  0.00%  2755ee: mov    QWORD [rax+0x10], rcx         ; page->free = next
  0.00%  2755f2: mov    rax, rdx; ret
```

**Wasted work:** For fixed-size JIT allocations (instances, tuples, lists, dicts, small unicode), the size class `(size+7)>>3` is a **compile-time constant**! Inlining those **6 instructions** directly off `r12->mi_heap` eliminates the C call, `endbr64`, TLS load (`fs:[-0x8]`), `cmp rsi, 0x400`, and shift — attacking `1.70%` (`mi_heap_malloc` + `_PyObject_MiMalloc`) immediately! Meanwhile, in `PyUnicode_New.part.0` (`0.53%`, `2.52%` `mako`), **`11.08%`** STILL stalls on `cmp QWORD [_PyRuntime+0x2a68], 0` (the global tracemalloc hook check!) on every single freelist hit.

---

### Path #5: `networkx_k_core` Hotspots — `list_remove` (`7.00%`) & `PyValue_FromObjectBorrow` (`3.91%`) & Dict Lookup (`20.7%`)

Two glaringly cheap C-level wins jumped right out of `networkx_k_core`'s disassembly:

```nasm
; networkx_k_core :: list_remove (app = 7.00% — 973 samples!)
  0.21%  1ed234: mov    rbx, QWORD [rax+r14*8]        ; item = ob_item[i]
 21.07%  1ed238: test   rbx, r12                      ; owned_mask check
  0.00%  1ed23d: add    DWORD [rbx], 0x1              ; INCREF EVERY VISITED ELEMENT BEFORE CHECKING item == target!!
 76.67%  1ed240: mov    edx, 0x2                      ; <--- 76.7% OF list_remove STALLS ON THIS RFO CACHE-LINE WRITE!
  0.10%  1ed248: mov    rdi, rbx
  0.00%  1ed24b: call   _PyValue_RichCompareBool      ; calls C richcompare even when rbx == r13!
  0.00%  1ed250: sub    DWORD [rbx], 0x1              ; DECREF EVERY VISITED ELEMENT!
```

```nasm
; networkx_k_core :: PyValue_FromObjectBorrow (app = 3.91% — 557 samples!)
  0.18%  212da0: test   rdi, rdi; je ret0
  0.00%  212da5: mov    rax, QWORD [rdi+0x8]          ; load ob_type (cold cache line!)
 98.77%  212da9: lea    rdx, [PyFloat_Type]           ; <--- 98.8% STALLS WAITING ON [rdi+0x8]!
  0.00%  212db0: cmp    rax, rdx; je _PyObject_ValueIdentity
  0.00%  212db5: lea    rdx, [PyLong_Type]
  0.00%  212dbc: cmp    rax, rdx; je _PyObject_ValueIdentity
```

**Wasted work:**
1. In `list_remove`, adding `if (item == target) goto found;` (and for `PyUnicode_CheckExact(target)` comparing `hash` + inline length/bytes without `INCREF`/`DECREF`) before taking a reference eliminates the **`76.7%`** RFO dirty-write stall on every scanned element!
2. When iterating or reading keys from a `DICT_KEYS_UNICODE` dict (`dictiter_next_key_value` / `_PyDict_TryGetFastBorrow`), every key is GUARANTEED to be an exact `PyUnicodeObject` (never `PyFloat` or `PyLong`), so `PyValue_FromObjectBorrow` (`3.91%` of `networkx`!) can be bypassed completely (just `key | (key->ob_refcnt < 0)` or direct tagged ptr)!
3. Also note the **Iter 6 win verified in `networkx::core_number`**: the Iter 5 `shl 16; shr 16; movabs 0x1000000000000; or` loop-index retagging (`21.4%` of fn in Iter 5!) is **100% GONE** (`+2aa1: mov rax, [rsp+0xb0]; add rax, 1`!).

---

### Path #6: `hexiom` Short-Trip Trace Overhead (`on/off = 1.051×`) & Remaining `JIT-M` Local/Generator Waste

Track 6D's `loop_reentry` + early thrash gate cut `hexiom`'s `on/off` overhead in half (`1.109× → 1.051×`), but `hexiom`'s two hottest active trace trees (`constraint_pass anchor 142`: `697K` iters / `618K` exits = **`88.6%` exit/iter**; `constraint_pass anchor 79`: `250K` iters / `188K` exits = **`75.2%` exit/iter**) STILL average only `1.13–1.33` iterations per trace entry (`10` trees unlinked for thrash). Meanwhile, in `hexiom::constraint_pass.<genexpr>` (`+01f8..0239`, **`23.45%`** of fn!), the generator yield STILL writes constant `True` to `[r13+0x70]`, immediately reloads it, and zeroes `[r13+0x70]` before calling `_PyMethodJit_SuspendGenerator`:

```nasm
; hexiom :: constraint_pass.<locals>.<genexpr> (fn = 4.68% total, window = 23.45% of fn)
  0.00%  +01f8: movabs   r11, 0xfff8000000000001      ; constant value
  0.00%  +0202: mov      QWORD [r13+0x70], r11        ; store to temp slot
  0.00%  +0206: mov      rax, QWORD [r13+0x70]        ; IMMEDIATELY reload same slot!
 23.45%  +020a: mov      QWORD [r13+0x70], 0x0        ; IMMEDIATELY zero same slot!
  0.00%  +021c: mov      QWORD [r13+0x20], 0x4fe762dbbb8
  0.00%  +0239: call     _PyMethodJit_SuspendGenerator
```

**Wasted work:**
1. Gating trace root compilation on **mean loop trip count (`>=3` iterations per loop entry)** prevents `hexiom`, `logging_silent` (`on/off=1.202×`), `comprehensions` (`1.112×`), and `deepcopy` (`1.085×`) from compiling short-trip loops that exit on iteration 1.
2. Forwarding single-use yield operands directly into `rcx` (skipping the store-reload-zero frame-slot round-trip) eliminates `23%` of `constraint_pass.<genexpr>`.
