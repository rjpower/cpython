# Project status

Single source of truth for the selected golden, benchmark progression, known gaps, and next steps.

## Live state

- **Selected golden**: `pyjit/tj95` and local `pyjit/golden` at **`5cb9af433b8`** (2026-12-09),
  tag `pyjit-golden-20261209-iter11-4wayl1-borrowedfunc-tracepol-freelists` (**Iteration 11**;
  local-only policy: advance `pyjit/golden` and tag locally — do not run `promote.py` or `git push`).
- **Validation (4/4 local configs 100% GREEN)**: `tj95-release` 673/673, `tj95-assert` 673/673,
  `tj95-clang` 673/673, `/tmp/tj95-clang-asserts` 673/673; `PYTHONMALLOC=debug` 31/31;
  `-X jit=always` 31/31; 0 new warnings; `lint_static.py --strict == 0`.
- **Full Iter 11 archive**: [results/iter11_16app_eval/README.md](results/iter11_16app_eval/README.md)
  (quiet CPU 15 in `bench.slice`, interleaved rounds, `perf stat`/`perf record`, live JIT-M asm).

### Headline Iter 11 numbers

- **16-app real-world suite (`TRACE=on`)**: **`0.6712×`** (`1.49×` faster vs upstream base across
  14 comparable apps; −2.22% base-norm / −2.90% raw vs Iter 10; −25.9% vs Stage 6).
  - **Core 8**: **`0.6141×`** (`mako` `0.398×`, `tomli_loads` `0.407×`, `hexiom` `0.594×`,
    `html5lib` `0.683×`, `django_template` `0.684×`, `dulwich_log` `0.829×`, `sympy_expand` `0.884×`).
  - **Other 8**: **`0.7336×`** (`pyflate` `0.537×`, `pprint_pformat` `0.540×`, `chameleon` `0.718×`,
    `sqlglot_optimize` `0.732×`, `bpe_tokeniser` `0.810×`, `docutils` `0.875×`, `argparse` `1.061×`).
- **vs `golden87` (`684a98eb30e`, JIT off)**: **`0.6850×`** across all 16 apps (**16/16 beat
  `golden87`**; Core 8 `0.6644×`, Other 8 `0.7063×`).
- **Trace JIT net value**: `TRACE=on` (`0.6712×`) vs `TRACE=off` (`0.6734×`) = **`0.9991×`** across
  all 16 apps (Core 8 **`0.9888×`**).
- **29 canonical kernels (`TRACE=on`)**: **`0.4524×`** (`2.21×` faster vs upstream; −0.30% raw vs
  Iter 10; −13.8% vs Stage 6). 28 excl. `unpack_sequence`: **`0.5342×`** (`on/off = 0.930×`).
- **Distance to `0.50×` (`2.00×` speed)**: **−25.5%** wall time remaining (irreducible C-kernel
  floor `9.40%`, `90.6%` addressable; eliminating `~28.2%` of addressable cycles hits `0.50×`).

## Stage 6 → Iteration 11 progression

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
| **Iter 11** | **`5cb9af433b8`** | **0.6712×** | **0.6141×** | **0.7336×** | **0.6850×** | **0.4524×** | **0** |

## Iter 11 highlights & 10-app cycle buckets

- **Track 11A (4-way L1 type cache + Class/TypeAttr & SetAttr PIC)**: `_PyValue_GetMethod` −39%,
  `_Py_type_getattro_impl` −33%, `richards` `0.240×` all-time best (`JIT-M` 81.2%). The 128 KiB
  (`1024 × 128B`) table exceeds 48 KiB L1d; Iter 12 compacts it to 32 KiB.
- **Track 11B (`_PyFRAME_F_BORROWED_FUNC`, `ForIter.Generic`/`AttrWrite` lowering, callee-folded
  `eval_breaker`)**: `Calls` −0.98 pp (`13.14% → 12.16%`), `ir_tail_*` −23.9% (`4.48% → 3.41%`,
  `ir_tail_ForIter_Generic` −100%), `pprint_pformat` −8.6% (`0.540×`), `docutils` −7.4% (`0.875×`),
  `bpe_tokeniser` −5.0% (`0.810×`).
- **Track 11C (probation-scoped trace policy + 48 KiB budget + acyclic `mj_dom_build`)**: `hexiom`
  linked exits −97.7% (`on/off 1.055× → 1.019×`), `docutils` exits-to-copy −78.4%, flipping 16-app
  `TRACE=on` ahead of `TRACE=off` (`0.9991×`); `mj_dom_build` −11%.
- **Track 11D (`PyFunction`/CFunction freelists + mimalloc direct pop + frameless dict + interned
  `call_bind_dict_destinations` + direct `_PyIR_Assemble`)**: `_mi_page_malloc_zero` −89% (out of
  Top 25), `mi_free_ex` −23%, `call_bind_dict_destinations` −54%, `sympy_expand` `0.884×`, `mako`
  `0.398×`.

10-app mean `perf record -F 997 -e cycles:u` (`TRACE=on`; full tables in
[results/iter11_16app_eval/README.md](results/iter11_16app_eval/README.md)):

| `JIT-M` | `JIT-T` | `Calls` | `Attr` | `Cont/Op` (Irred. / Avoid.) | `Mem/GC` | `Compile` | `Other` |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **20.76%** | **3.57%** | **12.16%** | **5.17%** | **26.04%** *(9.40% / 16.64%)* | **11.30%** | **7.78%** | **13.22%** |

*(Total JIT `24.33%`; `ir_tail_*` `3.41%`; `Mem/GC` + GC `deduce_unreachable_vec` `0.80%` = `12.10%`.)*

## Known gaps (Hydrogen #12, 0 P0s)

- **P1-1 (`Python/method_x64.c:2662-2664, 2721-2724`)**: `MJ_DRAIN_STUB_DELIVER` packs
  `ret_w | (dst_slot << 16)`, truncating `ret_w > 65535`; fix with 64-bit `R10` packing
  (`ret_w | ((uint64_t)dst_slot << 32)`).
- **P1-2 (`Objects/methodobject.c:650-663`)**: under `Py_GIL_DISABLED`, `meth_set__module__` calls
  `_PyObject_GC_IS_TRACKED`/`_PyObject_GC_TRACK` outside `Py_BEGIN_CRITICAL_SECTION(m)`.
- **5 P2 cleanups**: `fb.Tick` `UNREACHABLE_BACKOFF` wrap (`method_expand.c:524-537`,
  `method_special_containers.c:53-65`); dead `if (!direct_ret1)` lines (`method_codegen.c:1437-1440`);
  unused `tstate` arg in `mj_fast_deliver_and_close` (`method_x64.c:1106`); magic `1u` instead of
  `Py_TAG_REFCNT` (`ceval_call.c:983`); comment `>= 2 sides` vs `nsides >= 1`
  (`trace_policy.c:1188,1238`).
- **`sqlglot_optimize` trace drag**: sole remaining `TRACE=on` outlier (`on/off = 1.052×` from
  short-trip unlinked roots; `TRACE=off` improved −2.8% raw).
- **Accepted / deferred**: separate LIR tier, inline short strings, extension ports (until API
  settles), first-call lowering startup cost, `PYTHON_TRACE=exits` `Call.DescriptorFast_TT` refleak
  (#803), and >6-arg row tracing (#802).

## Next steps (Iter 12+ toward `0.50×`, −25.5% wall left)

Five structural walls account for `~52%` of remaining cycles (disassembly in
[results/iter11_16app_eval/annotated_asm.md](results/iter11_16app_eval/annotated_asm.md)):

1. **Alloc/RC/GC (`12.10%`)**: inline `r12`-indexed typed close (`tuple`/`str`/`list`/`dict`) in
   `JIT-M`, unboxed `DictItemsStep` `(k, v)` iteration, and broader PEA-2/3 sinking (`22` sites
   currently, `0` in 6/10 apps).
2. **L1d-resident type cache (`5.17%` `Attr` + JIT-M stalls)**: compact the 128 KiB type cache
   (2.67× L1d) to `512 × 64B = 32 KiB` (4 × 16B ways per 64B line) + per-site inline polymorphic
   `GetAttr` PIC.
3. **Avoidable `Cont/Op` (`16.64%`)**: inline `deque.append` (`5.90%` `mako`), inline int
   `Set.Contains` (`3.22%` `pprint`), `tp_mro_inline` `isinstance` (`2.24%` `sqlglot`), and
   `GetItem.Getitem` inlining (`0/123` sites).
4. **Remaining `Calls` (`12.16%`)**: deeper inlining (`78%` PyCalls un-inlined), inline fixed-arity
   `fast_entry` teardown (`RetireFixed`/`PushFrameUnchecked`), monomorphic `METH_O`/`METH_FASTCALL`,
   and generator freelist / inline `GenReturn`.
5. **Short-trip trace-compile drag (`7.78%` `Compile`)**: early-refuse short-trip loops before trace
   compilation (`sqlglot` `1.052×`, `argparse` `1.031×`) and trim
   `_PyTraceAlloc_Allocate`/`mj_dom_build`/`_PyRegCfg_Compact`.
