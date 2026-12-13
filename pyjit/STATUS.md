# Project status

Single source of truth for the selected golden, benchmark progression, known gaps, and next steps.

## Live state

- **Selected golden**: `pyjit/tj95` and local `pyjit/golden` at **`68aac2e0fb1`** (2026-12-12),
  tag `pyjit-golden-20261212-iter15` (**Hydrogen #15** P0/P1/P2 cleanups [`9c9fb0e1d94`] +
  **Iter 15C** `mi_heap_malloc` prefetch, zero-frame `tuple_dealloc`/`list_dealloc`, trimmed
  `_PyEval_VectorValue`/`call_bind_general` [`6b5ca2d3ad5`] + **Iter 15A** cyclic GC overhaul
  [`64d3a17dfc7`] + **Iter 15B** bound `PyCFunction` shared intrinsics, `val.ScaledIndex`,
  `mem.Prefetch`, `PyMemberDescr` fast path, and generator/mega trace pre-filter [`68aac2e0fb1`];
  local-only policy: advance `pyjit/golden` and tag locally — do not run `promote.py` or `git push`).
- **Validation**: `68aac2e0fb1` verified across `tj95-assert` (`PYTHONMALLOC=debug`), `tj95-release`,
  `tj95-clang`, and fresh **Clang 21 + ThinLTO + PGO** `tj95-pgo-prefix`: **26/26** core, IR, JIT,
  trace, typecache, GC, container, and `rop_*` suites (**2,058 tests** PASS), `check_header_deps.py`
  exit 0, `lint_static.py --strict == 0` across **all 11 rules** (including new
  `pj-header-linkage-and-bloat` & `pj-raw-layout-magic`).
- **Real-world rollout (`marin-zephyr` + Wave 2B Marin ports + Clang 21 ThinLTO+PGO)**:
  - Declarative ports tree in [ports/](ports/README.md) expanded to **46 native recipes** (**+15
    Wave 2B wheels**: `tokenizers`, `tiktoken`, `openai-harmony`, `py-rust-stemmers`, `watchfiles`,
    `obstore`, `pillow`, `lxml`, `grpcio`, `pandas` [43 exts], `fasttext-wheel`, `aiohttp`,
    `pyyaml`, `wrapt`, `websockets` — 14/15 with **0 source patches**, `pandas` with 1 top-of-file
    prelude in `khash_python.h`, **0 scattered `#ifdef Py_VALUE_COMPAT`**) plus ELF-verified
    **Tier 0** `py3-none-manylinux*` pass-through (`tier0.toml`, 7 pinned wheels).
  - Fixed a critical shared Cython `METH_VALUE` direct-call bug caught by `grpcio` (`time.time`
    `METH_VALUE | METH_NOARGS` returning unboxed `PyValue` through Cython's `METH_NOARGS` fast
    shortcut) and rebuilt all Wave 2B/core Cython wheels against the fixed patch.
  - **Cold import (median of 5, `tj95-pgo-prefix`)**: `import zephyr` **`21.49 ms`**; 4-stack
    `import polars, pyarrow, pydantic, zephyr` **`271.32 ms`** (vs `835.2 ms` pre-startup polish;
    `argparse_many_optionals` **`0.563 ms`** PGO / **`0.670 ms`** GCC).
  - **Iter 15 Round-1 → Round-2 7-workload `perf` suite (quiet CPU 15, `w=2, s=5`)**:
    - **6-app geomean (`dulwich_log`, `django_template`, `sqlglot_optimize`, `docutils`,
      `sympy_expand`, `mako`)**: GCC `tj95-release` **`0.7085× → 0.6958×`** (`−2.05%` raw,
      `on/off 0.9988×`; `mako` **`0.398×`** [−7.7%, `deque_append 4.35% → 0.00%`]; `docutils`
      **`0.849×`** [−3.1%]); Clang 21 ThinLTO+PGO **`TRACE=off 0.5973×`** (broke `<0.60×`!) /
      **`TRACE=on 0.6046×`** (vs R1 `0.6067×`, held above `0.60×` solely by `sqlglot_optimize`
      `on/off 1.093×`).
    - **Zephyr Shuffle (`ports-zephyr-pgo-venv`, `4×50k`, CPU 15)**: **`3.77 s → 3.06 s`** median
      (`65,222 items/s` vs `53,036`, **`−18.8%` walltime / `+23.0%` throughput**, **`1.27×`** faster
      than CPython 3.12's `3.89 s`; `8×50k`: `6.10 s` vs CPy 3.12 `7.29 s` = `1.20×`).
    - **GC & allocator wins**: pure cyclic GC **`3.48% → 1.90%` GCC (−45%) / `2.20%` PGO**, Zephyr
      **`10.86% → 7.76%`**, `_mi_gc_visit_page 0.00%`, `docutils` gen-0 **`323 → 167 µs/coll`
      (−48.3%)**; `tuple_dealloc −50%`, `list_dealloc −70%` GCC, `_PyEval_VectorValue −31%`,
      `call_bind_general −40%`.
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
- **Open follow-ups**:
  - **Primitive-only `dict` GC untracking** (`Python/gc.c:844, 3407` + `JIT-M` inline dict store
    re-track): `#1` C symbol `deduce_unreachable_vec` (`4.46%` Zephyr, `3.58%` `docutils`).
  - **`sqlglot_optimize` short-trip `FB_POLY` trace thrash** (`on/off 1.093×` PGO, 7/7 non-generator
    roots thrashing) & `GetItem.StrAscii` out-of-line `_PyRop_StrInBounds` (`Random.choices` still
    NaN-boxing `int51` at `28.9%` of trace).
  - Pre-existing debug assertion in `_PyThreadState_PopChunk` (`Python/pystate.c:3258`) observed on
    `docutils` under `tj95-assert`, and public `PyCFunction_GET_FLAGS` `METH_VALUE` mask advisory
    for third-party C extensions bypassing vectorcall.
  - Remaining cold-import gap (`271 ms` vs `199 ms`): on-the-fly RegCFG lowering for imported
    `CO_OPTIMIZED` functions + no BOLT binary layout.
  - `_pickle` optimization (deferred by user): static link + borrowed-scan / `PyShape`-specialized
    `save_dict` fast path.
- **Accepted / deferred**: separate LIR tier, inline short strings, `PYTHON_TRACE=exits`
  `Call.DescriptorFast_TT` refleak (#803), >6-arg row tracing (#802), and pre-existing `Py_DEBUG`
  freelist `next`-pointer bit-40 warning in `clear_freelist`.

## Next steps (Iter 16 & Wave 2C Marin Ports)

1. **Iter 16 core JIT & GC speedups** (ranked from Round-2 `perf` + live asm):
   - Primitive-only `dict` GC untracking (with `JIT-M` inline dict store re-track check) — est.
     `−3.5% to −5.0%` Zephyr, `−0.8% to −1.5%` 6-app.
   - Trace trip-count / branch-budget pre-filter & non-disruptive `JIT-M` coexistence — fixes
     `sqlglot` `+9.3%` thrash and immediately breaks `<0.60×` (`~0.594×`) on PGO `TRACE=on`.
   - Subclass-shared `__slots__` PIC arm + inline `isinstance` fast path in `JIT-M` — est.
     `−1.5% to −2.5%` 6-app.
   - Inline `obj.StrInBounds` + unboxed `obj.AsciiChar` (finishes `Random.choices` `−2.5% to −3.5%`
     Zephyr) + `LIST_APPEND` intrinsic + direct `PyFunction` `fast_entry` dispatch.
2. **Hygiene & debug fixes**: fix pre-existing `Python/pystate.c:3258` assert on `docutils` under
   `tj95-assert`, evaluate masking `METH_NOARGS`/`METH_O` on external `PyCFunction_GET_FLAGS` when
   `METH_VALUE` is set, and rebuild `pyarrow` against the updated Cython patch.
3. **Wave 2C Marin ports**: `scipy` (once `gfortran` + OpenBLAS dev installed), `tensorstore`, and
   CPU-only `jaxlib` (`nanobind` PyJIT prelude + Bazel) to unlock `marin-haliax` / `marin-levanter`.
