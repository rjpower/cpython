# Iteration 5 (`8bec85b9eb5`) Annotated Assembly & Live JIT-M Disassembly Audit

**Binary:** `tj95-release` @ `8bec85b9eb5` (`pyjit-golden-20261208-iter5-frame64-nogchead-inline-opt2`)  
**Source Data:** `hot_annotates.txt` (`perf record -F 997 -e cycles:u`, `-X jit_perf_map`, `perf annotate -M intel`, live `/proc/self/mem` x86-64 disassembly of top-40 `py::jit:` methods across 12 apps).

---

## 1. Live `JIT-M` Instruction Mix (8-App Mean, 64B Frame Offsets)

*(With Iter 5's 64-byte `_PyInterpreterFrame`, header is `[r13+0x00..0x3f]`, `instr_ptr` is `[r13+0x20]`, `return_pc` is `[r13+0x30]`, and `slots[0]` starts at `[r13+0x40]`.)*

| Micro-Category Inside `JIT-M` | Iter 4 Share | **Iter 5 Share** | Delta | Iter 5 % Total Cycles | Notes |
| --- | ---: | ---: | ---: | ---: | --- |
| Guards / branches / tag checks | 33.13% | **31.68%** | −1.45 pp | **4.46%** | Down via dom-LICM + cross-word facts |
| Register ALU / moves / tag shifts | 20.69% | **20.99%** | +0.30 pp | 3.52% | |
| Frame-slot loads/stores (`[r13+>=0x40]`) | 15.21% | **15.24%** | +0.03 pp | **2.09%** | Down −0.33 pp of total cycles |
| Object/type/dict/card heap memory loads | 7.34% | **10.39%** | **+3.05 pp** | 1.34% | Inline dict probe-0 + `r12`-direct freelists + `_Py_NO_GC_HEAD` card marks moved heap ops into JIT-M |
| Call dispatch / `tstate` / resume stubs | 10.01% | **8.66%** | −1.35 pp | **1.46%** | Entry/resume trampolines remain hottest single sites |
| Inline RC (`inc`/`dec [reg]`, `owned_mask`) | 4.79% | **5.93%** | +1.14 pp | 0.64% | Down −0.16 pp of total cycles |
| Stack spills / `tpl_slot` (`[rsp+off]`) | 4.31% | **3.86%** | −0.45 pp | 0.62% | |
| Dynamic `_PyFb*` / RIP-relative loads | 1.70% | **1.68%** | −0.02 pp | 0.27% | |
| C-helper `call` instructions | 1.07% | **1.07%** | +0.00 pp | 0.18% | |
| **Frame header writes (`[r13+<0x40]`)** | 1.73% | **0.51%** | **−1.22 pp (−71%)** | **0.08%** | Crushed by 64B frame + cold `MJPcWord` lazy `instr_ptr`! |

- **Static `ip_stores_top40` (`mov [r13+0x20], ...`) dropped on all 9 apps** (`docutils` `443→348`, `sympy` `433→376`, `dulwich` `226→175`, `sqlglot` `259→205`, `pprint` `128→104`, `sqlalchemy` `615→572`, `tomli` `242→229`, `django` `151→144`), and **`zdup` remains `0`**. However, `104–572` `[r13+0x20]` stores STILL remain on raising/allocating C calls (`Mul.flatten +3725`, `PrettyPrinter._safe_repr +1c60`, `constraint_pass.<genexpr> +0233`), plus `24–176` `return_pc` (`[r13+0x30]`) stores per app.

---

## 2. Top 6 Hottest Remaining Code Paths (Annotated x86-64)

### Path #1: Out-of-Line Python Call Entry/Resume Trampolines (`Calls` `14.21%` + `JIT-M` stubs `1.46%` = `15.67%`)

Because Track 5A (direct native JIT-to-JIT calling convention) did not land in Iter 5, **84.7% of Python calls (`3,173 / 3,745` across 8 apps) still cross the C continuation boundary**. Every call still executes an `endbr64; sub rsp; mov r12, rdi; mov r13, rsi; jmp` trampoline on entry AND on every resume:

```nasm
; django_template :: Variable._resolve_lookup (fn = 1.803% total, window = 17.73% of fn!)
 17.73%  +0000: endbr64                      ; indirect-branch target penalty on EVERY call entry!
  0.00%  +0004: sub      rsp, 0x58
  0.00%  +0008: mov      r12, rdi            ; reload pinned tstate from ABI arg
  0.00%  +000b: mov      r13, rsi            ; reload pinned frame from ABI arg
  0.00%  +0013: movsxd   rax, DWORD [r12+0x38] ; py_recursion_limit
  0.00%  +0018: movsxd   rcx, DWORD [r13+0x38] ; frame->depth
  0.00%  +001c: cmp      rcx, rax
  0.00%  +001f: jg       cold_recursion_err
  0.00%  +0025: mov      rax, QWORD [r13+0x20]
  0.00%  +0029: mov      QWORD [r13+0x30], rax ; copy instr_ptr -> return_pc
  0.00%  +002d: mov      WORD [r13+0x3c], 0x0  ; clear return_slot
```

Identical continuation-table trampolines are the #1 hotspot inside:
- `sqlalchemy::_instance` (`+4b84`, **`11.86%`** of fn: 4 back-to-back `endbr64; sub rsp, 0xf8; mov r12,rdi; mov r13,rsi; jmp` stubs)
- `dulwich::_CommitTimeQueue.next` (`+2b97`, **`9.57%`** of fn: `endbr64; sub rsp, 0x108; mov r12,rdi; mov r13,rsi; jmp`)
- `tomli::key_value_rule` (`+228b/+22a1`, **`4.53%`** of fn: resume trampoline table)
- `pprint::PrettyPrinter.format` (`+025c..0298`, **`12.95%`** of fn: 16-instruction inline `PushHead` + `return_pc`/`return_slot`/`tstate->current_frame` setup before indirect jump)

**Wasted work:** With a direct C-stack JIT-to-JIT `call` ABI (callee-saved `r12`/`r13`, direct `call rel32` to fast entry, `ret` back to caller), every `endbr64` stub, `return_pc`/`return_slot` frame write, and indirect dispatch vanishes for `Call.Exact` (`1,100+` sites) and `Call.BoundExact` (`360+` sites).

---

### Path #2: Remaining 13-Insn `[r13+off]` + Double `owned_mask` + `inc`/`dec` Local-Write Dances (`JIT-M` `~3.5%` total)

Write-back loop pinning (`5c4b06f412f`) helped tight loops, but non-pinned locals, tuple unpacks, and iterator element stores across 6+ apps STILL execute full load-spill-`owned_mask`-`inc`-overwrite-`owned_mask`-`dec` sequences:

```nasm
; docutils :: StateMachine.check_line (fn = 0.569% total, window = 11.75% of fn)
  0.00%  +05e4: mov      rax, QWORD [rsp+0x38]         ; reload spilled temp
  0.00%  +05e9: mov      rcx, rax
  0.00%  +05ec: test     rcx, rcx                      ; redundant null check
  0.00%  +05ef: je       +05fc
  0.00%  +05f1: test     QWORD [rip+owned_mask], rcx   ; own.Dup #1
  0.00%  +05f8: jne      +05fc
  0.00%  +05fa: inc      DWORD [rcx]
 11.75%  +05fc: mov      rax, QWORD [r13+0xa8]         ; read old local slot
  0.00%  +0603: mov      QWORD [r13+0xa8], rcx         ; write new local slot
  0.00%  +060a: test     rax, rax                      ; own.Close on old local
  0.00%  +060d: je       +0620
  0.00%  +060f: test     QWORD [rip+owned_mask], rax
  0.00%  +0616: jne      +0620
  0.00%  +0618: dec      DWORD [rax]
  0.00%  +061a: je       cold_dealloc
  0.00%  +0625: mov      rax, QWORD [r13+0xa8]         ; IMMEDIATELY RELOADS SAME SLOT!
```

The EXACT same 12–16 instruction pattern (including immediate reload of the just-written slot!) dominates:
- `tomli::NestedDict.get_or_create_nest` (`+0478`, **`10.71%`** of fn; `mov [r13+0x58], rcx` + double `owned_mask`)
- `tomli::Flags.is_` (`+0f33`, **`5.49%`** of fn; `mov [r13+0x58], rcx` + double `owned_mask`)
- `sqlglot::_norm_args` (`+04cd`, **`7.99%`** of fn) & `Expression.__hash__.<genexpr>` (`+011b`, **`17.23%`** of fn): spills `rdx -> [rsp+0x38]`, reloads `[rsp+0x38] -> rcx`, stores `[r13+0x70]`, `own.Close` old slot, then IMMEDIATELY reloads `mov rax, [r13+0x70]`!
- `dulwich::parse_commit` (`+06e1`, **`18.21%`** of fn): two consecutive tuple-unpack `own.Dup` + `[r13+0x90/0x98]` stores.
- `networkx::core_number` (`+29bc`, **`29.62%`** of fn!): list-iterator step does `own.Dup` on element (`7.89%`), then re-tags index `add rcx, 1; shl rcx, 16; shr rcx, 16; movabs r11, 0x1000000000000; or rcx, r11` (**`21.42%`** of fn!!) and writes BOTH `[r13+0xa0]` and `[r13+0xe0]` on EVERY loop iteration!
- `hexiom :: constraint_pass.<genexpr>` (`+020f`, **`23.29%` on / `32.24%` off**): writes constant `None`/`True` (`0xfff8000000000001`) to `[r13+0x70]`, IMMEDIATELY reloads `mov rax, [r13+0x70]`, and zeroes `mov [r13+0x70], 0` before calling C yield (`_PyMethodJit_SuspendGenerator`)!

**Wasted work:** 3 concrete bugs/gaps visible directly in the asm:
1. Immediate store-then-reload (`mov [r13+off], rcx` followed 4 insns later by `mov rax, [r13+off]`): cross-word value forwarding is lost across `own.Close`!
2. List/tuple iterator index boxing (`shl 16; shr 16; movabs 0x1000000000000; or`) + `[r13+off]` store on every iteration (`21.4%` of `networkx::core_number`, `8.1%` of `sympy::Expr._expand_hint`, `7.6%` of `sqlalchemy::HasCacheKey._gen_cache_key`)!
3. Non-escaping local temps still paying `own.Dup` + `own.Close` when a borrowed reference suffices.

---

### Path #3: Non-ASCII UCS4 `_PyRop_UnicodeAsciiChar` (`4.21%` of `tomli_loads`) & `unicode_join_values_ascii_fast` (`5.70%` of `mako`)

**3a. Why `tomli_loads` STILL spends `4.21%` in C `_PyRop_UnicodeAsciiChar` (plus `3.2%` in `_PyRop_EqualStrings`):**

```nasm
; tomli_loads :: _PyRop_UnicodeAsciiChar (app = 4.21%, 10-app mean = 0.42%)
  3.26%  64b720: endbr64
  1.63%  64b728: shl    rsi, 0xd
  7.12%  64b730: sar    rsi, 0xd                 ; untag int51 index
  0.54%  64b738: and    dh, 0x60                 ; check compact ASCII -> FAILS! TOML file is UCS4!
  1.61%  64b73b: je     64b780                   ; NEVER TAKEN on tomli's UCS4 input!
  7.62%  64b73d: mov edx, eax; shr dx, 10; and edx, 7 ; extract kind (= 4!)
  3.80%  64b746: cmp dx, 1; je ...; cmp dx, 2; je ... ; fall through to UCS4
  3.79%  64b7a0: lea rdx,[rdi+0x20]; add rdi,0x30; test ah,0x40; cmovne ; compact UCS4 base = rdi+0x30
  4.94%  64b75b: mov    edx, DWORD [rdi+rsi*4]   ; 4-byte UCS4 char load
 36.41%  64b75e: xor    eax, eax                 ; L1/L2 latency stall waiting on [rdi+rsi*4]
  0.55%  64b763: cmp    edx, 0x7f; ja ret_null   ; ASCII range check (passes 99.9% of chars!)
  1.65%  64b769: lea    rax, [_PyRuntime+0x18850 + rdx*40]
 23.90%  64b778: or     rax, 0x1                 ; tag immortal ASCII singleton
  2.11%  64b77c: ret
```

**Root cause:** The `tomli_loads` benchmark document contains non-BMP Unicode characters (emoji/symbols), so the entire parsed string is **compact UCS4 (`kind=4`, data at `[rdi+0x30]`, stride 4)** — NOT compact ASCII! Method JIT's inline `GetItem.Str` only handles compact ASCII (`state & 0x60 == 0x60`), so **100% of `src[pos]` indexing in `tomli_loads` bails out to C `_PyRop_UnicodeAsciiChar`**! Adding a 4-instruction compact-UCS4 (`kind==4`, `c <= 0x7f`) inline branch in Method JIT eliminates `4.2%` of `tomli_loads`!

**3b. Inside `unicode_join_values_ascii_fast` (`5.70%` of `mako`, `0.75%` 10-app mean):**
Iter 5's ASCII join fast path (`5a876c7a1e8`) slashed `PyUnicode_Join` + `_PyUnicode_JoinArray` from `1.17% → 0.19%` and drove **`mako` −8.9%**, yet Pass 2 of `unicode_join_values_ascii_fast` still burns **66.7%** of its time calling `memcpy@plt` per tiny HTML fragment:

```nasm
; mako :: unicode_join_values_ascii_fast Pass 2 (lines 727-751 of hot_annotates.txt)
 14.41%  2ef083: cmp    rax, rdi                  ; REDUNDANT pointer-tag check (Pass 1 already proved exact str!)
 34.54%  2ef094: mov    rdx, QWORD [rdi+0x10]; test rdx, rdx ; load length
  7.71%  2ef0b4: mov    [rbp-0x50..-0x28], r11/r8/r9/rcx/r10/rdx ; SPILL 6 REGISTERS TO STACK!
  1.55%  2ef0b8: call   memcpy@plt                ; PLT CALL FOR 1-16 BYTE STRINGS!
 13.86%  2ef0c1: mov    r11/r8/r9/rcx/r10, [rbp-0x50..-0x30] ; RELOAD 6 REGISTERS FROM STACK!
```

Replacing the `memcpy@plt` call with an inline `if (len <= 16)` copy (keeping loop vars in callee-saved registers) eliminates both the 6-register spill/reload and PLT call overhead on every short string!

---

### Path #4: Polymorphic Attr & Dict C Helpers (`Attr` `5.43%` + `dict_hash_lookup` `5.18%` = `10.61%`)

**4a. `_PyObject_GenericGetAttrValue` (#4 overall, `0.95%` 10-app mean; `2.55%` `docutils`, `1.46%` `sqlglot`):**
- **Prologue/epilogue (6 callee-saved pushes + `sub rsp, 0x48`)**: `~12%` of cycles.
- **L1 cache probe (`251e7c..251e89`)**: **`26.46%`** stalled on `cmp r9d, DWORD [rax]` (type-version tag miss/cache latency), plus TLS lookup `fs:[-16] -> [rax+0x1f6a8]`.
- **Inline instance dict check (`251ef3..251f40`)**: `18.1%` (`cmp [rsi+3], 0` `7.56%`, `add DWORD [rax], 1` `7.10%`).

**4b. `_Py_type_getattro_impl` (`0.49%` mean, `2.18%` `pprint_pformat`):**
- STILL runs **TWO full multiplicative-hash L1 probes** (`imul 0x9e3779b97f4a7c15; shr 53; shl 6`) — first on metaclass `Py_TYPE(type)` (**`11.14%`** at `2ce6d4`) and second on `type` itself (**`14.41%`** at `2ce75d`) — even when `Py_TYPE(type) == &PyType_Type`!

**4c. `unicodekeys_lookup_unicode` (`0.70%` mean, `11.25%` `networkx_k_core`!) + `_Py_dict_lookup` (`0.44%`) + `dict_lookup_general` (`0.54%`, `1.87%` `pprint_pformat`):**
- In `unicodekeys_lookup_unicode`, **`48.34%`** of cycles hit `cmp r8, rax` (`15.82%`) + `cmp r10, [rax+0x18]` (`32.52%`) after a 6-register prologue.
- In `networkx_k_core`, **`_PyDict_TryGetFastBorrow` (`12.84%`) + `unicodekeys_lookup_unicode` (`11.25%`) + `insertdict` (`6.34%`) = `30.43%`** of the entire benchmark (with `2.01` dTLB MPKI and `0.914` IPC — pure graph-dict pointer chasing!).

---

### Path #5: Allocator, Container Deallocs & `_Py_NO_GC_HEAD` Card Marking (`Mem/GC` `13.36%`)

Iter 5's `_Py_NO_GC_HEAD` + `r12`-direct freelists cut `Mem/GC` by **−1.33 pp (`14.69% → 13.36%`)** and crushed `gc_collect_main` (`0.62% → 0.07%`, −89%) and `_PyRop_TupleAlloc` (`0.43% → 0.06%`, −86%). What remains:

- **`tuple_dealloc` (#3 overall, #1 non-irreducible C symbol, `1.02%` mean; `1.94%` `sympy_expand`):**
  - `15.2%` on `endbr64` + flag check (`2966c0..2966c4`)
  - **`38.5%`** in element decref loop (`296710..29672c`: `test rdi, rdi` `18.55%`, `sub [rdi], 1; je` `14.85%`)
  - **`25.1%`** pushing onto TLS freelist (`296803..296834`: `fs:[-16]`, `cmp [rax+0x3300], 0x7cf` `11.42%`, store `8.60%`)
  - **Why PEA didn't dent `tuple_dealloc` more:** `-X method_dump=summary` shows only **`0` PEA tuples sunk** on `tomli_loads` (35 fns) & `sympy_expand` (153 fns), **`1`** on `sqlglot_optimize` (100 fns), and **`9`** on `docutils` (332 fns) — **only 10 total across 620 compiled methods** because most short-lived tuples cross an inlined return or enter dict/iterator ops!
- **`_PyObject_MiMalloc` (`0.80%`) + `mi_heap_malloc` (`0.87%`) + `mi_free_ex` (`0.92%`) = `2.59%`:**
  - `_PyObject_MiMalloc` STILL spends **`55.5%`** on 3 TLS/thread-id guards (`fs:[-8]` `35.4%`, `[rax+0x2540]` `8.2%`, `cmp fs:[0], [rdi+0x10]` `12.0%`) before touching the freelist!
  - `mi_heap_malloc` spends **`81.9%`** on 2 instructions (`test rdx, rdx` `31.6%` + `add WORD [rax+0x20], 1` `50.4%`, pure freelist-pointer chase latency).
  - `mi_free_ex` spends **`45.6%`** on segment bit-math (`2748fd..27491a`) + **`20.2%`** on `cmp BYTE [rdi+0xe], 0`.
- **Card-marking overhead in `JIT-M` (`sqlalchemy::BaseRow.__init__ +03fe`, `14.05%` of fn):**
  ```nasm
  0.00%  +03fe: sar  rsi, 0xa; and rsi, 0x3f; mov r10d, 1; mov rcx, rsi; shl r10, cl
  0.00%  +0415: mov  rsi, QWORD [rax+0x58]
 14.05%  +0419: or   rsi, rcx
  0.00%  +041c: mov  QWORD [rax+0x58], rsi
  ```
  Card-bitmap bit-set on inline-allocated GC objects (can be hoisted/coalesced when multiple fields are initialized, or skipped for statically non-GC values!).

---

### Path #6: Method-JIT Compile Overhead & `sqlglot_optimize` / `hexiom` Regressions (`Compile` `8.35%` + `ir_tail_*` `5.80%`)

**6a. `mj_dom_build` (`0.48%` 10-app mean, NEW #20 overall) allocates 8 zone buffers BEFORE checking `reachable <= 2`:**

```nasm
; django_template :: mj_dom_build (app = 1.19%, 10-app mean = 0.48%)
  5488f5..54898a: 8× call _PyJitZone_Alloc     ; ALLOCATES 8 ARRAYS UNCONDITIONALLY!
  5489f4:         call _PyMethodJit_ComputeReachability
  548a40..548a61: scan all blocks counting reachable blocks
  548a63:         cmp  edx, 0x2
  548a66:         jbe  548c1b                  ; EARLY RETURN FOR <=2 BLOCKS — AFTER 8 ALLOCS + BFS!
```

And **`mj_compute_tpl_liveness` (`0.62%` mean, DOUBLED from `0.30%` in Iter 4; `2.89%` `argparse`, `0.86%` `sqlglot`, `0.78%` `django`)** spends `73.7%` in its backward fixed-point scan (`553a63..553ad0`) over all template ops on every compiled method — even cold methods that will only run 1,024–2,000 times!

**6b. `sqlglot_optimize` Iter 5 Regression (`+4.2%` on / `+9.1%` off, `ir_tail_*` `5.06% → 12.08%`):**
- In Iter 4, `Expression.bfs` (`2.39%` total), `Expression.dfs` (`0.84%`), and `replace_children` (`0.84%`) were the #1, #4, and #5 hottest compiled `JIT-M` functions.
- In Iter 5, **none of those 3 hot generator/loop methods compile** (`0` entries under `-X method_dump=summary`), causing `switch` exits to double (`593K → 1,247K`), `instructions:u` to jump **+18.9%**, and `ir_tail_*` to surge **+7.02 pp** (`ir_tail_Call_Exact` `1.19%`, `ir_tail_Unpack_Tuple` `1.12%`, `ir_tail_Return_Empty` `0.93%`).

**6c. `hexiom` Trace-JIT Slowdown (`TRACE=on` `4.27 ms` vs `TRACE=off` `3.85 ms`, `+10.9%` slower):**
- `trace_summary`: `18` roots compiled, **`10` unlinked for thrashing** (`aborts: {'thrash': 10, 'refused': 14}`, `compile_ms: 4.97 ms`), AND the top 2 *still-active* trees (`constraint_pass@142` and `constraint_pass@79`) have **88.6% and 116.8% exit-to-iteration ratios** (`618K / 697K` and `188K / 161K`, averaging ~1 iteration per entry!).
- Because `exits_linked` (`786,293`) do not trigger thrash retirement, `hexiom` executes **+5.5% MORE instructions** (`1.183G → 1.248G`) and suffers **−4.9% lower IPC** (`1.825 → 1.736`, `+14%` L1D MPKI, `+26%` dTLB MPKI) under `TRACE=on`!
