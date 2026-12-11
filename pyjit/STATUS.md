# Project status

Single source of truth for the selected golden, benchmark progression, known gaps, and next steps.

## Live state

- **Selected golden**: `pyjit/tj95` and local `pyjit/golden` at **`4f64114eda0`** (2026-12-10),
  tag `pyjit-golden-20261210-iter12-p0fix` (**Iteration 12 + Prelude + P0/mako hotfix**;
  local-only policy: advance `pyjit/golden` and tag locally — do not run `promote.py` or `git push`).
- **Validation (4/4 local configs 100% GREEN)**: `tj95-release`, `tj95-assert`, `tj95-clang`,
  `/tmp/tj95-clang-asserts` — full regrtest 635/635 (52,330 subtests each on `dd9141eb956`) +
  post-hotfix 51/51 core JIT/trace/GC/container/`re` suites (2,459 tests each, `PYTHONMALLOC=debug`,
  `-X jit=always` 6/6); 0 `verify.c` assertions; 0 warnings; `lint_static.py --strict == 0`.
- **Full Iter 12 archive**: [results/iter12_16app_eval/README.md](results/iter12_16app_eval/README.md)
  (quiet CPU 15 in `bench.slice`, interleaved rounds, `perf stat`/`perf record`, live JIT-M asm;
  `apps_16.json` refreshed on post-hotfix `4f64114eda0`).

### Headline Iter 12 numbers (`4f64114eda0`, quiet CPU 15)

- **16-app real-world suite (`TRACE=on`)**: **`0.6623×`** (`1.51×` faster vs upstream base across
  14 comparable apps; **−1.34% base-norm / −1.28% raw** vs Iter 11 `0.6712×`; **−26.9%** vs Stage 6).
  - **`TRACE=off` (Method JIT only)**: **`0.6581×`** (`1.52×` faster; `on/off = 1.0051×`).
  - **Core 8**: **`0.6077×`** (`tomli_loads` `0.390×`, `mako` `0.425×`, `hexiom` `0.616×` [`off` `0.556×`],
    `django_template` `0.651×`, `html5lib` `0.676×`, `dulwich_log` `0.797×`, `sympy_expand` `0.856×`;
    `on/off = 0.9988×`).
  - **Other 8**: **`0.7217×`** (`pprint_pformat` `0.520×` [`off` **`0.499×`**], `pyflate` `0.545×`,
    `sqlglot_optimize` `0.673×` [`off` `0.649×`], `chameleon` `0.707×`, `bpe_tokeniser` `0.829×`,
    `docutils` `0.867×` [`off` `0.855×`], `argparse` `1.052×`).
- **vs `golden87` (`684a98eb30e`, JIT off)**: **`0.6723×`** across all 16 apps (**16/16 beat
  `golden87`**; Core 8 `0.6572×`, Other 8 `0.6877×`).
- **29 canonical kernels (`TRACE=on`, `dd9141eb956`)**: **`0.4421×`** (`2.26×` faster vs upstream;
  **−2.27% bn / −2.43% raw** vs Iter 11 `0.4524×`; −15.8% vs Stage 6). 28 excl. `unpack_sequence`:
  **`0.5216×`** (`1.92×`, `on/off = 0.926×`).
- **Distance to `0.50×` (`2.00×` speed)**: **−24.5%** wall time remaining (irreducible C-kernel
  floor `9.70%`, `90.3%` addressable; eliminating `~27.1%` of addressable cycles hits `0.50×`).

## Stage 6 → Iteration 12 progression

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
| **Iter 12** | **`4f64114eda0`** | **0.6623×** | **0.6077×** | **0.7217×** | **0.6723×** | **0.4421×** | **0** |

## Iter 12 highlights & 10-app cycle buckets

- **Prelude (`5dbb391483b`)**: Compile-time-isolated `Python/jit/backends/x86_64/` (`-I` scoped to
  backend TUs only), arch-split `jit_unwind.c`, compartmentalized `Python/jit/passes/{method,trace}/`
  (splitting `method_opt.c` into `dom.c`/`licm.c`/`rc.c`/`opt.c` + new assert-mode CFG-SSA/ownership
  verifier `verify.c`), centralized `pycore_typecache.h`, and cleared all Hydrogen #12 P1/P2 items.
- **Track 12A (Partial `FB_POLY` PIC→L1 + `getattr3`/`hasattr` intrinsics)**: `Attr` broke `<5%`
  (`5.17% → 4.70%`); `generic_getattr_value_slow` −26%, `_PyValue_GetMethod` −30%, `builtin_hasattr`
  −51%. (Empirical sweep proved `1024 × 4-way` beat smaller geometries due to 24B inline-slot metadata.)
- **Track 12B (Deeper Method Inlining + `GetItem.Getitem` Unlock + PEA-2/3)**: `GetItem.Getitem`
  inlining `0 → 150`, `GetAttr.Property` `65 → 74`, total inlined sites `+22.4%` with L1i & iTLB
  MPKI dropping on 12/13 runs.
- **Track 12C (Unboxed `DictItems`+`Unpack(2)`, Direct `r12` `tp_dealloc` + `PyUnicode` Freelist,
  Cold `RetireFixed`, Cross-Block RC)**: `_Py_Dealloc` −46% (`1.22% → 0.66%`, #1 → #6),
  `_PyRop_DictItemsStep` −85% (`sqlglot 2.05% → 0.00%`), `_PyRop_RetireFixed` −70% (`pprint 2.32% → 0.00%`),
  `tuple_dealloc` −11%, `list_dealloc` −19%, `dict_dealloc` −31%.
- **Track 12D + Hotfix (`4f64114eda0`)**: `deque_append` −53%, `set_lookkey` −81%, `isinstance` −29%
  (`sqlglot` −60%), `_PyRegCfg_Compact` −20%, `_PyTraceAlloc_Allocate` −9%; pure-leaf tuple-key
  support in `_PyDict_TryGetFastBorrow()` eliminated the `re._compile` `_cache2` bail storm (`mako`
  `exits.interpret` −94.4%, `argparse` −14.4%, `sqlglot` −8.2%), and fixed Hydrogen #13 P0-1/P1-1/P1-2.

10-app mean `perf record -F 997 -e cycles:u` (`TRACE=on`, `dd9141eb956`; full tables in
[results/iter12_16app_eval/README.md](results/iter12_16app_eval/README.md)):

| `JIT-M` | `JIT-T` | `Calls` | `Attr` | `Cont/Op` (Irred. / Avoid.) | `Mem/GC` | `Compile` | `Other` |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **21.89%** | **3.65%** | **11.90%** | **4.70%** | **24.71%** *(9.70% / 15.01%)* | **10.80%** | **7.97%** | **14.30%** |

*(Total JIT broke `25%` at `25.54%`; `Mem/GC` + GC `deduce_unreachable_vec` `0.70%` = `11.50%`.)*

## Known gaps (Hydrogen #13 post-hotfix: 0 P0s, 0 P1s)

- **P2 cleanups for Iter 13**: factor duplicated x86-64 unicode/tuple freelist-close stubs into
  `Python/jit/backends/x86_64/jit_x64_masm.c` and expose `_Py_UNICODE_FL_*` / `dictiterobject` in
  internal headers (`pycore_unicodeobject.h`, `pycore_dict.h`); detect `JIT_BACKEND_ARCH` in
  `configure.ac`; add `own.Close` imm-bit & `MJ_TERM_CASES` checks to `verify.c`; fix `h1` pass-through
  at `method_special_containers.c:3937`.
- **Short-trip trace drags**: `hexiom` (`off 0.556×` vs `on 0.616×`), `sqlglot_optimize`
  (`off 0.649×` vs `on 0.673×`), and `pprint_pformat` (`off 0.499×` vs `on 0.520×`).
- **Accepted / deferred**: separate LIR tier, inline short strings, extension ports (until API
  settles), first-call lowering startup cost, `PYTHON_TRACE=exits` `Call.DescriptorFast_TT` refleak
  (#803), and >6-arg row tracing (#802).

## Next steps (Iter 13+ toward `0.50×`, −24.5% wall left)

1. **Real-World PEA-2/3 Sinking + `JIT-T` Direct `r12` Close & Generator/Container Freelists (`11.50%` `Mem/GC` + GC)**:
   unlock `pea_tuples` past `22` sites, share direct `r12` close stubs with `JIT-T`, and add
   small-generator freelist / inline `GenReturn`.
2. **Inline Lean `PushFrame` + `deque.append` + `dict` Fast Probe + Unboxed `ForIter` Fusion (`15.01%` Avoidable `Cont/Op` + `11.90%` `Calls`)**:
   elide `_PyThreadState_PushFrameUnchecked` zero-loop (`2.07%` `pprint`), inline `deque.append`
   (`2.77%` `mako`), inline `dict` lookup (`5.60%` 10-app), and extend unboxed `ForIter + Unpack(2)`
   to `DictKeys`/`DictValues`/`List`/`Tuple`.
3. **Wider Per-Site Polymorphic `GetAttr` PIC + Compact Single-Line `1024 × 4-way` Type Cache (`4.70%` `Attr`)**:
   cut remaining `46%` L1d→L2 stalls on `_PyType_LookupValueAndVersion` without shrinking set count.
4. **Early-Refuse Short-Trip Trace Roots + Compile-Time Diet (`7.97%` `Compile`)**:
   recover `hexiom`/`sqlglot`/`pprint` `on/off` gap (`0.6581× → 0.65×`) and trim
   `_PyMethodOpt_DomBuild` (`0.52%`) / `expand_template_word_ex` (`0.27%`).
5. **Decompose Remaining Method-JIT Monoliths**: split `method_special_calls.c` (5.1k LOC) into
   focused `intrinsics` / `attr_pic` / `l1_probe` modules.
