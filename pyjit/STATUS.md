# Project status

Single source of truth for the selected golden, benchmark progression, known gaps, and next steps.

## Live state

- **Selected golden**: `pyjit/tj95` and local `pyjit/golden` at **`fd1b689144f`** (2026-12-12),
  tag `pyjit-golden-20261212-iter14` (Stage A API firewalls + C-API borrow-pinning + `JitPolicy`
  startup polish [`e07385f76b0`] + unified pass pipeline/shared `jit/ir/` simplifier/declarative
  `intrinsics.def` [`44bced78ad1`] + **Iter 14A/B/C** [`79c4002c313`] + `JitPolicy` import-heat
  suppression & branchless `DKIX_EMPTY` `dict.get` [`fd1b689144f`]; local-only policy: advance
  `pyjit/golden` and tag locally — do not run `promote.py` or `git push`).
- **Validation**: `fd1b689144f` / `79c4002c313` verified across `tj95-assert` (`PYTHONMALLOC=debug`),
  `tj95-release`, `tj95-clang`, and `tj95-pgo-prefix` (Clang 21 + ThinLTO + PGO): **39/39** core,
  IR, JIT, trace, typecache, GC, container, and `rop_generator` suites (`2,043` tests),
  `check_header_deps.py` exit 0, `lint_static.py --strict == 0` across all 9 rules.
- **Real-world rollout (`marin-zephyr` + Wave 2A Marin ports + Clang 21 ThinLTO+PGO)**:
  - Declarative ports tree in [ports/](ports/README.md) expanded to **31 native recipes** (**+16
    Wave 2A wheels**, `54` total wheels in wheelhouse, **0 per-package C patches / 0 `#ifdef
    Py_VALUE_COMPAT` added** via `-DPy_VALUE_BORROW_COMPAT` + shared Cython/PyO3 patches) plus
    ELF-verified **Tier 0** `py3-none-manylinux*` pass-through (`tier0.toml`, 7 pinned wheels).
  - `marin-finelog-server` unblocked all 11 previously-failing Zephyr runner tests (`test_runners.py`:
    **24 passed, 1 xfailed, 0 failed**); `marin-dupekit` passes **15/15** under `JIT=on TRACE=on`.
  - **Cold import (`import polars, pyarrow, pydantic, zephyr`, median of 5)**: **`835.2 ms → 265.8 ms`**
    (**`3.14×` faster**, **`1.34×`** vs Clang+ThinLTO+PGO+BOLT CPython 3.12's `198.9 ms`; **0**
    import-time JIT compiles).
  - **Zephyr `benchmark_shuffle.py` (`8×50k`, Iter 14 Clang 21 ThinLTO+PGO)**: `stage0_max`
    **`4.74 s`** (`5.52 s` total, `22.53 s` user CPU) vs pre-Iter 14 `5.00 s` (**−5.2%**) vs
    CPython 3.12 **`6.20 s`** (`6.85 s` best / `10.35 s` med, `26.59 s` user CPU) = **`1.31×`
    faster active compute** (`0.765×` walltime, **−15.3%** user CPU).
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
- **Open follow-ups**:
  - Re-run full quiet CPU-15 16-app + 29-kernel evaluation on `fd1b689144f` (after the `JitPolicy`
    import-heat fix restored `argparse_many_optionals` to `0.69 ms`), and evaluate 3-way vs 4-way
    L1 cache miss rate on `dulwich_log`/`html5lib`/`docutils` (`+1–2%` vs Iter 13).
  - Remaining cold-import gap (`265.8 ms` vs `198.9 ms`, `+66.9 ms`): on-the-fly RegCFG lowering for
    imported `CO_OPTIMIZED` functions + no BOLT binary layout.
  - `_pickle` optimization (deferred by user): static link + borrowed-scan / `PyShape`-specialized
    `save_dict` fast path.
- **Accepted / deferred**: separate LIR tier, inline short strings, `PYTHON_TRACE=exits`
  `Call.DescriptorFast_TT` refleak (#803), >6-arg row tracing (#802), and pre-existing `Py_DEBUG`
  freelist `next`-pointer bit-40 warning in `clear_freelist`.

## Next steps (Iter 15 & Wave 2B Marin Ports)

1. **Iter 14 full quiet re-eval + L1 cache tuning**: full 16-app/29-kernel/perf eval on `fd1b689144f`
   (including Clang ThinLTO+PGO parity) and A/B test 3-way 64 KiB vs 4-way L1 cache on megamorphic apps.
2. **Iter 15 core JIT speedups**: inline `GenReturn`/`GenSend`, deeper `Call.Exact`/`BoundExact`
   inlining, PEA-3 instance/list/range sinking, and `sqlglot` `TRACE=on` parity.
3. **Wave 2B Marin ports**: `tokenizers`, `tiktoken`, `openai-harmony`, `grpcio`, `pillow`, `lxml`,
   `scipy`, `pandas`.
