# Development Process

How PyJIT changes are designed, verified, and landed. See [STYLE.md](STYLE.md) for
PyJIT coding conventions, [HANDOFF.md](HANDOFF.md) for paths and
commands, [design/validation.md](design/validation.md) for test matrices, and
[design/measurement.md](design/measurement.md) for benchmark methodology.

## Core Policies

- **Rebuild & port policy**: PyJIT rebuilds CPython and ports extensions. Hard upstream C-API
  source/binary compatibility is not an admission gate; update affected callers and document
  changes. Python language behavior, exception semantics, and explicit ownership are non-negotiable.
- **Minimal-reproducer crash policy**: Any hard crash (segfault, abort, assertion failure, refcount
  or `PYTHONMALLOC=debug` error) reachable from ordinary Python code — including under OOM — must
  be reduced to a minimal reproducer, fixed, and covered by a regression test. Crashes reachable
  only from hand-crafted bytecode or malformed `.pyc` files are not must-fix.
- **Correctness gates; timing is recorded**: Never gate a merge on noisy intermediate timing or
  generated-output digests. Only default execution (`PYTHON_JIT=on PYTHON_TRACE=on`) counts for
  headline performance.
- **Single-author style**: All PyJIT-owned `.c`, `.h`, `.rop`, and `.def` files must follow
  [STYLE.md](STYLE.md) (file contract banners, section dividers, pass/specialization structure,
  naming, include guards, and timeless invariant comments).
- **Declarative contracts**: Every `.rop` handler, layout field, stub, and extern declares its
  effects and ownership explicitly; the generator verifies them rather than inferring them.

## Build & Static Verification Gates

Every runtime change must pass all static and build checks before landing on `pyjit/tj95`:

| Gate | Command / Config | Requirement |
| --- | --- | --- |
| **Static lint (86 rules)** | `python3 pyjit/tools/lint_static.py --strict` | `0` findings; pairs with [lint/catalog.yaml](lint/catalog.yaml) and [STYLE.md](STYLE.md) |
| **Header deps** | `python3 Tools/build/check_header_deps.py <builddir>` | Exit `0` (all Makefile header prerequisites present) |
| **`.rop` / Clinic regen** | `make regen-rop` | Clean regeneration with zero drift |
| **4-config builds** | `assert`, `release`, `clang`, `pyjit-bolt` (`iris-forge --manylinux build --build-type pyjit-bolt --package-runtime --max-glibc 2.34`) | Zero warnings/errors across GCC 15.2 and Clang 21/22 |
| **Memory & debug safety** | `PYTHONMALLOC=debug` on `tj95-assert` + `-X jit=always` | Zero leaks, heap corruption, or verifier/honesty-scope failures |
| **Full qualification (Iris default)** | `iris-forge run --prebuilt-dir <assert-dir> --env-matrix 'off:...;on:...;always:...' --shard-stragglers always` (32 workers) + local container-excluded check | Green across stdlib + JIT/trace/ROP/C-API suites; prefer Iris over local full sweeps |
| **Benchmarks & wheels (Iris default)** | `iris-forge bench` (homogeneous `--worker-pool`, paired `--baseline`/`--baseline-env`) and `iris-forge --manylinux wheels --sandbox bwrap --auditwheel-plat manylinux_2_34_x86_64 --skip-existing` | Fast parallel screening, portable `manylinux_2_34` wheels; always keep baseline & candidate on identical hardware/pool |

## Iteration Workflow

Work runs in a repeating 4-phase loop (`reflect & analyze → cleanup → speedup → commit`):

1. **Reflect & analyze**: Profile the 16-app suite (`perf record`/`perf stat`, live JIT asm via
   `-X jit_perf_map`) and run `lint_static.py --strict` plus review lanes from
   [lint/catalog.yaml](lint/catalog.yaml) (`interfaces`, `meta`, `complexity`,
   `confidence_floor: 0.75`).
2. **Cleanup**: Land high-signal correctness, soundness, and layering fixes per
   [design/coding-guide.md](design/coding-guide.md) before stacking new optimizations.
3. **Speedup**: Execute disjoint units in parallel worktrees, iterating locally on unit tests and
   the fast 8-benchmark core ([design/measurement.md](design/measurement.md)), then verifying on
   the full 16-app + 29-kernel suites.
4. **Commit, qualify & fuzz (defer packaging until final release)**: Run the
   32-worker `iris-forge` 3-mode stdlib sweep (`PYTHONMALLOC=debug`),
   `lint_static.py --strict`, `check_header_deps.py`, `check_bolt_layout.py`,
   and 30-minute Opus/Astra differential fuzz hunts **before** cutting any
   release packages; update [STATUS.md](STATUS.md) and advance the local
   golden. Full `manylinux_2_34` BOLT tarballs, 71-wheel builds, R2 syncs, and
   site/blog deploys run only when shipping a final release.

## Git & Local Golden Tagging

- **Local-only golden policy**: Fast-forward the local golden branch and tag locally:
  ```bash
  git branch -f pyjit/golden HEAD
  git tag pyjit-golden-YYYYMMDD-NAME HEAD
  ```
  Do **not** run `pyjit/tools/promote.py` or `git push` unless remote promotion is explicitly
  re-enabled.
- **History hygiene**: Never amend or rebase published commits; land fixes as new commits; no
  co-author trailers.
- **Coordinator ownership**: The coordinator owns integration merges onto `pyjit/tj95`, merged
  qualification, [STATUS.md](STATUS.md) updates, and commits to the docs checkout.
