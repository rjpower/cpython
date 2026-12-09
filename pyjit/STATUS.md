# Project status

## Live state

**Selected: `pyjit/golden` at `abfbc695afd`, 2026-12-09** (local tag
`pyjit-golden-20261209-iter10-rel32-setcontains-dealloc-poly`; **Iteration 10
Complete — `0.6865×` (`1.46×`) 16-App & `0.4506×` (`2.22×`) 29-Kernel All-Time
Bests; 16/16 Apps Beat `golden87`!** — Direct `call rel32` monomorphic patching
(`600` patched sites across 8 apps / `1,326` across 13 `perf record` runs,
cutting indirect `call r11` **−94.0% `979→59`** & L1i MPKI on 9/13) + `coroutines`
`.hot` yield-resume recovery (**−9.3%**, `fibonacci.cold` 100% gone) + widened
`leaf_entry` v2 (`16→31` unique units) + live-slot `RetireFixed` HWM,
`Truth.Plain` Mode-1 & 1-exec `FB_COLD` property unlock (`50→65` sites) +
`Call.BoundGeneral`/`_Py_CALL_BIND_LEAD` + 3-way `Call.PolyExact` (`13→23`,
`+35` total inlined sites) + PEA-2B, Trace-JIT inline `obj.SetContains` 128-bit
ASCII bitmap (`tomli` `_PySet_Contains` **−96% `2.16%→0.08%`**) + exact-type
cold `r12` freelist push stub (`mako` L1i 3× lower) + `issubclass`/`getattr`
intrinsics (`pprint` `_Py_type_getattro_impl` **−99.6%**, `builtin_issubclass`
**−100%**) + inline 1–4 way `Call.PolyExact` PIC (`richards` `_PyRop_PushPolyExact`
**−100%**), and runtime/dealloc/compiler fast paths (`Alloc/RC/GC` **−1.12 pp
`12.24%→11.12%`**: `py_dealloc_gc` **−100%**, `tuple_dealloc` **−38%**,
`list_dealloc` **−25%**, `dict_dealloc` −15% & `unicode_dealloc` −29% frameless/
canary-free out of Top 25, `_PyRegCfg_Compact` −25% stack 15× smaller out of Top
25, `networkx` `dictiter_next_key_value` **−38% `4.96%→3.09%`**) + all Hydrogen
#10 P0/P1/P2 fixes; **`0.6865×` (−31.35% / 1.46× — new all-time best, −1.51% bn
vs Iter 9, −24.22% vs Stage 6; `0.7029×` vs `golden87` with 16/16 beating
`golden87` as `sqlalchemy` crossed `<1.00×` to `0.9914×`!; `TRACE=off` `0.6846×`;
Core 8 `0.6215×` −1.69%: `tomli_loads` `0.4050×` / 2.47× −3.25%, `mako` `0.412×`,
`hexiom` `0.5974×` −5.03%, `django_template` `0.6738×` −3.10%, `html5lib`
`0.7025×` −1.21%, `dulwich` `0.8302×` −1.01%; Other 8 `0.7583×` −1.33%:
`pprint_pformat` `0.5905×` −7.27% broke `0.60×`!, `sqlglot` `0.7175×` −2.22%,
`bpe_tokeniser` `0.8526×` −1.86%, `networkx` −1.98% raw)** across the full
14/16-app real-world suite, & **`0.4506×` (`2.22×` — new all-time best, −2.63%
bn vs Iter 9, −14.11% vs Stage 6, 24/29 improved!; 28 excl. `unpack` `0.5323×`,
Method-JIT-only `TRACE=off` `0.5697×` −3.36%; `go` −11.4%, `coroutines` −9.3%,
`deltablue` −8.7%, `richards` −7.3% `0.244×` full recovery, `comprehensions`
−5.3%, `fannkuch` −5.2%, `raytrace` −4.9% `0.330×`)** on 29 canonical kernels vs
upstream CPython; **`JIT Tot` all-time high `24.29%`**; **`lint_static.py
--strict = 0`**; 4/4 local configs (GCC/Clang release+asserts, 669/669 × 4 +
`PYTHONMALLOC=debug` 27/27 + `PYTHON_JIT=always` 27/27) 100% green; archived in
[results/iter10_16app_eval/README.md](results/iter10_16app_eval/README.md)).
It fast-forwards from iter9-leaf-dunder-pic-gc-runtime (`dcf06dc5930`,
local tag `pyjit-golden-20261209-iter9-leaf-dunder-pic-gc-runtime`;
archived in [results/iter9_16app_eval/README.md](results/iter9_16app_eval/README.md)),
iter8-directcall-tuple2-pea-ir-runtime (`d60c27dac36`,
local tag `pyjit-golden-20261208-iter8-directcall-tuple2-pea-ir-runtime`;
archived in [results/iter8_16app_eval/README.md](results/iter8_16app_eval/README.md)),
iter7-twotier-pea2-regalloc-pic-trace (`8887ec8c485`,
local tag `pyjit-golden-20261208-iter7-twotier-pea2-regalloc-pic-trace`;
archived in [results/iter7_16app_eval/README.md](results/iter7_16app_eval/README.md)),
iter6-opt3-builtins-weakref64-dict-reentry (`a1598f9c803`,
local tag `pyjit-golden-20261208-iter6-opt3-builtins-weakref64-dict-reentry`;
archived in [results/iter6_16app_eval/README.md](results/iter6_16app_eval/README.md)),
iter5-frame64-nogchead-inline-opt2 (`8bec85b9eb5`, local tag
`pyjit-golden-20261208-iter5-frame64-nogchead-inline-opt2`; archived in
[results/iter5_16app_eval/README.md](results/iter5_16app_eval/README.md)),
iter4-wholefn-layout-compile-containers (`282245fc07b`, local tag
`pyjit-golden-20261207-iter4-wholefn-layout-compile-containers`), iter3-lint0-tracefix-inline2-mjopt-runtime (`8181b7b66f6`, local tag
`pyjit-golden-20261207-iter3-lint0-tracefix-inline2-mjopt-runtime`), iter2-thp-trace-inline-gen (`737b5c82e7d`, local tag
`pyjit-golden-20261207-iter2-thp-trace-inline-gen`), iter1-hygiene-codesize-runtime (`7ccbe7f3868`, local tag
`pyjit-golden-20261206-iter1-hygiene-codesize-runtime`), stage6-3-direct-ccalls-trace-hygiene (`b4b765622bc`, tag
`pyjit-golden-20261206-stage6-3-direct-ccalls-trace-hygiene`),
stage6-1-2-method-jit-mega-attr (`528c3282a03`, tag
`pyjit-golden-20261206-stage6-1-2-method-jit-mega-attr`),
stage6-0-hygiene-rop-predicates (`6c32aea0e25`, tag
`pyjit-golden-20261206-stage6-0-hygiene-rop-predicates`),
trackb-calls-codesize (`5a609ecdb88`, tag
`pyjit-golden-20261206-trackb-calls-codesize`), trackb-traps-mega-attr
(`0618b19fb8b`, tag `pyjit-golden-20261206-trackb-traps-mega-attr`),
track0c-jitir-aspects (`42fa06f07d6`, tag
`pyjit-golden-20261206-track0c-jitir-aspects`), tracka-antithrash
(`d9afe16b172`, tag `pyjit-golden-20261206-tracka-antithrash`), track0-emitter
(`4b713a11dee`, tag `pyjit-golden-20261205-track0-emitter`), neon-clean
(`61b234ba6e1`, tag `pyjit-golden-20261205-neon-clean`), stage4-m8-final
(`7d14f5a0a9b`, tag `pyjit-golden-20261205-stage4-m8-final`), wave4a
(`69fef6b240a`, tag `pyjit-golden-20261204-wave4a`), stage3-final
(`05a77b4926a`, tag `pyjit-golden-20261204-stage3-final`), wave3d
(`313fae9ee5c`, tag `pyjit-golden-20261204-wave3d`), wave3c (`5eb469e9324`, tag
`pyjit-golden-20261204-wave3c`), wave3b (`9aaaf50b8e0`, tag
`pyjit-golden-20261204-wave3b`), wave3a-clean (`f3f04ab8bab`, tag
`pyjit-golden-20261204-wave3a-clean`), wave3a (`42bb0119867`, tag
`pyjit-golden-20261204-wave3a`), modular96 (`ac0ff88f14b`, tag
`pyjit-golden-20261203-modular96`), clean96 (`9ebeff21273`, tag
`pyjit-golden-20261203-clean96`), frames96 (`62833e39b71`, tag
`pyjit-golden-20261203-frames96`; round tj96, stage 2), and struct96
(`412063ffe16`, tag `pyjit-golden-20261202-struct96`). Earlier goldens are
tags (`pyjit-golden-*`).

- **Stage 6 — Canonical `.rop` C-Calls, Method-JIT Speed, V8 Megamorphic Attr Cache & Trace Hygiene (`17dc18c6d38`..`b4b765622bc`):**
  - **Stage 6.0 (`6c32aea0e25`)**: Moved raw x64 bytes out of `method_x64.c` into `jit_x64_asm.h`, unified `mj_lower_ref_op` into `trace_x64_lower.c` (removing `method_x64.c` from `check_value_api.py` `ENCODING_FILES`), fixed `trace_exit.c::resume_at()`, split 5,181L `method_expand.c` into 4 modules, and promoted all 11 C-call predicates + `frame.RecursionClear` → `trace.CStackOk` into canonical `.rop` (−555L `trace_expand_calls.c`, −160L `pycore_rop_externs_call.h`).
  - **Stage 6.1 (`528c3282a03`)**: Per-site inline direct Method-JIT dispatch + ~25B `entry_zero` fast path eliminating shared `tramp_switch` `jmp rax` collisions (`1→0`, branch misses −3.6% to −9.8%, `hot_bytes` −0.76%), pure-const jump threading, exact backward `tpl_slot` liveness, and single-pred register carry eliminating 100% of consecutive stack STL stalls; lowered `Binary/Add/Unpack.Generic` & `GetAttr.PointerSlot` + inlined `GetAttr.PolyInstance` (`raytrace` exits −99.98%, `sympy` rejoins −89.2%, `html5lib` rejoins −97.7%).
  - **Stage 6.2 (`528c3282a03`)**: 64B-aligned 2-way 128 KiB L1 type cache packed with V8-style `inst_basicsize`/`inst_kind` (`INLINE_SLOT`/`NOT_IN_KEYS`/`NO_DICT` + `DESCR_*`)/`inst_ix`, borrowed L1 in `_Py_type_getattro_impl`/`_PyObject_GenericSetAttrWithDictValue`, `_PyType_LookupValueAndVersionUncached`, and Trace `Type.basicsize` immediate folding (`[o+20]`).
  - **Stage 6.3 (`b4b765622bc`)**: Canonical `.rop` direct `METH_VALUE` C-calls (`call.CValue0..4` → 5-byte `call rel32` / `call rax` via shared `_PyJitCodegen_CallCValue`) + immutable `init`-field hoisting (`mako` wrappers `4.65% → 0.00%`); extern return facts (`tomli` `parse_basic_str:10` −20.3% code, `tomli` +10.5%), read-only `own.Dup`+`Close` cancellation (`deltablue` −26.9% trace code), single-owner peel/profitability gates curing `raytrace` (`190 KB → 7.6 KB`, `on/off` `1.070× → 0.973×`), and direct Trace→Method loop-exit stubs (`_PyTraceTarget_LinkMethodExit`).
  - **Stage 6 Final Benchmarks (CPU 15, `tj95-release`, interleaved rounds)**:
    - **8 Real-World Apps**: **`0.818×` (−18.2% / 1.22×)** vs upstream CPython (7 apps: `tomli_loads` 0.605×, `mako` 0.637×, `hexiom` 0.734×, `html5lib` 0.867×, `django_template` 0.930×), **`0.853×` (−14.7%)** vs `golden87-release` (beats `golden87` on 7/8 apps), **`0.946×` (−5.4%)** vs Stage 5 (all 8/8 apps faster), **`0.822×` (−17.8%)** vs Track 0; Method JIT alone (`TRACE=off`) is **`0.840×` (−16.0%)** vs upstream CPython.
    - **Full 16 Real-World Apps Baseline** ([results/stage6_16app_baseline/cross_app_2x_amdahl_report.md](results/stage6_16app_baseline/cross_app_2x_amdahl_report.md)): **`0.906×` (1.10× faster)** across all 14 upstream-comparable real-world apps (`0.818×` on 8 core apps, `1.003×` on the other 8 apps), **`0.895×`** vs `golden87` across all 16 apps, and **`0.993×`** Trace `on/off`. Across 10 diverse apps (`perf record`), Method JIT is **19.6%** of cycles vs Trace JIT **3.2%**, and the irreducible C-kernel floor is only **9.9%** (`90.1%` addressable).
    - **29 Canonical Kernels**: **`0.525×` (1.90× faster; `0.623×` / 1.61× excl. `unpack_sequence`)** vs upstream CPython, **`0.597×` (`0.712×` excl. `unpack_sequence`)** vs `golden87`, **`0.938×` (−6.2%)** vs Stage 5 (28 kernels; `raytrace` −13.4%, `deltablue` −12.6%, `richards` −10.8%, `go` −10.3%).
    - **Post-Stage-6 `perf record` (6 real apps)**: All 5 targeted C-call wrapper/predicate symbols eliminated to `0.00%–0.01%`; `Calls` dropped `16.1% → 14.0%` (`mako` `12.4% → 7.0%`); `_PyType_LookupValueAndVersion` −33%, `unicodekeys_lookup_unicode` −12%, `ir_tail_*` −9.5%.
  - **Qualification (`b4b765622bc`)**: **0 JIT warnings**; `forge.py --matrix all` **3,004/3,004 (`751/751` × 4 builds: `release`, `asserts`, `clang`, `clang-asserts`, 0 failures)**.

- **Stage 5 — Unified Emitter, Op Aspects, Anti-Thrash & Empirical Real-World Perf (`16080cb98b3`..`5a609ecdb88`):**
  - **Track 0 (`4b713a11dee`, tag `pyjit-golden-20261205-track0-emitter`)**: Extracted V8-style 3-layer backend (`_PyJitAsm` in `pycore_jit_asm.h`/`jit_asm.c`, pure typed `jit_x64_asm.h`, shared `jit_x64_masm.c` owning all `_PyJitTarget_*` + prologue/epilogue/caller-save, thin `method_x64.c`/`trace_x64.c`); added first-class `mem.Load/Store{8,16,32,64}` & `trace.TplLoad/Store` eliminating `trace.Slot(0)` / negative-offset field-ID spoofing (`TRACE=off` **−7.3%** vs Stage 4).
  - **Track A (`d9afe16b172`, tag `pyjit-golden-20261206-tracka-antithrash`)**: Holistic trace anti-thrash (thrash window `1024→256`, 1-strike severe thrash, header-level sibling deduplication & retirement propagation, residual megamorphic calls) + inline branchless `POLY_ATTR_BLOCK` (`GetAttr.PolyShape`/`PolyInstance`, `GetMethod.PolyMethod`). Won **−2.92%** across 29 kernels (`richards` −23.5%, `go` −18.6%, `deltablue` −11.0%) and **−6.57%** across 6 real apps (`hexiom` −31.2%, `sqlalchemy` −4.1%, `django` −2.6%).
  - **Track 0C (`42fa06f07d6`, tag `pyjit-golden-20261206-track0c-jitir-aspects`)**: Generated table-driven op aspects (`mem_role`, `mem_kind`, `mem_width`, `aspects`) + `_PyJitOp_*` + unified `_PyJitIR_MemAccess(ir, k, &ma)` across 18+ files; renamed shared SSA IR `_PyTraceIR` → `_PyJitIR` (`pycore_jit_*.h`, `_PyJIT_OP_*`); fixed missing `ROP_HANDLER_Jump_Poll` in `method_plan.c`.
  - **Track B1 (`0618b19fb8b`, tag `pyjit-golden-20261206-trackb-traps-mega-attr`)**: Per-unit bounce-free `rejoin_bits` + lowered trap ops (`Build.*`, `Function.Make`, `GetAttr/GetItem.Generic`, `CallEx.*`, `CellStore/Delete`, `Awaitable.Await`) slashing `_PyEval_JitInterpret` exits **42–98%** and `miss` exits **89–96.5%**; 0-byte `_tp_attr_flags` + 32-bit `_tp_prop_bloom` in `PyTypeObject` padding + 128 KiB direct-mapped per-interp L1 megamorphic type cache; immortal ASCII char + fast `_PyRop_EqualStrings` (B1a **−2.37%** + B1b **−3.28%** 8-app wall geomean; `tomli` −11.0%, `sqlalchemy` −8.6%, `django` −4.7% / −17.2% LLC misses).
  - **Track B2 (`5a609ecdb88`, tag `pyjit-golden-20261206-trackb-calls-codesize`)**: Eliminated `__stack_chk_fail` canaries across 10 hot call/binding helpers, streamlined `call_bind_simple`/`_PyRop_PushPolyExact`, lowered Trace-JIT C-call & recursion guards to pure SSA IR (`trace.CStackOk`, `test_trace_c_calls.py`; **`mako` −13.24%**); shared per-unit cold trampolines (`MJ_TRAMP_DRAIN`/`PRESERVE`/`RAISE_WORD` with DWARF CFI), template SCCP + backward liveness, per-block `_PyJitFacts`, and cold-generic pruning cutting Method-JIT code size **−42.2% total (−47.1%/fn)** and keeping all 8/8 apps below the 2 MB cliff (**−5.27% `TRACE=off` / −3.83% `TRACE=on`** 8-app geomean).
  - **Stage 5 Final Benchmarks (CPU 15, `tj95-release`, interleaved rounds)**:
    - **8 Real-World Apps**: **`0.862×` (−13.8%)** vs upstream CPython (`baseline-default`, 7 apps: `tomli_loads` 0.622×, `mako` 0.674×, `hexiom` 0.769×, `html5lib` 0.893×), **`0.899×` (−10.1%)** vs `golden87-release` (all 8 apps), **`0.970×` (−3.0%)** net Trace JIT value (`mako` −16.7%, `hexiom` −4.1%, `tomli_loads` −3.8%, `sympy_expand` −1.5%), and **0.868× (−13.2%)** vs Track 0.
    - **29 Canonical Kernels**: **`0.542×` (1.85× faster; `0.655×` / 1.53× excl. `unpack_sequence`)** vs upstream CPython, **`0.615×` (`0.748×` excl. `unpack_sequence`)** vs `golden87`, **`0.742×` (`0.900×` excl. `unpack_sequence`)** net Trace JIT value; Method JIT alone (`TRACE=off`) is **`0.728×` (1.37×)** vs upstream CPython (28 kernels).
    - **Post-Track-B `perf record` Attribution (6 real apps)**: JIT execution share jumped **+5.0 pp (`17.7% → 22.7%`)** (`sqlalchemy_declarative` `7.7% → 16.0%`, `tomli_loads` `23.6% → 31.8%`, `sympy_expand` `11.7% → 18.3%`); `_PyTypeCache_Lookup*` **−91%**, `_PyRop_DescriptorFastKeywordsCallable` **−85%**, `ir_tail_Return_Empty` **−82%**, `ir_tail_GetAttr_Generic` **−71%**, `_PyRop_RecursionClear` **−59%**, `_PyRop_BuiltinFastCallable` **−53%**.
  - **Qualification (`5a609ecdb88`)**: **0 JIT/call warnings** across GCC release/assert + Clang; architectural grep gates = 0; `test_tools` (`check_value_api`) clean; full 4-build `iris-forge` matrix green (`release` 752/755, `asserts` 752/755, `clang-asserts` 752/755, `clang` 751/755 + 5/5 targeted re-verification after raising `test_code_budget_recovers_after_reclaim` synthetic budget above `<module>` size).

- **Neon Architectural Cleanup Pass (`c5da8500c55`..`61b234ba6e1`, governed by [design/coding-guide.md](design/coding-guide.md)):**
  - **Wave 5A (`c5da8500c55`)**: Fixed EBB `body_gate` diversion bypass, fixed inlined `own.RetireFixed` nodrain (`test_pyvalue_api` 57/57 PASS under `PYTHON_JIT=always` across release/assert/debug), added `_PyMethodJitCompileStatus` (`OK`/`DEFER`/`UNCOMPILABLE`) + live `jit_code_budget`, re-enabled direct dispatch in `Py_DEBUG`, closed `is_vframe(keeper)` holes in `trace_build.h`, moved `x64_cache` into `_PyTraceCodegen`, deleted all 30 `_PyMethodJit_Be*` stubs & 21 `#define` remaps, renamed `M8*` → `MJ*`.
  - **Wave N1 — Target Isolation, Config/Log & `#ifdef` Boundaries (`287832ade33`)**:
    - Extracted `Python/method_x64.c` so `Python/method_codegen.c` is 100% target-agnostic; replaced all generic x64 symbols/patching (`ENDBR64`, `NOP5`, `0xE9`, `rel32`, `r10_*`, `R12`/`R13`) with `_PyJitTarget_*` / `_PyMethodTarget_*` / `_PyTraceTargetCache` / `_PyJitPatchSaved`; eliminated all raw `_PyTraceCodegen_Byte` calls outside `trace_x64_emit.h` (fixing 5 `WROTE()` bypasses); fixed `trace_Return` missing `cfi(RESTORE)`, >4 KiB prologue double-`endbr64`/`TAIL_ARG` overlap, `emit_cases_terminator` `parts[255]` OOB read, and release-build `rel32`/unbound-label/alias truncation; added bounds checks to `_PyJitUnwind`.
    - Consolidated all `-X`/env parsing and process-global config statics into per-interpreter `Python/jit_config.c` (`_PyJitConfig`); upgraded `Python/jit_log.c` with O(1) inline `enabled_mask`, custom format specifiers (`%C`/`%W`/`%R`/`%B`), `JIT_LOG(...)`, and `PyErr`-safe code-name writing (fixing `trace_record.c:write_code` exception clobber); isolated inline `#ifdef`s behind `static inline` no-op stubs.
  - **Wave N2 — Single-Owner Policy, Method Planner, Frame Flags & Pit-of-Success Builders (`09fa3e47309`..`61b234ba6e1`)**:
    - Extracted `Python/trace_policy.c` (explicit `_PyTraceSideState`, explicit `use_heat_gate`/`use_depth_scale`, per-cause unlink accounting, unified budget & abort/`OverflowError` rules, atomic `_PyTrace_UnitTransition`, per-interpreter `test_armed`); fixed `specialize*.c` `_PySpec_FbRecord` ordering before `set_opcode()` (`FB_MONO -> FB_POLY` no longer counts as deopt) and exposed `_PySpec_FbHasMissed`/`_PySpec_FbTriedAdapting`; fixed `jit.c` uncompilable counter inflation & `stale_nongated` reprieve; moved `IR_JIT_EVENT_AT`/`IR_JIT_WARM_AT` policy out of `ceval_macros.h`.
    - Extracted `Python/method_plan.c` (up-front EBB & gate planning eliminating block clobbering, single special-handler table, `_PyIR_ExceptionNext`); replaced `_PyInterpreterFrame.{cold:1,owns_code:1,lltrace:5}` with `uint8_t flags` + `uint8_t lltrace` (deleting all 3 stack-dummy bitfield probes); automated `wc_flush_recipes` on terminators/splits (fixing missing flush in `frame.Unobserved`); unified `_PyMethodJit_BeEmitOp` + table-driven EBB invalidation + `MJFramePhase` + `_PyTraceColdClose.nodrain`; extracted shared `_PyTraceIR_VerifyBlockStruct` (closing all 11 Method JIT verifier gaps and fixing 5 latent rep mismatches) and fixed `FbLoad`/`struct_arg` `!is_vframe` + disjoint sentinel `static_assert`s.
  - **Qualification (`61b234ba6e1`)**: **0 warnings** across `tj95-release`, `tj95-assert`, `tj95-clang`; **7/7 rubric grep gates = 0**; local **20/20 suites (865 tests, incl. `test_tools` & `test_frame`) PASS** (`tj95-assert`, `JIT=on`) + **14/14 suites (556 tests) PASS** (`tj95-clang`, `JIT=always`); full 4-build `iris-forge` matrix green (`release` 750/753, `asserts` 750/753, `clang` 749/753, `clang-asserts` 750/753; all container-only failures `test_c_stack_unwind`/`test_socket`/`test_httplib`/`test_multiprocessing_forkserver.test_misc` verified 100% PASS locally) + `iris-forge` `clang-asserts` `PYTHON_JIT=always` **15/15 PASS**.
  - **29-Benchmark Parity vs Stage 4 (`7d14f5a0a9b`, `tj95-release`)**: **`TRACE=off`: `0.9553x` (−4.47% faster instructions)** (`logging_format` 0.805x, `comprehensions` 0.842x, `xml_etree_generate` 0.892x, `nbody` 0.900x, `json_dumps` 0.907x, `richards` 0.920x, `pickle` 0.925x, `go` 0.936x); **`TRACE=on`: `1.0025x`** (`chaos` 0.977x, `fannkuch` 0.979x, 24 benchmarks within ±0.4%, polymorphic trace-thrash kernels `regex_compile` 1.064x / `richards` 1.031x / `go` 1.029x highlighting Stage 5 Priority #1).

- **Stage 4 (`M8` Direct-Lowering Flat-CFG SSA Method JIT & Stencil Retirement, `7d14f5a0a9b`):**
  - **Wave 4A (`69fef6b240a`)**: `H11A` inline frame slot zeroing loop, `H11B` `.rop` externs split, `H11C` intrusive list & `trace_manager` modularization.
  - **Wave 4B + Hardening (`85833b9aa8c`..`1349dbd6ce1`)**: Flat-CFG SSA method compiler (`Python/method_jit.c`, `Python/method_expand.c`, `Python/method_codegen.c`), DWARF `.eh_frame` CFI, OSR loop-trace handoff, generic miss fallbacks, latent vframe sentinel leak fix (`trace_expand.c`), unconditional verifier keeper check, `-X trace_dump=passes`, `-X method_dump=summary|cfg|ir|all`, and `_PyMethodJit_Verify`.
  - **Wave 4C (`143a0149671`..`ab9e30dbcfd`)**: Straight-line EBB merging & `M8EbbState` CSE, pinned `R12=tstate`/`R13=frame` matching `preserve_none`, direct compiled-to-compiled dispatch & direct `w0` entry fallthrough, out-of-line cold-close save frame, address/test folding & `R10` constant-base cache, inline `PushHead`/`InitImage`/`RetireFixed`/`TakeCallArgs`/`PolyShape`/`PolyMethod`, and depth-2 small-callee inliner (`Python/method_inline.c`).
  - **Wave 4D (`7d14f5a0a9b`)**: Completely deleted copy-and-patch stencils (`Python/jit_stencils.c`, `Python/jit_support.c`, `Include/internal/pycore_jit_{stencils,support}.h`, `Python/generated_jit_stencil_decls.h`, `Tools/jit/stencils.py`, `Lib/test/test_jit_stencils.py`, −4,703 net lines), moved M8 EBB state into `m->zone` with `c_stack_soft_limit` compile deferral.
  - **Qualification (`7d14f5a0a9b`)**: Full 4-build `iris-forge` sweep (`release`, `asserts`, `clang`, `clang-asserts`, `PYTHON_JIT=on`) passed with zero JIT failures across 3,012 suites (`clang` 751/753, `clang-asserts` 751/753, `release` 750/753, `asserts` 750/753; all forge-env/flake tests verified passing locally).
  - **Unified 45-Benchmark Results (`tj95-release`, `TRACE=on`)**: **`0.9405x` (−5.95%)** instructions vs `golden87-release` and **`0.9861x` (−1.39%)** vs Stage 3 copy-and-patch (`0.9575x` / **−4.25%** across the 16 real-world apps: `hexiom` 0.734x, `django_template` 0.814x, `mako` 0.832x, `sympy_expand` 0.876x, `sqlalchemy_declarative` 0.877x; `1.0022x` across 29 kernels: `unpack_sequence` 0.613x, `nbody` 0.704x, `fannkuch` 0.913x, `raytrace` 0.915x). Quiet CPU-15 wall time on 16 apps: **`1.0174x`** vs Stage 3 `cnp` (`dulwich_log` 0.899x, `html5lib` 0.945x, `networkx_k_core` 0.958x, `mako` 0.982x, `tomli_loads` 0.990x / 0.813x vs `golden87`). Hot code size **0.43×–0.88×** of copy-and-patch.
  - **Stage 5 Next Priorities (from Post-Retirement Canvass)**: (P0) Fix `JIT=always` `test_pyvalue_api` finalizer ordering in inlined `RetireFixed`, move `X64ScratchCache` into `_PyTraceCodegen`, prune Wave 4D dead code, fold constant `PyValue_IsInlineInt`, specialize `FloatPower` (`** -1.5`/`0.5` → `sqrtsd`), inline `CellGet`/`PushFrameUnchecked`; (P1) split `method_expand.c`/`method_inline.c`/`trace_x64_lower.c`, replace type-punned memory helpers, unify `_PyMethodJit_Verify`, fix trace polymorphism overhead (`richards`/`deltablue`), inline ASCII string/set loop ops (`tomli_loads`); (P2) M8 cross-block regalloc, unified Trace+M8 optimizer passes, inline `Call.Init`.

What the runtime does:
- Traces see through their own operations: container bodies are visible,
  identity flows through `own.Dup`, and refcounts follow facts.
- Float guards are per operand, NaN is checked only where a double becomes a
  word, and loops are peeled so invariant guards and loads leave them.
- Every leaf is an `extern dialect.Name` with a C prototype checked at build
  time. Traces call externs directly under their own C signatures. Calls
  flush by re-entry class. Assert builds check each extern's declared
  effects at run time.
- The register compiler (`regcfg`), specializer (`specialize`), and `.rop`
  leaves (`Include/internal/pycore_rop_leaves.h`) are modularized into focused
  translation units (`regcfg_{translate,rules,compact,verify}.c`,
  `specialize_{attr,call}.c`), decoupling `trace_ir.c` from `ceval_shared.h`.
- The trace compiler is modularized across `trace_reduce`, `trace_expand`
  (`trace_expand_calls`, `trace_expand_spans`), `trace_state`, `trace_carry`,
  `trace_loop`, and `trace_vframe`; the x86-64 backend is split into
  `trace_x64_emit.h` (encoder), `trace_x64.c` (ABI, moves, calls, stubs), and
  `trace_x64_lower.c` (machine lowerings). Optimizer rules (`lib/rules.rop`)
  and machine lowerings (`lib/machine.rop`, `lib/x64.rop`) are declared and
  generated.
- Core primitives run one bound body in every tier: `len`, `isinstance`,
  `abs`, `min`, `max`, the `math` functions, `list.append`, and `enumerate`
  over a list (with pair reuse in the interpreter and allocation sinking in
  traces).
- **Stage 2 frame contract & calls:**
  - Code-invariant header writes live in `py.Start` (`exec->start`);
    `_PyFrame_Materialize` shares the image writer across C entry, callee
    start, and trace exits.
  - Thread frames borrow `f_executable` from `f_funcobj` (guarded by `cold`
    / `owns_code` on `__code__` assignment), derive `f_builtins` from
    `f_funcobj` (keeping `f_globals` stored), track `depth` per frame with
    a single soft depth limit for recursion and polls, and use a PEP 523
    watcher instead of a per-call test.
  - `py.Return` carries `nlocals`/`nconst` immediates (`own.RetireFixed`);
    `Call.Exact`, `Call.BoundExact` and `Return.Empty` are emitted per site
    (no longer outlined).
  - `Call.Init` runs without the cleanup shim (using `Completion.Call`),
    `Add.PyMethod`/`Binary.PyMethod` are exact inlinable calls, and logged
    generic calls inline or run opaquely (call aborts across the 29 kernels:
    183 → 0).
  - **Virtual inlined frames:** inlined callees stay virtual in traces and
    materialize outermost first only at declared escapes (`PYTHON`, `FRAME`,
    `DRAINS`) or exits, with hoisted room/depth guards and verifier
    invariants I1–I4.
- **Stage 3 Wave 3A (dicts/shapes, polymorphic calls & spans) + abstraction cleanup:**
  - Borrowed-hit `GetItem.Dict` (`_PyDict_TryGetFastBorrow`: non-reentering
    exact `str` + inline `int` dict probe, combined & split, zero
    `trace.Flush`/`obj.Subscript` on hit).
  - `GetAttr.PolyInstance` multi-shape/multi-type specialization and settled
    `AttrWrite.Instance` / `AttrWrite.Hint` trace lowering (9 + 3 → 0 refused).
  - 4-way `Call.PolyExact` polymorphic exact/bound-method inline cache (with
    proven-alternation promotion and inlined leaf helpers), settled
    `MaterializeKwargs.Pending`, and residual trace support for `CallEx.*`,
    `GetAttr.Property`, and `GetItem.Getitem`.
  - First-class `Span<O>` trace-op lowering (`obj.BuildList`, `obj.BuildMap`,
    `obj.BuildSet`, `obj.JoinText`, `obj.SliceFromParts` lowered directly in
    `rop_trace_ops.py` with gathered `trace.Slot` buffers — zero shadow
    externs, `PyDict_Type`/`PySet_Type` exactness preserved).
  - Unified `_PyFbPoly` allocation and dead `tp_version_tag` pruning across
    `PolyShape`, `PolyInstance`, `PolyMethod`, and `Call.PolyExact`, driven by
    the `.rop` `poly` arm modifier (`_PyRop_Arms[].poly`), `binds_args`
    metadata on `-> NewFrame` externs (`_PyTraceOpInfo.binds_args`),
    `_PyThreadState_HasFrameSpace(tstate, nslots)`, and `elided_walk_stop()`
    in `trace_verify.c`.
- **Stage 3 Wave 3B (inlined side traces, direct side-exit linking, refusal elimination & optimizer passes):**
  - `P8B`: linked side-trace jumps (`info->link != NULL`) and side-recording
    starts are excluded from `_PyTrace_TreeExit` thrash accounting; exits
    inside depth ≥ 1 inlined callees (`info->nframes > 1`) arm, record,
    compile, and verify with per-frame `kinds[]` and pre-existing entry frame
    chains; direct x86-64 side-exit linking (`_PyTraceTarget_LinkExit` /
    `_PyTraceTarget_UnlinkExit`) patches a 5-byte NOP at non-kernel exit stubs
    to a compact direct trampoline storing dirty homes inline and jumping
    directly to `side->entry` without calling `_PyTrace_Exit`.
  - `R8`: shared unowned-destination home publishing in `trace_expand_spans.c`
    clears all `Build.Map` unowned-dst refusals; `extern call.ResidualBinary`
    (`_PyRop_ResidualBinary`) routes adapted/mega `Binary.Generic`,
    `Add.Generic`, `GetAttr.Generic`, and untraceable `GetAttr.*` to
    `RESIDUAL_OP_BLOCK` (while letting unadapted `Add/Binary.Generic` specialize
    to `PyMethod` for inlining); new trace optimizer passes cover `None`/const/
    exact-type facts (`trace_facts.c`), algebraic identities & multi-case CSE
    (`trace_fold.c`), exact static `Object.type` load folding (`trace_mem.c`),
    `skip_home_keepers` + `borrow_holds` + `cancel_uncounted_dup` (`trace_rc.c`),
    and `elide_sunk_guards` (`trace_sink.c`).
- **Stage 3 Wave 3C (sub-page allocator, trace-tree budgets, observability & `BranchTruth.Keep*`):**
  - `M9`: W^X-preserving sub-page executable slab allocator in `Python/jit_memory.c`
    (16-byte aligned blocks < 4 KiB packed into shared `JitSlab` pages with
    out-of-band metadata, per-granule `unsealed_bits` RW/RX tracking, and page
    reclamation; cuts executable pages −31.8% on `hexiom`, −12.9% on
    `sqlalchemy_declarative`, −12.0% on `docutils` — also clears Stage 4 Blocker #1).
  - `T9O9`: principled trace-tree & cache policy (`_PyTRACE_T_SIDE = 40`,
    `_PyTRACE_MAX_SIDES = 24`, `_PyTRACE_MAX_SIDE_DEPTH = 4`, 128 KiB per-tree
    and 2 MiB global trace code budgets overridable via `PYTHON_TRACE_CODE_BUDGET`,
    peeled-prefix loop-header exit suppression, exit-rate heat gating, accurate
    post-peel iteration counting, and `window_exits` reset on side installation);
    observability via `-X jit_perf_map` / `PYTHON_JIT_PERF_MAP=1` (fixing the
    `-X perf` tracing blackout with `py::trace:root:` / `py::trace:side:` names),
    `_testinternalcapi.trace_summary()`, and `-X trace_dump=summary`.
  - `B9`: keep-mode `BranchTruth.Keep{Bool,Int,Float,List,None,Str,Plain,Slot}`
    specialization in `truth.rop` (unlocking `richards`'s `and`/`or` boolean
    guards: `BranchTruth.Generic` 12 → 0, **−17.43%** on `richards` with 1.61M
    linked exits!) and logged-type false-path `builtins.Isinstance` settlement
    in `trace_expand.c`/`trace_reduce.c` (clearing all 8 `BranchTruth.Bool`
    edge-mismatch refused loops!).
  - `test_rop_generator.py` tightened 6.47× (295.3s → 43.8s assert / 28.7s
    release, 188/188 tests preserved).
- **Stage 3 Wave 3D (single-ended frames & O(1) trace lifecycle / `M8` dispatch seam):**
  - `F8A` (`5ebc06f5c0c`, net deletion +316/−340 across 38 files): converted
    `_PyStackChunk` and `_PyInterpreterFrame` to a single-ended
    `[header | slots[]]` layout, removing `frame->base` everywhere (header
    96 → 88 bytes, `Frame.slots` now `Inline<Array<V>>` in `layouts.rop`,
    eliminating `frame->base` reloads in interpreter, stencils, flushes, and
    exits).
  - `T10` (`bb75f11ae60`): replaced all O(N) `for_each_entry()` scans with
    intrusive per-`_PyCodeExec` `trace_entries` chains + `mgr->active_roots`
    list, added cold-tree eviction (`trees_evicted`) under
    `PYTHON_TRACE_CODE_BUDGET`, and added the tier-agnostic
    `_PyCodeExec.compiled_entry` / `_PyJitTier` seam synced across `jit.c`.
- **Stage 3 Wave 3E (`M8` backend decoupling, stack-probe prologue, compact exits & cleanup):**
  - `M8-Prep` (`d80186282c4`): decoupled `trace_x64_lower.c` from linear-trace
    `c->facts`/`trace_Guard` assumptions (`has_facts`, `linear_fuse`,
    `fuse_want`, `_PyTraceCodegen_Lower`, `_PyTraceTarget_BranchCond`) with
    bit-identical linear trace codegen; raised `MAX_FRAME` from 4 KiB to
    64 KiB via a 3-regime 4 KiB stack-probe prologue with exact DWARF CFI
    unwinding; compacted & deduplicated `_PyTraceExitHome[]`/`frames[]`/
    `releases[]` slices (`-18%` live traced heap on multi-branch loops,
    `-32%` to `-46%` on 40-exit traces).
  - `C10` (`50658c6e0e2`) + `check_borrow` fix (`05a77b4926a`): unrolled
    `call_native_gather` & `call_release_pass` with direct `n == 0`/`n == 1`
    fast paths in `pycore_rop_leaves.h`/`ceval_call.h`, fixed
    `MaterializeKwargs.Pending` inlined bound-slot promotion and `Binary.Int`
    `arith.IntAdmits` op filtering (`chaos` 7/0), allowed borrows proven
    uncounted before an overwriting write in `trace_verify.c::check_borrow`
    (unlocking `json_dumps` 1/0, **−7.08%**), and swept dead helpers/comments.
- `PYTHON_TRACE` is on by default.

The census over the 29 kernels (`T/bench/stage3-final/`): **117 compiled / 15
refused loops** (376 compiled / 51 refused logs, down to **4 refusal causes**
from 45 refused loops on `frames96`; call aborts remain 0). Full **753-module**
suites pass across all 4 builds — remote Clang release (`20261205-035805-10a5ae1d`),
remote Clang asserts (`20261205-040144-0e06a993`), prebuilt GCC release
(`20261205-040356-41cd6ea6`), and prebuilt GCC assert (`20261205-040509-303cd8fa`)
with `PYTHON_JIT=on` (`iris-forge --workers 32` + local runs for
container/srcdir-excluded tests).

Steady-state 29-kernel instruction counts (`05a77b4926a`, `T/bench/stage3-final/`):
- vs Wave 3C (`5eb469e9324`): **−1.53% geomean** tracing off (`0.9121x` vs
  `golden87`, led by `nbody` −6.26%, `spectral_norm` −4.61%, `generators` −2.94%,
  `richards` −2.88%, `chaos` −2.63%, `float` −2.52%) and **−0.62% geomean**
  tracing on (`0.7889x` vs `golden87`, led by `json_dumps` **−7.08%**,
  `generators` −2.93%, `chaos` −2.72%, `deltablue` −2.39%, `nqueens` −2.01%,
  `go` −1.98%, `richards` −1.84% to `0.7011x`, `deepcopy_memo` −1.84%).
- vs frozen `frames96` (`62833e39b71`): **−1.80% geomean** tracing off
  (`0.9820x`), **−2.97% geomean** tracing on (`0.9703x`).
- vs frozen `golden87` (`684a98eb30e`, JIT off): **`0.9121x`** tracing off
  (**−8.79%**, derived ~`0.799x` upstream) and **`0.7889x`** tracing on
  (**−21.11%**, derived **~`0.691x` upstream CPython**).

16 real-world pyperformance apps CPU-15 timing (`T/ho/out/stage3-final.md`, 2
interleaved rounds vs `golden87-release`, 2026-12-04; unified 45-benchmark
target suite):
- `PYTHON_JIT=off` vs `golden87-release`: `1.023x` geomean (~2% binary
  placement swing vs Wave 3C's `1.000x`, while deterministic `instr29` dropped
  −1.53%).
- `PYTHON_JIT=on` vs `golden87-release` clean baseline (`off`): **`1.066x`
  geomean** (`1.070x` vs clean `g87` round 2; down from `1.113x` Wave 3B,
  `1.143x` `frames96`, `1.171x` `e95g`):
  - Faster than `golden87`: `tomli_loads` **`0.841x`**, `mako` **`0.893x`**,
    `pyflate` **`0.922x`**, `networkx_k_core` **`0.943x`**; at parity:
    `bpe_tokeniser` `1.004x`, `pprint_pformat` `1.009x`, `django_template`
    `1.028x`, `sqlglot_optimize` `1.050x`.
  - Remaining `+6.6%` gap is cleanly isolated to copy-and-patch codegen on flat
    loopless OOP apps (`dulwich_log` `1.334x`, `argparse_many_optionals`
    `1.302x`, `hexiom` `1.202x`, `html5lib` `1.179x`, `sympy_expand` `1.163x`,
    `sqlalchemy_declarative` `1.149x`, `docutils` `1.102x`) — directly
    addressed by Stage 4 (`M8`).

Readouts: loom artifacts `tj95-stage3-readout`, `tj96-stage1-readout`, and
`tj96-stage2-readout`.

## Timing

**Control: golden87**, `684a98eb30e` (tag `pyjit-golden-20261123-contract87`),
run with its JIT off. It ran 0.876 of upstream's time on the timed all-29
geomean (2026-11-23). Upstream has not been timed since.

Timed all-29, two rounds, CPU 15, geomean of per-kernel time over golden87
with its JIT off (below 1 is faster). Source: `tj95/bench/j96s2-62833e39b71.table.md`,
2026-12-03, with the frozen struct96 build (`412063ffe16`) timed in the same
session.

| Runtime | Interpreter | Default mode | Interpreter over upstream | Default mode over upstream |
| --- | --- | --- | --- | --- |
| golden87 | 1.000 | | 0.876 (measured) | |
| docs95 (`cc56133d72a`) | 1.000 | 0.909 | 0.876 (derived) | 0.796 (derived) |
| struct96 (`412063ffe16`) | 1.013 | 0.886 | 0.887 (derived) | 0.776 (derived) |
| frames96 / clean96 (`62833e39b71` / `9ebeff21273`) | 0.962 | 0.835 | 0.843 (derived) | 0.731 (derived) |

A derived figure is the golden87 ratio times 0.876. It carries the error of two
sessions.

Kernels where tracing pays or the runtime moves most, frames96 over golden87
(interpreter / default mode) and vs struct96 in the same session:

| Kernel | Interpreter | Default mode | Default over struct96 |
| --- | --- | --- | --- |
| spectral_norm | 0.949 | 0.129 | 0.393 |
| nbody | 0.747 | 0.249 | 0.856 |
| float | 0.864 | 0.462 | 0.806 |
| logging_silent | 0.837 | 0.549 | 0.774 |
| deepcopy_memo | 0.913 | 0.836 | 0.939 |
| generators | 0.858 | 0.859 | 1.003 |
| raytrace | 0.857 | 0.863 | 0.922 |
| go | 0.928 | 0.905 | 1.015 |
| xml_etree_iterparse | 1.002 | 0.933 | 0.898 |
| chaos | 0.962 | 0.948 | 0.963 |
| richards | 0.914 | 0.954 | 1.032 |
| deltablue | 0.818 | 0.962 | 1.053 |

Against struct96 in the same session, frames96 runs **0.949** in interpreter
mode and **0.942** in default mode (spectral_norm 0.393 — 2.54x faster,
logging_silent 0.774, float 0.806, nbody 0.856, raytrace 0.922). On the 8 hot
kernels in default mode, instruction counts drop 62.5% on spectral_norm,
22.6% on float, 8.9% on raytrace, 5.2% on chaos, 3.5% on go, and 2.1% on
richards; with tracing off, spectral_norm drops 17.2% (curing the struct96
enumerate-pair regression).

Timing is recorded and never gates a change. The harness is noisy at about 4%
per kernel; a kernel it flags counts only after a direct 9-run median agrees.
When instruction counts are equal and the micro-op cache misses move, test code
placement (relink with padding) before blaming code.

## Known gaps

- **Broad 16-app gap vs 2× target (`0.906×` vs upstream; 6/14 apps still slower than upstream CPython)**:
  - **99.1% of Python calls are not inlined** (`23 / 2,644` sites across 6 apps) because `method_inline.c` cannot lazily materialize virtual callee frames on side effects/exceptions, paying scalar zeroing loops (`PushFrameUnchecked`) and NULL-scanning loops (`RetireFixed`).
  - **No Tier-2 CFG optimizer in Method JIT**: `GlobalRead` emits ~35 insns / ~150 B of dict-version pointer chasing, `24.8%` of JIT-M cycles shuffle frame slots/spills (with hundreds of duplicate zero stores), `8.4%` is unelided inline RC, eager `instr_ptr` stores bloat hot code to `35–65 KB`/fn (`docutils` 4.5 MB), causing 4×–22× worse iTLB MPKI and lower IPC on 7/7 apps.
  - **Object alloc/dealloc/GC churn (`15.5%`)**, **avoidable container/VM helpers (`17.6%`)**, and **megamorphic attr (`7.0%`)** (`generic_getattr_value` is #1 non-JIT symbol and still carries a stack canary).
- **Stage 6 static lint baseline (`python3 pyjit/tools/lint_static.py`)**: 61 mechanical hits (`pj-raw-x64-outside-asm=0`, `pj-target-leak=0`, `pj-consumer-policy-in-shared=11`, `pj-missing-fast-path-debug-parity=2`, `pj-rop-init-drift=7`, `pj-overloaded-function=12`, `pj-shotgun-op-enum=29`). Tracked for Phase 2 cleanup passes against [lint/catalog.yaml](lint/catalog.yaml).
- **Minor trace-linking follow-ups**: `trace.Link` still jumps to peeled
  `root->entry` instead of a steady-state post-peel entry, and virtual-frame
  side exits (`info->frames[i].exec != NULL`) don't fast-link yet.
- Remaining 4 refusal causes in the 29-kernel Stage 3 Final census (15 refused
  loops): loops in inlined callees (15 loops), `SuperMethodExplicit.Builtin`
  `own.RetireSources` (2), `Add.Generic` (2), `GetItem.Generic` (2).
- Pre-existing `PYTHON_TRACE=exits` side-trace refcount leak on
  `Call.DescriptorFast_TT` (backlog #803).
- The ten rows with more than six arguments are callable, but no loop compiles
  because of them (backlog #802).
- Peeling makes root traces 1.8 times larger.
- First-call lowering costs startup time; this is accepted.
- Extension ports wait until the API settles.

## Next steps

Stage 6 (`b4b765622bc`, `3,004/3,004` forge green) is complete. **Stage 7+
targets `0.50×` (`2.00×` faster than upstream CPython) across the full 16-app
real-world suite** (from `0.906×` / 14 comparable apps; irreducible C-kernel
floor `9.9%`, `90.1%` addressable — full Amdahl breakdown archived in
[results/stage6_16app_baseline/cross_app_2x_amdahl_report.md](results/stage6_16app_baseline/cross_app_2x_amdahl_report.md)).

### The 6 General Levers (Stage 7+)

1. **Optimizing Tier-2 Method JIT (CFG SSA + Code Size, `−9.5%`)**:
   dict-watchpoint baked `GlobalRead` (35 insns → 1 `movabs`), baked `_PyFb*`
   immediates with deopt, cross-block regalloc & borrowed-RC elision, cold
   PC→word side-table `instr_ptr`, dead zero-store DCE, and hot/cold arena
   splitting to recover L1i/iTLB IPC.
2. **Real Method-JIT Inlining & Zero-Overhead Call/Frame ABI (`−8.8%`)**:
   side-effect-capable inliner with lazy `vframe` materialization (`0.9%` →
   `40%+` of PyCalls, including `PolyExact`/`Call.Init`/defaults), live-slot /
   SIMD frame init & retire killing scalar zero/NULL loops, and native
   generator yield/resume lowering (`ir_tail_*` `4.76%` → `<1%`).
3. **Inline Containers, Dict/Set, Strings & O(1) `isinstance` (`−7.6%`)**:
   inline exact-`str`/`int` dict probe, HotSpot/V8 primary-supers O(1)
   `isinstance` display, inline ASCII str / 128-bit bitmap-set / list / deque
   ops, and shape-typed container specialization.
4. **Allocation Sinking, Lazy GC-Track & Fast Alloc/Dealloc (`−6.4%`)**:
   escape analysis + scalar replacement for short-lived tuples/iters/methods/
   lists (unlocked by Lever 2 inlining), skip GC-track/untrack on atomic-element
   tuples/lists (`−1.11%` + fewer GC cycles), inline bump/freelist fast path,
   and leaf `py_dealloc` skipping C-stack margin/trashcan checks.
5. **Inline Megamorphic Attr + Shape/Property Specialization (`−4.2%`)**:
   inline L1 megamorphic cache probe in JIT IR (no C call, no stack canary, no
   vframe flush), shape-based inline instance storage + `_PyShape.uncounted_mask`
   zero-RC numeric fields, and inline `type_getattro` / `@property`.
6. **Two-Tier Compilation Hygiene (`−3.2%`)**:
   compact Tier-1 baseline + profile-guided Tier-2 CFG optimizer only on top hot
   call trees (eliminating multi-MB bloat and Trace-JIT thrash on `docutils` /
   `argparse`).

### Execution Cadence & Policies

- **Recurring 4-phase improvement loop**: `reflect & analyze → cleanup →
  speedup → commit`, using [lint/catalog.yaml](lint/catalog.yaml) and
  [tools/lint_static.py](tools/lint_static.py) on every cycle.
- **Explicitly skipped right now**: introducing a separate **LIR** tier and
  **inline short strings** (stay focused on the 6 general levers above).
- **Local-only golden tagging**: during the autonomous grind, advance
  `pyjit/golden` locally only (`git branch -f pyjit/golden HEAD` + local
  `git tag pyjit-golden-DATE-NAME`); do **not** run `promote.py` or `git push`
  until re-enabled.

Deferred by decision: separate LIR tier, inline short strings, `F8B` forced
contiguous call windows in `regcfg`, F7 step 7 (`frame->resume` live code
addresses), extension ports (until the API settles), and interpreter
placement-driven timing outliers.
