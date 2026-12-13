# Roadmap

Forward-looking workstreams from the current golden (`6a6a4fe37f1`, `0.5680×` / `1.76×` faster on
the 16-app real-world suite under Clang 21 ThinLTO+PGO; see [STATUS.md](STATUS.md)) toward the
`<0.50×` (`2.0×`) full-suite target and complete ecosystem readiness.

```mermaid
flowchart LR
    Now["Current Golden (0.5680x / 1.76x, 89 wheels)"] --> Perf["1. Final ~10% to 2x (0.50x)"]
    Now --> Compile["2. Compile-Time & Cold Import"]
    Now --> Rop["3. .rop Unification Wave 2+"]
    Now --> Eco["4. Ecosystem & jaxlib"]
    Now --> Bench["5. Containerized Real-World Benchmarks"]
    Perf --> Target["Release Target (<0.50x, Full Ecosystem)"]
    Compile --> Target
    Rop --> Target
    Eco --> Target
    Bench --> Target
```

## Active Workstreams

### 1. Close the Final ~10% to `<0.50×` (`2.0×` Full 16-App Suite)

Core 8 is at `0.5236×–0.5344×` and ALL 16 is at `0.5680×` under Clang 21 ThinLTO+PGO. Reaching
`<0.50×` across all 16 apps targets the remaining non-irreducible cycles:

- **Register-pressure & L1i tightening**: Refine Method JIT callee-saved pinning, cross-block carry
  selection, and hot/cold block splitting to cut spill traffic and L1i misses in large functions
  (`docutils`, `sympy_expand`, `html5lib`).
- **Call & attribute C tails**: Add 2-way inline attribute PICs with a fast non-data-descriptor
  path and 1–2 arg native call PICs to reduce polymorphic C-call/getattr overhead.
- **Dict & container fast paths**: Borrowed-key `dict_lookup_general[_slow]`, broader PEA sinking
  for short-lived containers (`zip`/2-tuples), and clean-page / frozen-import Gen-2 GC skip
  (reducing explicit `gc.collect()` pauses in workloads like Zephyr shuffle).

### 2. Compile-Time Slimming & Cold-Import Latency

- **On-the-fly RegCFG lowering**: Defer full register-CFG lowering of imported `CO_OPTIMIZED`
  functions until first call to shrink cold-import latency (`import zephyr` / multi-package stacks).
- **Compiler pass diet**: Trim Method JIT frontend/pass overhead on medium functions that warm up
  but execute briefly (`argparse_many_optionals`, `docutils`).
- **Optional BOLT binary layout**: Evaluate BOLT post-link layout on top of Clang ThinLTO+PGO once
  algorithmic hot-code wins plateau.

### 3. `.rop` Unification Wave 2+

Continue retiring hand-coded C specialization emitters in favor of single-source `.rop`
declarations shared identically across the interpreter, Method JIT, and Trace JIT:

- **Wave 2**: Add `Call.BoundMethod1` / `Call.BoundMethod3` template expansion and migrate
  `list.pop()` and `dict.get()` to declarative `.rop` bindings.
- **Wave 3**: Move `builtins.Isinstance` (and remaining `intrinsics.def` entries) into `.rop`
  templates, shrinking `Python/jit/ir/intrinsic_emit.c` and `Python/jit/method/special_*.c`.

### 4. Ecosystem Ports & Extension Story

- **Complete CPU `jaxlib` (`0.12.0`)**: Finish the staged Bazel 9.2.0 build in `pyjit-ports-bazel`
  (currently `654/654` smoke actions verified) and validate end-to-end JAX/Marin workloads.
- **Expand containerized wheel coverage**: Add remaining ML/scientific packages as needed using the
  minimal-privilege `pyjit-ports-{base,fortran,bazel}` builders ([ports/README.md](ports/README.md)).
- **Opaque-handle extension API**: Evaluate a maintained opaque-handle (HPy-style) extension layer
  once the core value API settles ([design/extension-api.md](design/extension-api.md)).

### 5. Real-World Containerized Benchmarking

- Expand reproducible, containerized benchmarks across ported ecosystem workloads (dataframes,
  serialization, HTTP/async, scientific compute, Zephyr shuffle) to track PyJIT vs upstream CPython
  beyond the 16-app pyperformance suite.

## Intentionally Deferred / Out of Scope

- **Separate LIR tier** and **inline short strings**: Deliberately skipped; current `_PyJitIR` +
  shared x86-64 backend and compact ASCII fast paths deliver strong density without a second IR.
- **Free-threaded (`Py_GIL_DISABLED`)** and **32-bit builds**: Out of scope for the current
  64-bit NaN-boxed `PyValue` architecture.
- **Non-x86-64 backends**: Generic/target layering (`Python/jit/target/` vs `backends/x86_64/`) is
  strictly enforced by static lint so an AArch64 backend can be added cleanly later, but x86-64
  Linux is the sole active target.
