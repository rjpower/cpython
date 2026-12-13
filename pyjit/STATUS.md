# Project status

Single source of truth for the selected golden, benchmark progression, known gaps, and next steps.

## Live state

- **Selected golden**: `pyjit/tj95` and local `pyjit/golden` at **`4204c00f8df`** (2026-12-13),
  tag `pyjit-golden-20261212-iter18` (**Iter 18A** [`f121ce891f9`]: stratified 3-bit `JIT-M` heap
  effects + `MJ_DOM_MAX_TRACKED 8 → 16` + selective frame-slot zeroing + 64B `_PyRegOp` & fused
  `prepare_words`; **Iter 18B** [`6d28c99e83a`]: unified `_PyGC_ValueMayBeTracked`/`_PyGC_MaintainTracking`
  + `_PyGC_BITS_UNCOUNTED` fixing all 5 phantom `generations[0].count` drift sites + O(1)
  untracked-source list-slice skip + primitive `tuple` untracking + 1-bit
  `_Py_TPATTR_PLAIN_INSTANCECHECK` + zero-throwaway-tuple `type_call_value` + `TryInlineSuperLookup`
  `mutation_depth == 0` guard; **Iter 18C** [`6c31a1955f0`]: unlocked `Call.Bound1`/`Bound2`/
  `Bound2_TT`/`BoundMethod2` across `_PyTrace_BoundTemplates[]` in `JIT-M`, single-branch rejoining
  `cold_call` + declarative `restartable` `.rop` aspect, and `DictIter`/`DictKeys`/`DictKeyEntry`/
  `Set`/`CodeExec`/`Type` additions to `layouts.rop`; local-only policy: advance `pyjit/golden` and
  tag locally — do not run `promote.py` or `git push`).
- **Validation**: `4204c00f8df` verified across `tj95-assert` (`PYTHONMALLOC=debug`), `tj95-release`,
  `tj95-clang`, and fresh **Clang 21 + ThinLTO + PGO** `tj95-pgo-prefix`: **36/36** merged core/JIT/
  trace/ROP/C-API/GC suites (**2,722 tests** PASS, `Ports ABI + GC OK`), `check_header_deps.py`
  exit 0, `lint_static.py --strict == 0` across **all 22 rules**.
- **Iter 18 Broad 16-App + Zephyr `perf` Records (`4204c00f8df`, quiet CPU 15)**:
  - **Full 16-App Suite (14 baseline-comparable, Clang 21 ThinLTO+PGO, `TRACE=on`)**: **`0.5624×`**
    (**`1.78×` faster than CPython**, new all-time record, `14/14` beat CPython, `on/off = 0.9935×`):
    - **Core 8**: **`0.5185×`** (`1.93×` faster — `3.6%` from `0.500×`).
    - **Other 8**: **`0.6100×`** (`−1.35%` bn; `pyflate −8.7%` [`0.506×`], `bpe −2.6%` [`0.630×`],
      `sqlglot −2.0%` / `−5.7%` steady-state [`_PyType_HasPlainInstanceCheck 1.85% → 0.00%`]).
  - **GCC `tj95-release` (`TRACE=on`) — new records across every slice**: ALL 16 **`0.6363×`**
    (smashed `<0.640×`, `−1.08%` bn), Core 8 **`0.5809×`** (`−1.43%` bn; `mako −6.4%` [`0.373×`]),
    Other 8 **`0.6970×`** (broke `<0.700×`), 6-App **`0.6710×`** (`−1.57%` bn).
  - **Key verified counter drops**: `bpe_tokeniser` Gen-0 collections **`8,464 → 7` (`−99.92%`,
    `224.8 → 0.93 ms`)**, `deduce_unreachable_vec` broke **`<1.0%` (`0.97%`)**, `assemble_words
    −34%`, `_PyRegCfg_Compact −31%`, frontend `LowerCode+Translate+Compact+assemble` **`−15.7%`**,
    `chameleon::render()` `movupd` zeroing loop **100% gone**.
  - **Real-world rollout (`marin` ecosystem + 81 verified wheels in [ports/](ports/README.md))**:
    - **81/81 wheels verified** (`60` native [+14 Wave 2C incl. `matplotlib`, `pyzmq`, `resiliparse`,
      `soxr` with new shared `nanobind` patch, `optree`, `dm-tree`, `uvloop`, `numexpr`], `8`
      ELF-verified Tier 0, `13` pure-Python; rebuilt `pyarrow` on fixed Cython patch & fixed
      `msgspec.Struct` `_Py_T_VALUE_EX` slot crash).
    - **10,458 Marin unit tests PASSED across 19 subpackages** under `PYTHON_JIT=on PYTHON_TRACE=on`
      with **0 segfaults and 0 PyJIT runtime bugs** (13 subpackages 100% PASS on all collected tests).
    - **Cold import (median of 5, `tj95-pgo-prefix`)**: `import zephyr` **`21.77 ms`**; 4-stack
      **`272.80 ms`**; `argparse_many_optionals` **`0.61 ms`** (`0.881×` vs CPython).
    - **Zephyr Shuffle (`ports-zephyr-pgo-venv`, CPU 15)**: **`8×50k` `5.75 s` med (`5.68 s` best)**
      — new record (**`1.31×`** faster than CPy 3.12 `7.55 s`); `4×50k` **`2.98 s` med (`2.95 s` best)**
      (**`1.26×`** vs CPy 3.12 `3.75 s`); auto GC across the entire 200k-item shuffle fell to **1
      Gen-0 (`0.33 ms`) + 0 Gen-1 + 0 auto Gen-2**!
- **Full Iter 13 archive**: [results/iter13_16app_eval/README.md](results/iter13_16app_eval/README.md)
  (quiet CPU 15 in `bench.slice`, interleaved rounds, `perf stat`/`perf record`, live JIT-M asm).

### Headline Iter 13 numbers (`6145b941815`, quiet CPU 15)

- **16-app real-world suite (`TRACE=on`)**: **`0.6503×`** (`1.54×` faster vs upstream base across
  14 comparable apps; **−1.81% base-norm / −1.18% raw** vs post-hotfix Iter 12 `0.6623×`;
  **−28.2%** vs Stage 6).
  - **Core 8 (broke `0.60×`!)**: **`0.5917×`** (`1.69×` faster; `tomli_loads` `0.382×`, `mako`
    `0.418×`, `hexiom` `0.554×` [`on/off 0.997×`], `django_template` `0.634×`, `html5lib` `0.655×`,
    `dulwich_log` `0.793×`, `sympy_expand` `0.870×`; **`on/off = 0.9863×`**).
  - **Other 8**: **`0.7147×`** (`pprint_pformat` `0.505×`, `pyflate` `0.543×`, `sqlglot_optimize`
    `0.673×` [`off` `0.640×`], `chameleon` `0.706×`, `bpe_tokeniser` `0.822×`, `docutils` `0.857×`
    [`on/off 0.977×`], `argparse` `1.026×` [`on/off 0.977×`]; `on/off = 1.0002×`).
- **vs `golden87` (`684a98eb30e`, JIT off)**: **`0.6657×`** across all 16 apps (**16/16 beat
  `golden87`**; Core 8 `0.6447×`, Other 8 `0.6873×`).
- **Trace JIT net value**: `TRACE=on` (`0.6503×`) beats `TRACE=off` (`0.6566×`) across **11/16**
  apps (**`on/off = 0.9932×`**; Core 8 **`0.9863×`**).
- **29 canonical kernels (`TRACE=on`)**: **`0.4342×`** (`2.30×` faster vs upstream; **−1.81% bn /
  −2.10% raw** vs Iter 12 `0.4421×`; `I13/G87 = 0.4928×` broke `0.50×`!). 28 excl. `unpack_sequence`:
  **`0.5119×`** (`1.95×`, `on/off = 0.920×`).
- **Distance to `0.50×` (`2.00×` speed)**: **−23.1%** wall time remaining (irreducible C-kernel
  floor `9.44%`, `90.6%` addressable; eliminating `~25.5%` of addressable cycles hits `0.50×`).

## Stage 6 → Iteration 13 progression

Geomean wall time vs upstream CPython (14 base-comparable apps; all 16 apps vs `golden87`; lower is
faster). Earlier stage milestones live in [ROADMAP.md](ROADMAP.md) and `pyjit-golden-*` tags.

| Milestone | SHA | 16-App | Core 8 | Other 8 | vs G87 | 29-Kernel | Lint |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Stage 6 | `b4b765622bc` | 0.906× | 0.818× | 1.003× | 0.895× | 0.525× | 61 |
| Iter 1 | `7ccbe7f3868` | 0.864× | 0.785× | 0.952× | 0.858× | 0.511× | 36 |
| Iter 2 | `737b5c82e7d` | 0.834× | 0.764× | 0.911× | 0.829× | 0.516× | 11 |
| Iter 3 | `8181b7b66f6` | 0.806× | 0.743× | 0.875× | 0.807× | 0.495× | 0 |
| Iter 4 | `282245fc07b` | 0.776× | 0.714× | 0.844× | 0.784× | 0.480× | 0 |
| Iter 5 | `8bec85b9eb5` | 0.761× | 0.689× | 0.841× | 0.755× | 0.480× | 0 |
| Iter 6 | `a1598f9c803` | 0.7505× | 0.686× | 0.821× | 0.763× | 0.474× | 0 |
| Iter 7 | `8887ec8c485` | 0.7469× | 0.676× | 0.825× | 0.7587× | 0.483× | 0 |
| Iter 8 | `d60c27dac36` | 0.7442× | 0.686× | 0.807× | 0.7533× | 0.4686× | 0 |
| Iter 9 | `dcf06dc5930` | 0.6970× | 0.6322× | 0.7685× | 0.7020× | 0.4628× | 0 |
| Iter 10 | `abfbc695afd` | 0.6865× | 0.6215× | 0.7583× | 0.7029× | 0.4506× | 0 |
| Iter 11 | `5cb9af433b8` | 0.6712× | 0.6141× | 0.7336× | 0.6850× | 0.4524× | 0 |
| Iter 12 | `4f64114eda0` | 0.6623× | 0.6077× | 0.7217× | 0.6723× | 0.4421× | 0 |
| **Iter 13** | **`6145b941815`** | **0.6503×** | **0.5917×** | **0.7147×** | **0.6657×** | **0.4342×** | **0** |
| **Iter 16 (GCC)** | **`ac8576e8455`** | **0.6501×** | **0.5982×** | **0.7064×** | — | — | **0 (15 rules)** |
| **Iter 16 (Clang PGO)** | **`ac8576e8455`** | **0.5704×** | **0.5212×** | **0.6242×** | — | — | **0 (15 rules)** |
| **Iter 17 (GCC)** | **`a97d6af3fae`** | **0.6433×** | **0.5893×** | **0.7022×** | — | — | **0 (18 rules)** |
| **Iter 17 (Clang PGO)** | **`a97d6af3fae`** | **0.5657×** | **0.5175×** | **0.6183×** | — | — | **0 (18 rules)** |
| **Iter 18 (GCC)** | **`4204c00f8df`** | **0.6363×** | **0.5809×** | **0.6970×** | — | — | **0 (22 rules)** |
| **Iter 18 (Clang PGO)** | **`4204c00f8df`** | **0.5624×** | **0.5185×** | **0.6100×** | — | — | **0 (22 rules)** |

## Iter 13 highlights & 10-app cycle buckets

- **Track 13A (Shared `jit_x64_masm` direct close + `JIT-T` wiring, small-generator freelist,
  real-world PEA-2/3, `verify.c` P2-5)**: PEA sunk sites **doubled (`22 → 44`, +100%)**, `JIT-T`
  code bytes shrank −32% to −80%, `unicode_dealloc` −40%, `_Py_Dealloc` −15%, `mi_heap_malloc`
  −16%, `coroutines` `Mem/GC` −75% & wall **−17.08% (`0.591×`)**, `chaos` **−3.34% (`0.420×`)**.
- **Track 13B (Lean inline `frame.Allocate`, `_PyDictIterObject`, unboxed `ForIter` fusion,
  `deque.append` fast path)**: `_PyThreadState_PushFrameUnchecked` **−97% (`2.07% → 0.00%` on
  `pprint`)**, `JIT-M` `c_helper_call` −37%, `frame_header_rw` −36%.
- **Track 13C (Zero-frame leaf `_PyType_LookupValueAndVersion`, wider `FB_POLY` Attr/Class PIC +
  custom metaclasses)**: verified 32-insn zero-frame Way-0 leaf (0 `memmove@plt`), `_PyValue_GetAttr`
  −21%, `JIT-M` guards hit all-time low `32.12%`.
- **Track 13D (`fast_entry` restoration on refused/blacklisted loops, aligned short-trip prefilter,
  compile-time diet)**: live-patched `call rel32` sites **+10.4% (`566 → 625`)**, `hexiom` **−10.2%**
  (`on/off 1.107× → 0.997×`), `pprint` **−3.0%** (`0.505×`), `docutils` **−1.2%** (`on/off 0.977×`),
  `argparse` **−2.5%** (`on/off 0.977×`), `_PyMethodOpt_DomBuild` −33%, 13/13 runs retired fewer
  instructions.

10-app mean `perf record -F 997 -e cycles:u` (`TRACE=on`; full tables in
[results/iter13_16app_eval/README.md](results/iter13_16app_eval/README.md)):

| `JIT-M` | `JIT-T` | `Calls` | `Attr` | `Cont/Op` (Irred. / Avoid.) | `Mem/GC` | `Compile` | `Other` |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **21.76%** | **4.13%** | **12.59%** | **4.74%** | **25.12%** *(9.44% / 15.68%)* | **10.17%** | **7.57%** | **13.89%** |

*(Total JIT all-time high `25.89%`; `Mem/GC` all-time low `10.17%` + GC `0.82%` = `10.99%`.)*

## Known gaps

- **Resolved in Iter 14 (`44bced78ad1` → `fd1b689144f`)**:
  - Unified pass pipeline metadata (`Python/jit/core/api/jit_pipeline.h`, `method/passes/pass.c`,
    normalized `_PyMethodPass_*` naming), relocated shared simplifier/facts to `Python/jit/ir/` +
    pure-IR `generated_jit_patterns.c.h`, and declarative `intrinsics.def` + `_PyJitEmitSink`.
  - Inline `math.floor`/`ceil`/`int(float)` (`roundsd`+`cvttsd2si`+`int51` guard) + wide `str_u16`/`str_u32`
    dict probes; 64 KiB 3-way SoA single-line L1 type cache + zero-frame leaf `_PyObject_GenericGetAttrValue`;
    inline 1..4-tuple freelist/mi_heap pop + GC young-gen untrack; shared `JIT-T` `deque.append`
    (`mako` broke `0.40×` at **`0.395×`**, `on/off 0.838×`), `list.pop()`, `dict.get()` (branchless
    `DKIX_EMPTY`, curing `networkx_k_core` `on/off 1.032× → 0.996×`), and `str.startswith`/`endswith`
    (curing `django_template` `on/off 1.026× → 0.998×`).
- **Resolved in Iter 15 (`9c9fb0e1d94` → `68aac2e0fb1`)**:
  - **Hydrogen #15**: `BUILTIN_FAST` resolved from immutable `builtins_copy`, per-interpreter
    `jit_intrinsics`, `_PyOnceFlag`-cached SSE4.1 CPUID gating + SSE2 fallback, zero ROP/header
    warnings, unified `str` affix & set ASCII-bitmap emitters, split `special_{attr,intrinsics,calls}.c`
    and `special_{alloc,containers}.c`, plus 2 new zero-FP static lint rules (`11/11` = `0`).
  - **Iter 15A/B/C**: Eliminated `_mi_gc_visit_page` free-list chasing (`0.00%`), broadened
    `subtype_traverse` devirt + 16-slot prefetch ring + `_PyGC_BITS_HAS_EDGE`; bound `PyCFunction`
    shared intrinsics (`mako` `deque_append 4.35% → 0.00%`); `mem.Prefetch` in `mi_heap_malloc` and
    inline `JIT-M` freelist pops; zero-frame `tuple_dealloc`/`list_dealloc`; trimmed
    `_PyEval_VectorValue`/`call_bind_general`; jump-table-free `PyMemberDescr` fast path.
- **Resolved in Iter 16 (`279d428b3e8` → `ac8576e8455`)**:
  - **Wave 1 (`d68dc22b1e6`)**: Non-disruptive `fast_entry` OSR + `TRACE_ROOT_COST_POLICY` (`sqlglot`
    `−9.9%`, `on/off 1.093× → 1.002×`); `PyFunction`/`PyCode`/`PyType` CL0/CL7 hot-line repacking +
    CHA `BaseSlot` PIC (`Calls −1.21 pp`, L1d MPKI down 7/7); sound primitive-only `dict` GC
    untracking (`200K` dicts `−83.9%`) + 24B `PyDictKeysObject` (`128 B → 112 B` bin).
  - **Wave 2 (`e4909829357`)**: Declarative `.rop` `layouts.rop` (`Unicode`, `Type`) +
    `obj.AsciiCharAt`/`obj.ListPlaceItem` (retiring `_PyMethodJit_TryInlineDirectOp` & `trace_lower.c`
    hack), unified `isinstance` in `intrinsics.def`, and 4 fixed ROP/trace contract tests.
  - **Wave 3 Neon #17 (`ac8576e8455`)**: `jit_intrinsic_emit.h` `1,031 → 112 LOC` (`intrinsic_emit.c`),
    `PyMethodDescr_GetFlags()`, `method/policy.h`, consolidated frame-alloc & `special_alloc.c`, + 4
    new 0-FP lint rules (`15/15` = `0`).
  - **Neon #18 (`fbbf8b9a2e4`)**: Unified `list.append` (`_PyJIT_OP_obj_ListPlaceItem`) & `isinstance`
    (constant 1..4-tuples + runtime 2-tuples across both tiers, deleting ~750 LOC legacy
    `try_inline_isinstance` + dead `EmitListAppendStore`); migrated **187** declared `offsetof()`
    loads (`intrinsic_emit.c` + `Python/jit/method/`) to `_PyJIT_FIELD_*` and deleted `is_tv_mem`
    hacks; declared `frame.Allocate` `skip` imm aspect; fixed `pycore_rop_externs_call.h` raw
    `->ml_flags` & `expand.h` stale headers; enabled **18/18** 0-FP lint rules (added
    `pj-declared-field-offsetof`, `pj-method-policy-location`, `pj-intrinsic-emit-purity`, extended
    Check 13).
  - **Iter 17 (`a97d6af3fae`)**: Generalized rejoining `c->colds` (`_PyJIT_COLD_CALL1`,
    `obj.ListEnsureRoom`, `trace.ColdCallIfFalse`), shared `.rop` `obj.AppendOwnedList` + direct
    `JIT-M` `_PyTrace_BoundTemplates[]` expansion, `exec->jit_entry0`, 512-entry `super_cache` +
    `JIT-M` probe, tightened `_PyRop_CallNative`, 2-int51-tuple dict probe, unboxed
    `list_contains_value`, 2-iter `zip`, and sound primitive-only `list` GC untracking.
  - **Iter 18 (`4204c00f8df`)**: Stratified 3-bit `JIT-M` heap effects + `MJ_DOM_MAX_TRACKED 8 → 16`
    + selective frame-slot zeroing + 64B `_PyRegOp` & fused `prepare_words`; unified GC tracking +
    `_PyGC_BITS_UNCOUNTED` (`bpe` Gen-0 `8,464 → 7`) + O(1) untracked-source list-slice skip
    (`pyflate −8.7%`) + primitive `tuple` untracking; 1-bit `_Py_TPATTR_PLAIN_INSTANCECHECK`
    (`sqlglot` `1.85% → 0.00%`) + zero-throwaway-tuple `type_call_value` + `super_cache`
    `mutation_depth == 0`; unlocked `Call.Bound1`/`Bound2`/`Bound2_TT` in `JIT-M`, single-branch
    rejoining `cold_call` + `restartable` aspect, `layouts.rop` additions + 4 new 0-FP lint rules
    (`22/22` = `0`).
- **Open follow-ups (Neon #20 + Iter 18 broad `perf`)**:
  - **P1 correctness/hygiene fixes from Neon #20**: (a) `_PyGC_BITS_UNCOUNTED` clobbered by
    freelist `next` pointer + `_PyObject_ClearFreeLists` reading byte 5 of `next` (make container
    freelist objects uncounted + fold `_PyGC_BITS_UNCOUNTED` into `ob_refcnt_full` constant on pop);
    (b) raw `mem.Store*` aliasing `Frame.slots` clearing only `local_mask` (`dom.c:581`,
    `opt.c:1781`); (c) static `uint8_t heap_class` in `generated_jit_ops.c.h` replacing string
    prefixes in `dom.c` (covering new `DictKeyEntry`/`Set`/`DictIter` fields); (d) inline
    `!_PyJitOp_IsRawMem` fast path in `opt.h` (`−0.26 pp` compile time).
  - **`JIT-M` cross-call local promotion + global `type_epoch` guard persistence**: reuse
    `_PyFRAME_F_DISTURBED` for cold reload + drop `hot_clobbers` penalty for `is_ro` params
    (`self`!) + dedicated `interp->types.type_epoch` bumped only in `type_modified_recursive()` &
    `object_set_class_object()` (`11.42%` ALL cycles across 15/16 apps — breaks Core 8 PGO `<0.500×`!).
  - **3-wave `.rop` unification**: Wave 1 (`len`, `str.startswith`/`endswith`), Wave 2
    (`Call.BoundMethod1`/`3` → `list.pop()`, `dict.get()`), Wave 3 (`builtins.Isinstance` in `.rop`).
  - **Broad call/attr/dict & Gen-2 wins**: 2-way attr PIC + fast non-data-descriptor path, 1–2 arg
    native call PIC, borrowed-key `dict_lookup_general[_slow]`, `zip`/2-tuple PEA sinking, and
    clean-page / frozen-import Gen-2 skip (`zephyr/shuffle.py:777` explicit `gc.collect()`).
  - Remaining cold-import gap (`273 ms` vs `199 ms`): on-the-fly RegCFG lowering for imported
    `CO_OPTIMIZED` functions + no BOLT binary layout.
  - `_pickle` optimization (deferred by user): static link + borrowed-scan / `PyShape`-specialized
    `save_dict` fast path.
- **Accepted / deferred**: separate LIR tier, inline short strings, `PYTHON_TRACE=exits`
  `Call.DescriptorFast_TT` refleak (#803), >6-arg row tracing (#802), and pre-existing `Py_DEBUG`
  freelist `next`-pointer bit-40 warning in `clear_freelist`.

## Next steps (Iter 19 & Remaining Marin Blockers)

1. **Iter 19 P1 fixes + broad perf wave (breaks Core 8 PGO `<0.500×` & pushes ALL 16 toward `~0.52–0.53×`)**:
   - Neon #20 P1 fixes: uncounted container freelists (0-insn `ob_refcnt_full` fold), `cmask = ~0ULL`
     on raw `mem.Store*`, static `heap_class` in `generated_jit_ops.c.h`, inline `opt.h` fast path,
     + 3 new 0-FP lint rules (`25/25`).
   - `JIT-M` cross-call `is_ro` local promotion (`_PyFRAME_F_DISTURBED` cold reload) + dedicated
     `interp->types.type_epoch` guard persistence (`est. −3.0% to −4.5% ALL 16`).
   - `.rop` unification Wave 1 (`len`, `str.startswith`/`endswith`) + 2-way attr PIC / borrowed-key
     `dict_lookup_general` / clean-page Gen-2 import-set skip.
2. **Remaining Marin ecosystem blockers (system toolchains)**: install `gfortran` + `libopenblas-dev`
   (unblocks `scipy` → `scikit-learn` / `librosa`), install `bazel` (unblocks CPU `jaxlib`,
   `tensorstore`, native `protobuf` `upb`, `xprof`), plus optional `greenlet` PyJIT frame port.
