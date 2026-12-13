# Project status

Single source of truth for the selected golden, benchmark progression, known gaps, and next steps.

## Live state

- **Selected golden**: `pyjit/tj95` and local `pyjit/golden` at **`ac8576e8455`** (2026-12-13),
  tag `pyjit-golden-20261212-iter16-clean` (**Wave 1** [`d68dc22b1e6`]: non-disruptive `fast_entry`
  OSR + `TRACE_ROOT_COST_POLICY` [`940596b5f4f`], `PyFunction`/`PyCode`/`PyType` CL0/CL7 hot-line
  repacking + CHA `BaseSlot` PIC [`901fc582da1`], sound primitive-only `dict` GC untracking + 24B
  `PyDictKeysObject` [`cd31f400720`]; **Wave 2** [`e4909829357`]: declarative `.rop` `layouts.rop`
  (`Unicode`/`Type`) + `obj.AsciiCharAt`/`obj.ListPlaceItem` + unified `isinstance` + 4 fixed ROP
  contract tests; **Wave 3 Neon #17** [`ac8576e8455`]: `jit_intrinsic_emit.h` `1,031 → 112 LOC` into
  `intrinsic_emit.c`, `PyMethodDescr_GetFlags()`, `method/policy.h`, consolidated frame-alloc &
  `special_alloc.c`, + 4 new 0-FP lint rules; local-only policy: advance `pyjit/golden` and tag
  locally — do not run `promote.py` or `git push`).
- **Validation**: `ac8576e8455` verified across `tj95-assert` (`PYTHONMALLOC=debug`), `tj95-release`,
  `tj95-clang`, and fresh **Clang 21 + ThinLTO + PGO** `tj95-pgo-prefix`: **25/25** merged core/JIT/
  trace/ROP/C-API/GC suites (**1,620 tests** PASS, `Ports ABI OK` across `numpy`/`pyarrow`/`polars`/
  `pydantic`/`zephyr`), `check_header_deps.py` exit 0, `lint_static.py --strict == 0` across **all
  15 rules**.
- **Iter 16 Broad 16-App + Zephyr `perf` Breakthrough (`ac8576e8455`, quiet CPU 15)**:
  - **Full 16-App Suite (14 baseline-comparable, Clang 21 ThinLTO+PGO, `TRACE=on`)**: **`0.5704×`**
    (**`1.75×` faster than CPython**, `14/14` beat CPython, `on/off = 0.9994×`):
    - **Core 8**: **`0.5212×`** (**`1.92×` faster — just `4.1%` from `2.00×`!**).
    - **Other 8**: **`0.6242×`** (`1.60×` faster).
  - **6-App Core Progression (R1 → R2 → Iter 16)**:
    - **Clang 21 ThinLTO+PGO (`TRACE=on`)**: `0.6067×` → `0.6046×` → **`0.5861×`** (**−3.06% bn /
      −2.57% raw vs R2**, `on/off` flipped `1.0123× → 0.9976×`, 6/6 apps faster; `sqlglot_optimize`
      **`−9.9%`**, `on/off 1.093× → 1.002×`, `compile_ms −93%`).
    - **GCC `tj95-release` (`TRACE=on`)**: `0.7085×` → `0.6958×` → **`0.6871×`**; full 16-app GCC =
      **`0.6501×`** (`on/off = 0.9926×`, `pprint_pformat` broke `<0.50×` on GCC at **`0.496×`**).
  - **Real-world rollout (`marin-zephyr` + 46 Wave 2B Marin ports)**:
    - Declarative ports tree in [ports/](ports/README.md): **46 native recipes** (14/15 Wave 2B with
      0 source patches; shared Cython `METH_VALUE` fix) + 7 ELF-verified **Tier 0** wheels.
    - **Cold import (median of 5, `tj95-pgo-prefix`)**: `import zephyr` **`21.51 ms`**; 4-stack
      `import polars, pyarrow, pydantic, zephyr` **`270.83 ms`**.
    - **Zephyr Shuffle (`ports-zephyr-pgo-venv`, CPU 15)**: `4×50k` **`3.21 s` med / `2.96 s` best**
      (vs CPy 3.12 `3.74 s`, `1.17×`); `8×50k` **`6.23 s`** (vs CPy 3.12 `7.37 s`, `1.18×`). Live
      disassembly verified `Random.choices` eliminated `int51` NaN-box & `_PyRop_StrInBounds` (`0.00%`),
      and caught `obj.ListHasRoom` emitting a `JIT-T` guard exit on list growth (`thrash=2` dumping to
      `JIT-M` — generalizing `c->colds` to a rejoining `cold_call` recovers `~9–12%` → `~2.75–2.85 s`).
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
- **Open follow-ups**:
  - **Generalize JIT-T `c->colds` into a `.rop`/IR rejoining `cold_call`** (`displays.rop` /
    `listobject.rop` `cold ^Grow`, `deque.append`, `list.pop` shrink): fixes `Random.choices`
    `thrash=2` (`−9–12%` Zephyr → `<3.0 s` median) and closes the core `JIT-M` vs `JIT-T` slow-path gap.
  - **Mirror `exec->jit_entry0` on `_PyCodeExec`**: eliminates the remaining 4-hop `jit_unit →
    rejoin_bits` chase (`29.6%` stall in `_PyEval_VectorValue` `0.64%`).
  - **Primitive-only `list` GC untracking** (`bpe 4.68%` `99.95%` `list[int]`, `docutils 4.01%`
    `51.7%` `list`, `html5lib 3.33%` `49.7%` `list`, `Zephyr 4.17%`).
  - **Hygiene & unification (Neon #18)**: collapse 4× duplicated list-append paths + complete `JIT-M`
    `isinstance` unification (incl. small-tuple `isinstance(x, (A, B))` for `sqlglot 2.51%`), migrate
    `269` already-declared `offsetof()` loads (`intrinsic_emit.c` + `jit/method/`), set
    `_PyJIT_ASPECT_HAS_IMM` on `frame.Allocate`, clean `expand.h` unused includes & `pycore_rop_externs_call.h`
    raw `ml_flags` reads.
  - Remaining cold-import gap (`271 ms` vs `199 ms`): on-the-fly RegCFG lowering for imported
    `CO_OPTIMIZED` functions + no BOLT binary layout.
  - `_pickle` optimization (deferred by user): static link + borrowed-scan / `PyShape`-specialized
    `save_dict` fast path.
- **Accepted / deferred**: separate LIR tier, inline short strings, `PYTHON_TRACE=exits`
  `Call.DescriptorFast_TT` refleak (#803), >6-arg row tracing (#802), and pre-existing `Py_DEBUG`
  freelist `next`-pointer bit-40 warning in `clear_freelist`.

## Next steps (Iter 17, Neon #18 & Wave 2C Marin Ports)

1. **Iter 17 systemic perf wave (pushes PGO Core 8 `<0.50×` & ALL 16 toward `~0.52–0.54×`)**:
   - Rejoining `cold_call` in `.rop` + `JIT-T` `c->colds` (`list`/`deque` grow/shrink → `−9–12%` Zephyr).
   - Mirror `exec->jit_entry0` on `_PyCodeExec` + cached zero-arg `super()` PIC (`chameleon 9.6%`) +
     inline 1–2 arg `METH_O`/`METH_FASTCALL` (`_PyRop_CallNative 0.89%`) + small-tuple `isinstance`
     (`sqlglot 2.51%`).
   - Primitive-only `list` GC untracking / untracked-on-empty `PyList_New(0)` (`deduce_unreachable_vec`
     `#1` at `1.81%` 10-app / `4.17%` Zephyr).
   - Container hot loops: fused `zip(list1, list2)` (`bpe 12.7%`), 2-int-tuple key dict probe
     (`bpe 11.9%`), inline `x in list` (`hexiom 4.3%`).
2. **Neon #18 abstraction cleanups & lint rules**: collapse 4× list-append & `JIT-M` `isinstance`,
   migrate declared `offsetof()` loads (`intrinsic_emit.c` + `jit/method/`, dropping `is_tv_mem`),
   extend `lint_static.py` Check 13 + add `pj-declared-field-offsetof`, `pj-method-policy-location`,
   `pj-intrinsic-emit-purity`.
3. **Wave 2C Marin ports**: rebuild `pyarrow` against fixed Cython patch; add `scipy` (once
   `gfortran` + OpenBLAS dev installed), `tensorstore`, and CPU-only `jaxlib` (`nanobind` prelude).
