# Validation

Checks answer the step's question on the real runtime. A source review or host
reference run is evidence, not a pass on the rebuilt interpreter.
[Process](../PROCESS.md) owns the work cycle, [HANDOFF](../HANDOFF.md) names
the scripts, and [measurement](measurement.md) owns timing.

## Gates

| Point | Evidence required |
| --- | --- |
| Design | benefit, scope, semantics, ownership/effects, recovery and reject criteria |
| Step (fast inner loop) | `python3 pyjit/tools/lint_static.py --strict` (`<2s`, 25 mechanical `pj-*` rules); `Tools/build/check_header_deps.py`; smoke set on release (JIT off and `-X jit=always`) and assert (`PYTHONMALLOC=debug`); `PYTHON_TRACE` modes; `lower_all` under the verifier; 8-benchmark fast core (`off`/`TRACE=off`/`on` + trace stats); `pyjit/tools/forge.py` (32 workers) for multi-module sweeps |
| Merge | integrator merge check (`T/int/merge-check.sh`): `release`, `assert`, and `clang` builds; `lint_static.py --strict`; `check_header_deps.py`; `_testinternalcapi` import check; smoke set; `lower_all` (zero errors); unit test modules; `PYC_MAGIC_NUMBER` guard |
| Join | full regrtest suite across the 4-config matrix (`assert`, `release`, `clang`, `pgo`) with Method JIT + Trace JIT on via `python3 pyjit/tools/forge.py --matrix all` (32 workers, `--with-shapes --with-mimalloc`, `--timeout` 1200 s release / 3600 s debug), plus local `--local-build release --only-container-excluded` for the 4 container-broken tests (`test_socket`, `test_c_stack_unwind`, `test.test_multiprocessing_forkserver.test_misc`, `test_httplib`), plus `PYTHONMALLOC=debug` and `-X jit=always` sweeps |
| Promotion | user selects the golden; join suites, census and 45-benchmark timing form its record ([STATUS](../STATUS.md)) |

Correctness gates every row; performance is recorded at the join and never gates
a step or merge. No gate compares digests of generated output.

## Builds

The 4-config matrix covers GCC (`assert` with `-O3 -g --with-assertions`,
`release` with `-O3`) and Clang (`clang`, `pgo` with ThinLTO+PGO, catching
Clang-only attribute errors GCC misses). `Py_DEBUG` and `PYTHONMALLOC=debug`
builds serve diagnosis, memory checks, and refleak runs (`-R`). Free-threaded
builds do not compile; the generator checks their macro bodies only.

## Choosing checks for a change

- **Layout, ownership, containers:** real `PyValue`s, traversal, cycles,
  weakrefs, reentry, `gc_verify`, and error cleanup.
- **Native and ABI:** caller-to-callee-to-publication routes, borrow scopes,
  allocation failure, `make check-value-api`, and rebuilt module loading.
- **IR and JIT:** guarded fallback, exceptional paths, observation, exits and
  recovery, code lifetime, and the checks in [jit.md](jit.md) (reference
  evaluator, template/machine lowerings, log replay, `PYTHON_TRACE` modes, exit
  fuzzing, finalizer timing, injected OOM, refleaks). In assert builds every
  extern runs under its honesty scope ([externs](externs-and-call-backend.md)).
- **Generated products:** regenerate cleanly from their producer with zero drift.

## Operational rules

- Keep `test_register_construct` and `test_register_speculation` in the smoke
  set, and verify `import _testinternalcapi` first so missing builds cannot
  silently skip tests.
- Rerun checks whenever code, configuration or integration changes; reuse valid
  results otherwise. Fix real failures — never suppress diagnostics, weaken
  tests, or drop workloads. Documentation-only edits require a content, link
  and diff review, not a build.
