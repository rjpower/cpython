# PyJIT CPython Divergence Contract

This document is the authoritative prose specification for intentional, bounded
divergences between PyJIT and upstream CPython. It is synchronized 1:1 with the
machine-checkable manifest `Lib/test/pyjit_divergences.toml` in the runtime tree
and enforced in CI by `Tools/pyjit/check_divergences.py` and in tests/fuzzers by
`Lib/test/support/pyjit_divergence.py`.

**Default policy (`default_action = "fail"`):** Every difference between PyJIT
and upstream CPython is treated as a bug unless it matches **exactly one**
`status = "accepted"`, `tier = "B"` entry registered in both this document and
`Lib/test/pyjit_divergences.toml`, and every non-negotiable invariant of that
entry holds.

## Core Invariant: Zero Internal Waivers

Every PyJIT execution tier MUST agree 100% raw with **zero waivers**:

- Register-IR interpreter (`PYTHON_JIT=off`)
- Method JIT (`PYTHON_JIT=on`, `PYTHON_JIT=always`)
- Trace JIT (`PYTHON_TRACE=on`, `PYTHON_TRACE=always`, `PYTHON_TRACE=exits`,
  `PYTHON_TRACE=deopt`)

Any observable difference between two PyJIT execution modes — even within an
area covered by a Tier-B entry below — is always a hard failure. A divergence
from upstream CPython is permitted only when all PyJIT tiers agree identically.

## Tier-A Non-Negotiables (Never Waived Against CPython)

The following surfaces are mandatory CPython-faithful contracts and may never be
waived in the manifest, unit tests, or differential fuzzers:

- **Language and control-flow semantics:** Runtime values, equality and hashing,
  exception instances, `__cause__` and `__context__` chaining, tracebacks
  (frames and line numbers), `try` / `except` / `except*` / `finally`, `with` /
  `async with` (`__enter__`, `__exit__`, `__aenter__`, `__aexit__`), generator
  and coroutine `send` / `throw` / `close`, and explicit object ownership.
- **Observer event semantics after activation:** `sys.monitoring` and
  `sys.settrace` event kind, multiplicity, tool routing, and causal ordering on
  every register-IR word following observer activation — including dynamic
  activation from `__del__`, weakref callbacks, and C callbacks such as
  `sorted(key=...)`.
- **`coverage.py` contract:** `LINE` line numbers (including lines whose
  bytecode lowers without a dedicated register-IR op, such as `try:`, `pass`, and
  `else:`), and `BRANCH_LEFT`, `BRANCH_RIGHT`, and `JUMP` source and destination
  offsets matching `code.co_branches()`.
- **Debugger jump safety ceiling and ordinary jumps:** PyJIT **never** accepts a
  `frame.f_lineno` jump that upstream CPython rejects. Ordinary `pdb` and
  `sys.settrace` jumps remain accepted with upstream semantics, and any refused
  jump leaves frame, exception, and context-manager state unmodified.

## Tier-B Accepted Divergences

| ID | Category | Normalizer | Summary |
| --- | --- | --- | --- |
| `DIV-MON-001` | `monitoring` | `mon_word_offset` | Word-granular exception and monitoring byte offsets within the same semantic register-IR word |
| `DIV-JUMP-001` | `frame_jump` | `jump_conservative_refusal` | Conservative `ValueError("PyJIT DIV-JUMP-001: ...")` refusal of exotic cross-scope `frame.f_lineno` jumps |
| `DIV-VAL-001` | `value_representation` | `inline_scalar_identity` | `id()`, `is`, `sys.getrefcount()`, and `gc.get_referents()` on inline unboxed `int51` and `float` values |
| `DIV-GC-001` | `gc_finalization` | `gc_and_teardown_order` | Cyclic GC collection timing and function-exit local-variable `__del__` teardown slot order |
| `DIV-LIMIT-001` | `ir_limits` | `ir_slot_limit` | Per-function register-IR local/slot ceiling (`IR_MAX_SLOTS = 4095`) |

### `DIV-MON-001` — Word-granular exception and monitoring byte offsets

- **Tier / Status:** `B` / `accepted`
- **Category:** `monitoring`
- **Normalizer:** `mon_word_offset`
- **Scope:** Byte offsets reported for exception-class `sys.monitoring` events
  (`RAISE`, `RERAISE`, `PY_UNWIND`, `PY_THROW`, `EXCEPTION_HANDLED`,
  `STOP_ITERATION`, and `C_RAISE`) within the same semantic register-IR word or
  inline cache span.
- **Upstream CPython:** Reports stack-bytecode offsets that reflect CPython's
  `CACHE`-unit layout and `next_instr - 1` pointer arithmetic.
- **PyJIT:** Reports the register-IR word's published `co_code` byte offset
  (`_PyCode_WordOffset(code, word)`), which may differ from CPython's offset
  within the same semantic register-IR word / inline cache span.
- **Still holds (non-negotiable invariants):**
  - 100% mode-consistent across every PyJIT tier (zero internal waivers).
  - Identical event kind, event count, ordering, code object, source line
    (`co_lines()`), semantic register-IR word, and exception identity.
  - Reported offset is an even integer within `[0, len(co_code))`.
  - Never applies to `LINE`, `BRANCH_LEFT`, `BRANCH_RIGHT`, `JUMP`, `PY_START`,
    `PY_RETURN`, or other non-exception monitoring events.
- **Rationale:** Register-IR lowering fuses stack operations and omits CPython
  inline `CACHE` entries; emulating sub-word cache-unit offset arithmetic adds
  brittle runtime bytecode scans with no semantic benefit to Python code or
  mainstream tools.

### `DIV-JUMP-001` — Conservative refusal of exotic cross-scope `frame.f_lineno` jumps

- **Tier / Status:** `B` / `accepted`
- **Category:** `frame_jump`
- **Normalizer:** `jump_conservative_refusal`
- **Scope:** `frame.f_lineno` assignments attempting exotic cross-scope
  transfers:
  - sibling `with` body to sibling `with` body;
  - sibling `async with` body to sibling `async with` body;
  - sibling `except*` handler to sibling `except*` handler;
  - `FOR_ITER` loop header forward into the loop body or `else` clause;
  - re-entrant `warnings.showwarning` self-redirect loops triggered while
    handling an unbound-local `RuntimeWarning` during an active `f_lineno`
    assignment.
- **Upstream CPython:** Accepts certain sibling `with` / `async with`,
  `except*`, and `FOR_ITER` jumps because CPython's jump validator checks
  physical evaluation-stack depth rather than semantic owner identity, and
  re-enters on `warnings.showwarning` redirects (which can corrupt frame state
  or crash CPython).
- **PyJIT:** Conservatively refuses these jumps by raising
  `ValueError("PyJIT DIV-JUMP-001: ...")` rather than fabricating register
  ownership or re-proving across a re-entrant warning redirect.
- **Still holds (non-negotiable invariants):**
  - Refusal raises `ValueError` carrying the exact `"PyJIT DIV-JUMP-001:"`
    message prefix.
  - Refusal is completely atomic: frame PC, locals, exception stack, and active
    context managers remain unmodified, and continuing execution matches a
    control run where the jump was not attempted.
  - PyJIT never accepts a jump that upstream CPython rejects.
  - Ordinary `pdb` and `sys.settrace` jumps remain accepted with upstream
    semantics.
- **Rationale:** Register-IR frames track explicit value ownership per slot
  rather than untyped stack slots. Conservatively refusing jumps that require
  fabricating unentered context-manager, iterator, or `ExceptionGroup` owners
  preserves memory safety and atomic frame state.

### `DIV-VAL-001` — Inline unboxed `int51` and `float` identity and introspection

- **Tier / Status:** `B` / `accepted`
- **Category:** `value_representation`
- **Normalizer:** `inline_scalar_identity`
- **Scope:** `id()`, `is`, `sys.getrefcount()`, and `gc.get_referents()` results
  on inline NaN-boxed 51-bit signed integers (`int51`) and unboxed IEEE-754
  `float` values.
- **Upstream CPython:** Heap-allocates `int` (outside the small-int cache) and
  `float` objects with persistent `PyObject*` addresses, reference counts, and
  container referent edges.
- **PyJIT:** Stores `int51` and `float` values inline inside 8-byte NaN-boxed
  `PyValue` words; materializing a `PyObject*` view for introspection APIs does
  not preserve CPython's heap-allocation identity, refcount, or referent
  counts.
- **Still holds (non-negotiable invariants):**
  - Value equality (`==`), ordering, arithmetic, hashing (`hash()`), and
    `type()` are 100% CPython-faithful.
  - Distinct computed NaN values remain distinct (no unsound NaN collapsing).
  - Non-inline heap objects preserve normal Python identity semantics.
- **Rationale:** Canonical 8-byte NaN-boxed `PyValue` words eliminate heap
  allocation and reference-counting traffic for small integers and floats.
  Python's data model does not specify object identity for immutable numbers.

### `DIV-GC-001` — Cyclic GC timing and function-exit local teardown `__del__` order

- **Tier / Status:** `B` / `accepted`
- **Category:** `gc_finalization`
- **Normalizer:** `gc_and_teardown_order`
- **Scope:**
  - When unreachable reference cycles are collected relative to allocation
    thresholds under PyJIT's headerless mimalloc-backed cyclic GC.
  - The relative order in which local-variable `__del__` finalizers run when a
    frame exits and retires its register slots.
- **Upstream CPython:** Triggers cyclic collection on CPython's generational
  container counters and clears frame locals in CPython's fixed `localsplus`
  slot order.
- **PyJIT:** Runs cyclic collection at polls and `gc.collect()` using mimalloc
  GC heaps and card marks, and retires frame slots according to register-IR
  slot layout.
- **Still holds (non-negotiable invariants):**
  - Non-cyclic immediate reference-counted destruction remains synchronous at
    word drain boundaries (see
    [design/lifetimes-and-language-semantics.md](design/lifetimes-and-language-semantics.md)).
  - Every finalizer runs at most once per object on the releasing thread.
  - Reachable objects are never collected.
  - On frame exit, the exact set and multiplicity of finalized objects match
    upstream CPython; only the slot teardown permutation may differ.
- **Rationale:** Python's data model explicitly leaves cyclic GC timing and
  unspecified local teardown ordering to the implementation; programs requiring
  deterministic teardown order use `with` or `try`/`finally`.

### `DIV-LIMIT-001` — Per-function register-IR slot ceiling (`IR_MAX_SLOTS = 4095`)

- **Tier / Status:** `B` / `accepted`
- **Category:** `ir_limits`
- **Normalizer:** `ir_slot_limit`
- **Scope:** Functions whose register-IR assembly requires more than
  `IR_MAX_SLOTS = 4095` distinct local variables and temporaries.
- **Upstream CPython:** Allows functions with more than 4095 fast locals via
  `EXTENDED_ARG` indexing into `localsplus`.
- **PyJIT:** Encodes register slot indices in 12-bit instruction operands
  (`IR_MAX_SLOTS = 4095`) and fails assembly cleanly with
  `RuntimeError("too many local variables and temporaries in function (needs N slots, limit 4095)")`.
- **Still holds (non-negotiable invariants):**
  - Functions requiring `<= 4095` slots assemble and execute normally.
  - Exceeding the ceiling raises a clean `RuntimeError` naming the `4095` limit
    without crashing, leaking, or corrupting interpreter state.
- **Rationale:** Fixed 12-bit slot operands keep register-IR words compact and
  bound frame metadata tables across the interpreter, Method JIT, and Trace JIT.

## Dual-Layer Differential Oracle and CI Enforcement

1. **Manifest and documentation parity (`Tools/pyjit/check_divergences.py`):**
   - Validates `Lib/test/pyjit_divergences.toml` schema (`default_action = "fail"`,
     `internal_pyjit_waivers = false`, every entry has `id`, `status = "accepted"`,
     `tier = "B"`, `category`, `rationale`, `scope`, `normalizer`,
     `removed_symbols`, and `tests`).
   - Verifies 1:1 ID parity between `Lib/test/pyjit_divergences.toml` and this
     document when invoked with `--docs-md`.
   - Scans runtime sources to verify that every symbol recorded in
     `removed_symbols` stays deleted and cannot silently return.
2. **Dual-layer differential oracle (`Lib/test/support/pyjit_divergence.py`):**
   - **Internal layer (PyJIT vs PyJIT):** Compares all PyJIT execution tiers
     raw with zero waivers. Any mismatch is an immediate hard failure.
   - **External layer (PyJIT vs CPython):** Applies only exact, ID-keyed single
     matchers with zero fuzzy tolerances. A diff passes only when exactly one
     accepted Tier-B matcher matches and all of its invariants hold; zero
     matches or multiple overlapping matches fail loudly, and every match
     increments per-ID normalizer-fire telemetry.
