# Validation

Checks answer the step's question on the real runtime. A source review or a
host reference run is evidence, not a pass on the rebuilt interpreter.
[Process](../PROCESS.md) owns the work cycle and [measurement](measurement.md)
owns timing.

## Gates

| Point | Evidence required |
| --- | --- |
| Design | the benefit, scope, semantics, ownership and effects, recovery and reject criteria |
| Step (fast inner loop) | the smoke set on release (JIT off and always) and assert; the trace modes; `lower_all` under the verifier; the **8-benchmark representative core** (`off`/`cnp`/`on` + trace stats); use `iris-forge --prebuilt-dir` / `--workers 32` for multi-module sweeps |
| Merge | the integrator's merge check: release, assert and clang builds; the smoke set; `lower_all` with zero errors; the unit's own test modules; the `PYC_MAGIC_NUMBER` guard |
| Join | full 751-module suites on release, assert and clang with the baseline on and tracing on via `iris-forge --workers 32` (plus local container-excluded tests, falling back to local `run-full.sh`), each run with `--timeout` (release 1200 s, debug 3600 s) |
| Promotion | the user selects the golden; the join's suites, census and timing are its record |

Correctness gates every row. Performance does not gate a step or a merge, and
no gate compares identity or digests of generated output; a significant
performance delta is recorded and read at the join.

## Builds

Release and assert sweeps use a release build with `-O3 -g
--with-assertions`. The clang build catches attribute errors that gcc misses.
`Py_DEBUG` builds serve diagnosis and refleak runs. The free-threaded build
does not compile; the generator checks its macro bodies only.

## Choose checks for the change

- Layout, ownership and container work: real values, traversal, cycles,
  weakrefs, reentry and error cleanup.
- Native and ABI work: the caller-to-callee-to-publication routes, owned
  argument and result lifetimes, allocation failure and rebuilt module loading.
- IR and JIT work: guarded fallback, exceptional paths, observation, exits
  and recovery, code lifetime.
- Generated products regenerate reproducibly from their producer.

The JIT's own checks are listed in [jit.md](jit.md) (Validation): the
reference evaluator against the build, template evaluation, machine lowerings,
log replay, `PYTHON_TRACE` modes, exit fuzzing, finalizer timing, injected
allocation failure and refleak runs. In assert builds every extern runs
under its honesty scope ([externs](externs-and-call-backend.md)).

## Gaps

- The smoke set misses text tests. `test_register_construct` and
  `test_register_speculation` run only in the full suites and belong in the
  smoke set.
- A build that fails to import `_testinternalcapi` makes tests that need it
  skip; the merge check imports it first.

Rerun checks when code, configuration or integration changes; reuse valid
results otherwise. Fix real failures: do not suppress diagnostics, weaken
tests or drop workloads. Documentation-only changes need a content, link and
diff review, not a build.
