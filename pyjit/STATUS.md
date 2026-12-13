# Project status

Single source of truth for the selected golden, benchmark progression, known gaps, and next steps.

## Live state

- **Selected golden**: `pyjit/tj95` and local `pyjit/golden` at **`a97d6af3fae`** (2026-12-13),
  tag `pyjit-golden-20261212-iter17` (**Iter 17 Wave 1** [`49db7be63d2`]: generalized rejoining
  `c->colds` `_PyJIT_COLD_CALL1` [`obj.ListEnsureRoom` / `trace.ColdCallIfFalse`], shared `.rop`
  `obj.AppendOwnedList` + direct `JIT-M` `_PyTrace_BoundTemplates[]` expansion [`1456412e255`],
  mirrored `exec->jit_entry0`, 512-entry `super_cache` + `JIT-M` probe, tightened `_PyRop_CallNative`
  + gated 0–2 arg C-call inlining, 2-int51-tuple dict probe, unboxed `list_contains_value`, 2-iter
  `zip` [`6ceb4bae041`, `49db7be63d2`]; **Iter 17 Wave 2** [`a97d6af3fae`]: sound primitive-only
  `list` GC untracking across C, ROP, and both JIT tiers using rejoining `_PyJIT_COLD_CALL1`;
  local-only policy: advance `pyjit/golden` and tag locally — do not run `promote.py` or `git push`).
- **Validation**: `a97d6af3fae` verified across `tj95-assert` (`PYTHONMALLOC=debug`), `tj95-release`,
  `tj95-clang`, and fresh **Clang 21 + ThinLTO + PGO** `tj95-pgo-prefix`: **33/33** merged core/JIT/
  trace/ROP/C-API/GC suites (**3,032 tests** PASS, `Ports ABI + GC OK` across `numpy`/`pyarrow`/
  `polars`/`pydantic`/`zephyr`), `check_header_deps.py` exit 0, `lint_static.py --strict == 0`
  across **all 18 rules**.
- **Iter 17 Broad 16-App + Zephyr `perf` Results (`a97d6af3fae`, quiet CPU 15)**:
  - **Full 16-App Suite (14 baseline-comparable, Clang 21 ThinLTO+PGO, `TRACE=on`)**: **`0.5657×`**
    (**`1.77×` faster than CPython**, `14/14` beat CPython, `on/off = 0.9978×`):
    - **Core 8**: **`0.5175×`** (**`1.93×` faster — just `3.4%` from `0.500×` (`2.00×`)!**
      `tomli_loads 0.342×`, `mako 0.387×` [`−4.2%`, `on/off 0.877×`], `django_template 0.502×`).
    - **Other 8**: **`0.6183×`** (`1.62×` faster; `bpe_tokeniser −5.0%`, `chameleon −4.1%`,
      `docutils −1.7%`).
  - **6-App Core Progression (PGO `TRACE=on`)**: `0.6067×` (R1) → `0.6046×` (R2) → `0.5861×` (I16)
    → **`0.5842×`** (I17, **`on/off = 0.9797×`**).
  - **GCC `tj95-release` (`TRACE=on`)**: ALL 16 **`0.6433×`** (broke `<0.645×`), Core 8 **`0.5893×`**
    (broke `<0.59×`), Other 8 **`0.7022×`**, 6-App **`0.6817×`** (`hexiom −8.7%`, `bpe −6.6%`).
  - **Real-world rollout (`marin-zephyr` + 46 Wave 2B Marin ports)**:
    - Declarative ports tree in [ports/](ports/README.md): **46 native recipes** (14/15 Wave 2B with
      0 source patches; shared Cython `METH_VALUE` fix) + 7 ELF-verified **Tier 0** wheels.
    - **Cold import (median of 5, `tj95-pgo-prefix`)**: `import zephyr` **`21.83 ms`**; 4-stack
      `import polars, pyarrow, pydantic, zephyr` **`271.50 ms`**; `argparse_many_optionals`
      **`0.61 ms`** (`0.886×` vs CPython).
    - **Zephyr Shuffle (`ports-zephyr-pgo-venv`, CPU 15)**: **`4×50k` `2.91 s` med (`2.88 s` best)**
      — **smashed `<3.0 s` median (`−9.3%` vs I16, `1.33×` faster than CPython 3.12's `3.88 s`)**;
      **`8×50k` `5.78 s` med (`5.62 s` best)** (`−7.2%` vs I16, **`1.30×`** vs CPy 3.12 `7.52 s`).
      `Random.choices:17` stayed live in `JIT-T` (`33.4M` iters, **0 thrash, 0 growth/retrack exits**,
      `−4.41B` retired insns `[−10.9%]`).
    - **Key verified counter drops**: `deduce_unreachable_vec` **`−33%` (`1.81% → 1.21%`)**,
      `_PyEval_VectorValue` **`−35%` (`0.49% → 0.32%`)**, `chameleon` `super()` **`−48%`
      (`9.59% → 4.96%`)**, `list_contains_value` **`−40%`**, `bpe` `listiter_next_value` **`−100%`**.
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
- **Open follow-ups**:
  - **Stratified `JIT-M` heap-effect guard GVN (`{CONTAINERS, SHAPES, PYTHON}`) + selective
    frame-slot zeroing**: `JIT-M` is now the `#1` bucket (`21.95%`, `guard_branch_alu` `7.13%` +
    `frame_slot_rw` `2.79%` + `stack_spill_tpl` `1.37%` = `11.29%` of all cycles across 15/16 apps).
  - **Unified GC tracking + fix phantom `gc->generations[0].count` drift + primitive `tuple`
    untracking**: `gc_alloc()` still bumps `young.count` on untracked `list`/`dict` allocs (`8,464`
    empty Gen-0 colls in `bpe`, `152 ms` Gen-2 cascades in Zephyr); unify 3× copy-pasted
    `ValueMayBeTracked` helpers into `_PyGC_ValueMayBeTracked`/`_PyGC_MaintainTracking`, skip
    bulk-slice scan on untracked source lists (cures `pyflate` `+2.4%`), and untrack primitive
    tuples from `PyList_AsTuple` / `dictobject.c`.
  - **1-bit `TPFLAGS_PLAIN_INSTANCECHECK` + `Call.Bound1`/`Bound2` `.rop` expansion**: eliminates
    `sqlglot`'s `1.85%` `_PyType_HasPlainInstanceCheck` custom-metaclass regression, unlocks the
    other 23/24 `_PyTrace_BoundTemplates[]` in `JIT-M` (`abs`/`min`/`max`/`math.*`), and polishes
    rejoining `cold_call` (single cold OOM branch + declarative `writes_internal` effect).
  - **Pack `_PyRegOp` (`120 B → ≤64 B`)** to hit compile-time `#3` `assemble_words` (`0.80%`) and
    `#20` `_PyRegCfg_Compact` (`0.39%`) across 9/10 apps.
  - Remaining cold-import gap (`272 ms` vs `199 ms`): on-the-fly RegCFG lowering for imported
    `CO_OPTIMIZED` functions + no BOLT binary layout.
  - `_pickle` optimization (deferred by user): static link + borrowed-scan / `PyShape`-specialized
    `save_dict` fast path.
- **Accepted / deferred**: separate LIR tier, inline short strings, `PYTHON_TRACE=exits`
  `Call.DescriptorFast_TT` refleak (#803), >6-arg row tracing (#802), and pre-existing `Py_DEBUG`
  freelist `next`-pointer bit-40 warning in `clear_freelist`.

## Next steps (Iter 18 & Wave 2C Marin Ports)

1. **Iter 18 broad cross-cutting perf & abstraction wave (breaks Core 8 PGO `<0.500×` & pushes ALL 16 toward `~0.52×`)**:
   - **JIT-M optimizer & frame diet:** 3-bit heap effects (`CONTAINERS`/`SHAPES`/`PYTHON`) +
     `MJ_DOM_MAX_TRACKED 8 → 16` + immutable-type preservation + selective frame-slot zeroing
     (`est. −3% to −5% ALL 16`).
   - **Unified GC tracking & `young.count` fix:** `_PyGC_ValueMayBeTracked` / `_PyGC_MaintainTracking`
     + `gc_alloc_ex(..., count_gen0)` + untracked-source list-slice skip + primitive tuple untracking
     (`est. −2.5% to −4.0% Zephyr`, `−1.5% to −2.5% ALL 16`).
   - **`.rop` & dispatch polish:** 1-bit `TPFLAGS_PLAIN_INSTANCECHECK` (`sqlglot −1.8%`), enable
     `Call.Bound1`/`Bound2` in `JIT-M` `_PyTrace_BoundTemplates[]`, clean up rejoining `cold_call`
     (hoist OOM check into `.cold`, add `mutation_depth` guard on `TryInlineSuperLookup`), and pack
     `_PyRegOp` `120 B → ≤64 B` (`assemble_words` + `_PyRegCfg_Compact` `1.19%`).
   - **4 new 0-FP lint rules (Neon #19):** `pj-gc-link-only-in-gc`, `pj-no-duplicate-gc-may-be-tracked`,
     `pj-cold-call-via-helper`, `pj-bound-tpl-guard-parity` + top 5 `layouts.rop` additions.
2. **Wave 2C Marin ports**: rebuild `pyarrow` against fixed Cython patch; add `scipy` (once
   `gfortran` + OpenBLAS dev installed), `tensorstore`, and CPU-only `jaxlib` (`nanobind` prelude).
