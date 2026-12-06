# PyJIT Architecture, Hardware/Generic Boundary & V8 Comparison

> Ground-truth architectural walkthrough of PyJIT at `pyjit/golden` (`61b234ba6e1`), comparing our abstractions against V8 (Ignition / Sparkplug / Maglev / TurboFan) and defining the **Track 0** emitter/backend unification.

---

## 1. End-to-End Component Architecture & Interfaces

PyJIT is a **4-tier execution engine** generated from a single `.rop` specification DSL (`Python/register_ops/*.rop`):

```mermaid
flowchart TD
    BC["CPython Bytecode Flowgraph"] -->|" _PyRegCfg_Build() "| REG["Layer 0: Register CFG Compiler<br/>regcfg*.c -> _PyCodeExec + _PyFbBlock"]

    ROP["Single .rop DSL<br/>Python/register_ops/*.rop"] -->|" Tools/cases_generator/rop_*.py "| GEN["Generated Tables<br/>_PyTraceTpl, _PyTrace_Ops, _PyTrace_Fields, _PyTrace_Machine"]

    REG --> EVAL["Layer 1: Tail-Calling Evaluators<br/>ceval_normal.c / ceval_observing.c"]
    GEN --> EVAL
    EVAL <-->|" _PyFbHeader / _PyFbAttr / _PyFbPoly "| SPEC["Adaptive Specializer<br/>specialize.c, specialize_attr.c, specialize_call.c"]
    SPEC -->|" _PyJit_MarkWordChanged / MissReached "| TIER["Tiering & Lifecycle<br/>jit.c"]

    EVAL -->|" _PyJit_TryEnter / Event (warmup=1024) "| MJ["Layer 2A: Method JIT (Flat-CFG SSA)<br/>method_plan.c -> method_expand.c -> method_inline.c -> method_codegen.c"]
    GEN --> MJ

    MJ -->|" Jump.Warm OSR counter == 0 (t_loop=500) "| TMAN["Trace Manager & Policy<br/>trace_manager.c, trace_policy.c, trace_tree.c"]
    TMAN -->|" _PyEval_EnterObserving "| REC["Trace Recorder<br/>trace_record.c -> _PyTraceLog"]
    REC -->|" _PyTrace_CompileLog() "| TOPT["Layer 2B: Trace JIT (Linear SSA)<br/>trace_loop.c, trace_expand*.c, trace_vframe.c, trace_pass.c"]
    GEN --> TOPT

    MJ -->|" _PyTraceIR per MJBlock "| BACK["Layer 3: Shared Target-Neutral Backend<br/>trace_alloc.c (regalloc), trace_abi.c (C ABI), trace_backend.c"]
    TOPT -->|" Linear _PyTraceIR + Snapshots "| BACK

    BACK -->|" _PyTraceTarget_* / _PyJitTarget_* / _PyMethodTarget_* "| X64["Layer 4: x86-64 Target Backend<br/>trace_x64_emit.h, trace_x64_lower.c, trace_x64.c, method_x64.c"]
    X64 --> MEM["Layer 5: Shared Runtime Infra<br/>jit_memory.c (512 MiB W^X), jit_unwind.c (.eh_frame/GDB), jit_config.c, jit_log.c"]
```

*(Note: diagram arrows show primary data/control flow; both Method JIT and Trace JIT converge on the exact same Layer 3 regalloc/ABI/lowering pipeline and Layer 5 memory/unwind/config/log infrastructure.)*

### Component Interface Contract

| Boundary | Header / Owner | Core Types & Entry Points |
|---|---|---|
| **Bytecode → RegCFG** | [pycore_regcfg.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Include/internal/pycore_regcfg.h), [pycore_ir.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Include/internal/pycore_ir.h) | `_PyRegCfg_Build()`, `_PyCodeExec`, packed 64-bit `_PyIRWord[]`, contiguous `_PyFbBlock` |
| **`.rop` DSL → Evaluators & JITs** | `Python/generated_trace_templates.h`, [pycore_trace_ir.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Include/internal/pycore_trace_ir.h) | `_PyTraceTpl`, `_PyTrace_Ops[]` (effects/reentry/writes), `_PyTrace_Fields[]`, `_PyTrace_Machine[]` |
| **Evaluator ↔ Specializer** | [pycore_feedback.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Include/internal/pycore_feedback.h), [specialize.c](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Python/specialize.c), [specialize_attr.c](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Python/specialize_attr.c) | `_PyFbHeader`, `_PyFbAttr`, `_PyFbCall`, `_PyFbPoly`, `_PySpec_FbHasMissed()`, `_PyJit_MarkWordChanged()` |
| **Evaluator ↔ Tiering** | [pycore_jit.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Include/internal/pycore_jit.h), [jit.c](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Python/jit.c), [ceval_tail.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Python/ceval_tail.h) | `_PyJitUnit`, `_PyJit_TryEnter()`, `_PyJit_Event()`, `_PyJit_WarmBackedge()`, `_PyEval_Jit{Dispatch,Diverted,Miss,TraceHot}` |
| **Tiering ↔ Method JIT** | [pycore_method_jit.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Include/internal/pycore_method_jit.h), [method_jit_internal.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Python/method_jit_internal.h) | `_PyMethodJit_Compile()`, `_PyMethodPlan_Build()`, `_PyMethodJit_Divert{Word,All}()`, `MJMethod`, `MJBlock` |
| **Method JIT ↔ Trace JIT** | [pycore_trace.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Include/internal/pycore_trace.h), [trace_policy.c](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Python/trace_policy.c) | `_PyTraceSite`, `_PyTraceSlot`, `_PyTrace_Hot()`, `_PyTrace_UnitTransition()`, `_PyTrace_Exit()` |
| **Shared Backend ↔ x64 Target** | [pycore_trace_target.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Include/internal/pycore_trace_target.h), [method_jit_internal.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Python/method_jit_internal.h) | `_PyTraceCodegen`, `_PyTraceAlloc_*`, `_PyTraceTarget_*`, `_PyJitTarget_*`, `_PyMethodTarget_*` |
| **Backends ↔ Memory & Unwind** | [pycore_jit_memory.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Include/internal/pycore_jit_memory.h), [pycore_jit_unwind.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Include/internal/pycore_jit_unwind.h) | `_PyJitCode`, `_PyJitMemory_{Alloc,Seal,Unseal,Patch,Free}`, `_PyJitUnwind_{WriteStandardFrame,Register,Deregister}` |

---

## 2. Shared Code Memory, Patching, Unwind & Perf (`jit_memory.c` + `jit_unwind.c`)

**Yes — code memory, W^X sealing, patching, and DWARF/GDB/perf registration are 100% shared** across Method JIT units, Trace JIT roots/sides, Trace fast-link trampolines, and unsealed RW OSR counter pages:

- **512 MiB Near-Text Reservation ([jit_memory.c](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Python/jit_memory.c))**: Uses `dl_iterate_phdr` to find `libpython`'s `[text_low, text_high)` and reserves one 512 MiB `PROT_NONE` region within ±2 GiB (`MAX_SPAN = 2 GiB - 1 MiB`) so every `rel32` `call`/`jmp` directly reaches any C runtime helper without PLTs or indirect calls.
- **Two-Tier Allocator**: Large requests (`>= 4 KiB`) take contiguous whole pages (`PAGE_WHOLE`); smaller requests pack 16-byte-aligned blocks into 4 KiB `JitSlab` pages across 8 size-class buckets with coalescing free lists and per-granule `unsealed_bits[]`.
- **Strict W^X + Reclamation**: `_PyJitMemory_Seal()` transitions pages `RW → RX` once `rw_count == 0`; `_PyJitMemory_Patch()` flips `RX → RW → memcpy → RX` under `memory.lock`; freeing empty slabs/pages issues `madvise(MADV_DONTNEED)` + `mprotect(PROT_NONE)`.
- **Unwind & Profiling ([jit_unwind.c](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Python/jit_unwind.c))**: Encodes DWARF `.eh_frame` (CIE + FDE) inline after code, registers with libgcc `__register_frame()`, synthesizes an in-memory `ET_DYN` ELF for GDB's JIT interface (`__jit_debug_register_code`), and writes `/tmp/perf-PID.map` when `-X jit_perf_map` is enabled.

```mermaid
sequenceDiagram
    participant Tier as Method or Trace Backend
    participant Asm as Codegen / Unwind Buffer
    participant Mem as jit_memory.c (512 MiB Near-Text)
    participant Unw as jit_unwind.c (libgcc + GDB + perf)

    Tier->>Asm: Emit instructions, labels, fixups, CFI rows
    Tier->>Unw: _PyJitUnwind_WriteStandardFrame(buf, bound, code_len)
    Tier->>Mem: _PyJitMemory_Alloc(aligned_code + eh_size) [RW]
    Tier->>Mem: memcpy code + FillTrap pad + resolve fixups + memcpy .eh_frame
    Tier->>Mem: _PyJitMemory_Seal(&code) [RW -> RX]
    Tier->>Unw: _PyJitUnwind_Register(&unwind, &code, frame_off, name)
    Note over Tier,Mem: Runtime OSR link / body-gate divert / test arm
    Tier->>Mem: _PyJitMemory_Patch(at, bytes, len) [RX -> RW -> RX]
    Note over Tier,Mem: Safe deferred reclaim (no active frames in code)
    Tier->>Unw: _PyJitUnwind_Deregister(&unwind)
    Tier->>Mem: _PyJitMemory_Free(&code) [MADV_DONTNEED -> PROT_NONE]
```

**Minor inconsistency to unify in Track 0**: Code placement (`copy + FillTrap + fixups + .eh_frame + Seal + Register`) is currently duplicated 3 times across `method_codegen.c:834-923`, `trace_backend.c:1100-1155`, and `trace_x64.c:949-984` (and fast-link trampolines skip `.eh_frame` registration).

---

## 3. Brutally Honest Diagnosis: Hardware vs Generic Boundary (`trace_x64` vs `method_x64`)

Your suspicion was **spot-on**: we achieved clean *target-name hygiene* in Neon (zero `R12`/`0xE9` in generic `.c` files), **but we never built a true tier-agnostic `JitAsm` + `MacroAssembler` layer**. Instead, `trace_x64.c` was built first for traces, and Method JIT bolted onto `_PyTraceCodegen` with a parallel `method_x64.c`.

### The 6 Architectural Seams Today

1. **`_PyTraceCodegen` is a 40+ field god-struct** ([pycore_trace_target.h](file:///home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95/Include/internal/pycore_trace_target.h)): mixes raw assembler state (`code`, `labels`, `fixups`, `cfi`, `zone`), per-block IR & regalloc (`ir`, `loc`, `live`, `holds`), constant pool, stack geometry, trace-only exit/loop fields, and method-only overrides (`method_jit`, `tpl_off`, `pinned_thread/frame`).
   - Forces `method_codegen.c:bind_block_codegen()` to **swap 12–17 fields before every basic block**.
   - Forces `trace_x64.c:_PyTraceTarget_LinkExit()` to fabricate a dummy half-initialized `_PyTraceCodegen` just to emit a 40-byte trampoline.
   - Forces `jit_unwind.c` to depend on `_PyTraceCodegen` instead of a clean assembler struct.
2. **Tier-agnostic patching lives inside `trace_x64.c`**: `_PyJitTarget_PinnedThreadReg/FrameReg` (Method-only), `_PyJitTarget_DivertEntry/Gate` (Method-only), `_PyJitTarget_*OsrSite` (Method↔Trace bridge), and `_PyJitTarget_FillTrap` all sit in `trace_x64.c:1000-1178`, while `method_x64.c:32-33` re-declares `MJ_PIN_TSTATE = R12` / `MJ_PIN_FRAME = R13`.
3. **Duplicated x64 runtime primitives**:
   - Callee-saved `saved_registers()` is copy-pasted **3 times** (`trace_x64.c:428`, `method_x64.c:77`, `method_codegen.c:156`).
   - Prologue/epilogue push/pop + CFI loops are duplicated between `trace_x64.c:520-560` and `method_x64.c:143-243`.
   - Caller-saved register spill/restore for cold-close stubs is duplicated between `trace_x64_lower.c:844-872` and `method_x64.c:248-277`.
4. **`trace_x64_emit.h` leaks raw x86 opcodes & ModRM digits**: callers still write `rr(c, 0x85, ...)`, `alu_imm(c, 5, RSP, ...)`, `shift_imm(c, 4, ...)`, `inc_dec_mem(c, 1, ...)`, `sse_rr(c, 0x66, 0, 0x2E, ...)` instead of typed assembler/MacroAssembler methods (`x64_test_rr`, `x64_sub_imm`, `x64_shl_imm`).
5. **`method_x64.c` owns generic CFG lowering**: `emit_cases_terminator()` (`method_x64.c:527-635`) is ~90% target-agnostic (nearly identical to `trace_backend.c:lower_call`), living in `method_x64.c` only because of two raw `store`/`MOVSD_STORE` lines writing `payload_slot` to `tpl_off`.
6. **Method-JIT memory/slot hacks still leak into shared IR & `trace_x64_lower.c`**:
   - `trace.Slot(0)` is overloaded under `if (c->method_jit)` (`trace_x64_lower.c:1011`) to return `rsp + tpl_off - offsetof(PyDictValues, values)`.
   - `method_expand.c:1322-1499` still spoofs unrelated fields (`InlineValues_values`, `AttrEntry_type_version`, `AttrEntry_index`, `Frame_disturbed`) via negative-offset `obj.AddressAt`, forcing blanket EBB cache flushes.

### Current vs Target Emitter Boundary (Track 0)

```mermaid
flowchart LR
    subgraph Current["Current Blurred Boundary"]
        direction TB
        MC1["method_codegen.c"] --> MX1["method_x64.c<br/>(dups prologue, epilogue,<br/>cold-close, cases-call)"]
        TB1["trace_backend.c"] --> TX1["trace_x64.c<br/>(trace ABI + ALL _PyJitTarget_*<br/>patching + dups prologue)"]
        CG1["_PyTraceCodegen (40+ field god-struct)<br/>12-field swap per block"] --> EMIT1["trace_x64_emit.h<br/>(leaks raw 0x85/alu_imm digits)"]
        MX1 --> CG1
        TX1 --> CG1
        TL1["trace_x64_lower.c<br/>(5x if method_jit + Slot(0) hack)"] --> CG1
    end

    subgraph Target["Target V8-Style Layered Boundary (Track 0)"]
        direction TB
        MC2["method_codegen.c<br/>(incl. generic cases-call)"] --> MA["Thin Method Adapter<br/>method_x64.c<br/>(direct dispatch, OSR, entries)"]
        TB2["trace_backend.c"] --> TA["Thin Trace Adapter<br/>trace_x64.c<br/>(ABI tables, exit stubs, fast-link)"]
        LOWER2["trace_x64_lower.c<br/>(shared MACHINE isel,<br/>clean mem/tpl ops)"] --> MASM
        MA --> MASM["Shared x64 MacroAssembler<br/>jit_x64_masm.c<br/>(Prologue/Epilogue/CFI, CallerSave,<br/>ALL _PyJitTarget_* patching)"]
        TA --> MASM
        MASM --> ASM["Pure Typed Assembler<br/>jit_x64_asm.h + _PyJitAsm<br/>(code, labels, fixups, CFI, Place)"]
    end
```

---

## 4. How the JIT Reasons About Attribute Lookup (`obj.attr`) Across All 4 Tiers

```mermaid
flowchart TD
    SRC["Python: obj.attr"] --> ROP["Tier 0: getattr.rop<br/>Single DSL -> evaluator C + _PyTraceTpl + _PyTrace_Ops effects"]
    ROP --> FB["Tier 1: _PyFbAttr + Py_SHAPES (specialize_attr.c)<br/>FB_COLD -> FB_MONO -> FB_POLY (2..4 rows in _PyFbPoly) -> FB_MEGA"]

    FB -->|" Method warm (1024) "| MJ_ATTR["Tier 2: Method JIT (method_expand.c / method_inline.c)"]
    MJ_ATTR -->|" GetAttr.Shape "| MJ_MONO["Compile-time MJRecipe (0 stack bytes)<br/>Guard IsObject + tp_version_tag + shape -> Load InlineValues[off]<br/>MJEbbState CSE across straight-line EBB"]
    MJ_ATTR -->|" GetAttr.PolyShape "| MJ_POLY["Branchless 4-way probe over _PyFbPoly.type_version[0..3]<br/>Priority-encoded idx -> shape check -> indexed slot load"]
    MJ_ATTR -->|" FB_MEGA (GetAttr.Generic) "| MEGA["C fallback: _PyValue_GetAttr()<br/>(NO global megamorphic cache yet!)"]

    FB -->|" Hot loop OSR (500) "| TJ_ATTR["Tier 3: Trace JIT (trace_expand / facts / mem / loop)"]
    TJ_ATTR --> TJ_OPT["Online rules: trace_facts (IsObject/Exact) + trace_mem (Load CSE/Forwarding)<br/>Loop peeling: invariant Type/Version/Shape + slot load hoisted before trace.Loop!<br/>Whole-trace: refcount cancellation + allocation sinking"]
```

- **Strength vs V8**: Authoring all ~15 `GetAttr` arms once in `getattr.rop` gives all 3 execution tiers identical semantics, effect metadata, and alias classes. Our Method JIT branchless 4-way `PolyShape` and Trace JIT peeled loop-invariant hoisting are competitive with V8's mono/poly paths.
- **Biggest Gap vs V8**: On `FB_MEGA` (>4 types), PyJIT drops all the way to C `_PyValue_GetAttr` (dict/MRO lookup every time). V8 handles megamorphic sites with a **fixed-size global `MegamorphicStubCache`** (probed inline in generated code by hashing `(Map, Name)` -> slot offset / handler) without calling into the C++ runtime — and without triggering trace thrashing!

---

## 5. V8 Compare & Contrast Summary

| Dimension | V8 (Ignition / Sparkplug / Maglev / TurboFan) | PyJIT (`tj95` @ `61b234ba6e1`) | Strategic Implication |
|---|---|---|---|
| **Emitter / Backend Layers** | Strict `Assembler` → `MacroAssembler` → tier `CodeGenerator` / `MaglevAssembler` | `_PyTraceCodegen` god-struct + `trace_x64_emit.h` + duplicated `trace_x64.c` / `method_x64.c` | **Track 0**: Extract `_PyJitAsm`, typed `jit_x64_asm.h`, shared `jit_x64_masm.c` & `_PyJitAsm_Place()` |
| **Code Memory & Patching** | `CodeSpace` + `WritableJitAllocation` (PKU/dual-map) + `RelocInfo` | 512 MiB near-text `mmap` + 16B slabs (`jit_memory.c`) + W^X `mprotect` + `.eh_frame`/GDB ELF | Our near-text slab allocator is already clean and fast; just unify the 3 code-placement callers into `_PyJitAsm_Place()` |
| **IR Sharing Across Tiers** | 3 separate compilers (Sparkplug template, Maglev CFG SSA, Turboshaft CFG SSA) | **1 `.rop` DSL** + shared `_PyTraceIR` + shared `trace_alloc.c` + shared `trace_x64_lower.c` | Huge maintainability advantage — protect it in Track 0 by adding clean `mem.Load`/`Store` + `trace.TplLoad`/`Store` ops and deleting `Slot(0)` / field spoofing |
| **IC & Megamorphic Lookup** | `Map` + `FeedbackVector` + inline `MegamorphicStubCache` | `Py_SHAPES` + `_PyFbAttr`/`_PyFbPoly` (2–4) + C `_PyValue_GetAttr` on `FB_MEGA` | Prime candidate to evaluate empirically in **Track B** (real-world `perf record` on `sqlalchemy`, `dulwich`, `django`, `mako`) |
| **Deopt & OSR** | `Deoptimizer` frame translation (`TranslationArray`) + OSR frame rewrite | Method JIT canonical-slot zero-reconstruct deopt + body gates; Trace JIT virtual-frame materialization + fast-link trampolines | Clean and robust; **Track A** fixes trace policy thrashing when polymorphic loops belong in Method JIT or megamorphic paths |

---

## 6. Track 0 Scope (Do Now Before Stage 5 Perf)

To leave an architecture we are genuinely proud of before starting Track A & Track B:

1. **Track 0-A (`_PyJitAsm` + Shared Placement + 3-Layer x64 Backend)**:
   - Extract pure **`_PyJitAsm`** (`zone`, `code`, `len`, `cap`, `labels`, `fixups`, `cfi`, `failed`, `msg`, `target_cache`, `written`) in `Include/internal/pycore_jit_asm.h` and unified **`_PyJitAsm_Place()`** (`Python/jit_asm.c`) replacing the 3 duplicated placement paths.
   - Split x64 cleanly into:
     - `Python/jit_x64_asm.h` — pure typed x86-64 encoder taking `_PyJitAsm *` (zero raw `rr(c, 0x85, ...)` / `alu_imm(c, 5, ...)` leaked to callers).
     - `Python/jit_x64_masm.c` — shared x64 `MacroAssembler` & runtime patching: ALL `_PyJitTarget_*` hooks moved out of `trace_x64.c`, single `saved_registers()`, unified prologue/epilogue/stack-probe+CFI, and unified caller-saved save/restore.
     - Thin `Python/trace_x64.c` (Trace ABI tables, moves, exit stubs, fast-link) and thin `Python/method_x64.c` (direct dispatch, OSR gates/trampolines, external entries), moving generic `emit_cases_terminator()` back into `Python/method_codegen.c`.
   - Shrink `method_codegen.c`'s 12-field `bind_block_codegen()` swap and update `jit_unwind.c` to take `const _PyJitAsm *`.
2. **Track 0-B (Clean IR Memory & Template-Slot Ops — Eliminating `Slot(0)` & Field-ID Spoofing)**:
   - Replace negative-offset `InlineValues.values`/`AttrEntry_type_version`/`Frame_disturbed` spoofing and the `if (c->method_jit)` `trace.Slot(0)` hack in `trace_x64_lower.c` with explicit, typed `trace.TplLoad`/`trace.TplStore` (or `mem.Load`/`mem.Store`) ops so `_PyTraceIR` and `trace_x64_lower.c` have clean semantics with zero Method-JIT workarounds.

> [!NOTE]
> **Explicitly deferred until after Track B `perf record` evidence**: Global `MegamorphicStubCache`, Method JIT cross-block regalloc, PKU/dual-map W^X, and AArch64 backend.
