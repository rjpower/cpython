# Register IR and its operation language

This page defines the register IR contract: the 8-byte executable words, the
`.rop` operation language in which every operation is written once, the shared
`_PyJitIR` operation metadata, and what the generator verifies.
[jit.md](jit.md) owns the execution tiers; [Status](../STATUS.md) owns
measurements.

| Page | Owns |
| --- | --- |
| This page | 8-byte words, `.rop` DSL, layouts, facts, effects, ownership, allocation failure, `_PyJitIR` op aspects |
| [jit.md](jit.md) | Interpreter, 2-tier Method JIT, Trace JIT, shared `_PyJitIR` |
| [Externs and the call backend](externs-and-call-backend.md) | Extern conventions, re-entry classes, SysV/tail ABIs, register manager, `.rop` bindings |
| [Call and frame lifetimes](call-and-frame-lifetimes.md) | Frame homes, calls, parked writes, finalizer queue, call feedback |
| [Lifetimes and language semantics](lifetimes-and-language-semantics.md) | Python lifetime requirements and runtime guarantees |
| [Handler and observer contract](handler-and-observer-contract.md) | Observation, points, and debugger transfers |

## One statement of semantics

Register families in `.rop` define every operation once. From them,
`Tools/cases_generator/rop_*.py` (`make regen-cases`) generates:
- the interpreter's C handlers (`Python/generated_rop_cases.c.h`) and metadata
  (`Python/generated_rop_*.h`, `Include/internal/pycore_rop_metadata.h`);
- the shared JIT op table (`Python/jit/generated/generated_jit_ops.h`,
  `Python/jit/generated/generated_jit_ops.c.h`), machine/x64/rule/pattern tables
  (`Python/jit/generated/generated_jit_{machine,x64,rules,patterns}.c.h`), views
  (`Python/jit/generated/generated_jit_views.h`), and arm templates
  (`Python/jit/generated/generated_jit_templates.h`) consumed by both the
  **Method JIT** and **Trace JIT**;
- module binding adapters and templates (`Python/generated_rop_bindings_*.h`)
  from `Python/bltinmodule.rop`, `Modules/mathmodule.rop`, and
  `Objects/listobject.rop`;
- the reference evaluator input (`Tools/cases_generator/rop_eval.py`).

Sources live in `Python/register_ops/*.rop` and shared rows in
`Python/register_ops/lib/*.rop`. Every arm, macro, and extern declares its
effects, ownership (`B` borrowed / `O` owned), guards, facts, feedback, and
resume points explicitly; the generator verifies them and infers none. Helpers
stay macros over visible primitives unless declared as reviewed externs.

## Producer path

```mermaid
flowchart TD
    SRC["Python source"] --> AST["AST and code generation (compile.c)"]
    AST --> SCFG["Optimized stack CFG (flowgraph.c)"]
    SCFG --> REG["Register CFG translation (Python/regcfg/{regcfg,translate,rules}.c)"]
    REG --> PASS["Register passes (Python/regcfg/passes.c: rename, copy-prop, store/truth simplify)"]
    PASS --> COMP["Liveness, slot compaction and verify (Python/regcfg/{compact,verify}.c)"]
    COMP --> ASM["Direct word and metadata assembly (Python/ir_assemble.c)"]
    ASM --> CODE["Code object (_PyCodeIR immutable words + co_fbinit)"]
    CODE --> EXEC["Lazy executing copy (Python/ir.c: make_exec -> _PyCodeExec)"]
```

`Python/compile.c` sequences stack CFG optimization,
`_PyCfg_OptimizedCfgToRegCfg()` (`Python/flowgraph.c`), `_PyRegCfg_Build()`
(`Python/regcfg/regcfg.c`), and direct IR assembly (`Python/ir_assemble.c`).
`co_code` and `.pyc` files retain upstream stack bytecode (transport level
`stack`); handler IDs are internal and dense.

Lowering invariants:
- The stack CFG supplies control flow, exception edges, and source locations;
  `Python/regcfg/translate.c` and `Python/regcfg/rules.c` assign virtual registers and
  explicit operands.
- Eligible local loads and result stores fold into consumers/producers without
  breaking reentrancy (a borrowed local is never snapshotted across a
  `runs_python` call).
- Hidden control flow, exceptional results, and call windows are explicit
  inputs/outputs. `Python/regcfg/verify.c` verifies every pass in debug builds and
  encoding invariants in all builds.
- `ir_assemble.c` directly emits words, `co_fbinit`, exception tables, and
  position/recovery records together in word-index coordinates.

## Levels, dialects, and body form

| Level | Dialects | Role |
| --- | --- | --- |
| Transport | `stack` | Upstream stack bytecode in `co_code` / `.pyc`, read only by the word builder |
| Instructions | `py` | Families (`py.GetAttr`), arms (`py.GetAttr.Shape`), and points (`py.GetAttr.Done`) |
| Bodies | `val`, `arith`, `obj`, `own`, `frame`, `fb`, `call`, `cf` | Arm and macro bodies, plus the core of `_PyJitIR` |
| Shared JIT | `mem`, `trace`, `x64` | Typed raw memory ops (`mem.*`), JIT/trace ops (`trace.*`), and x86-64 lowering (`lib/x64.rop`) |

Bodies are flat lists of typed SSA basic blocks parsed into `rop_model.Graph`
(`rop_syntax.py` / `rop_print.py` round-trip losslessly):

```
^entry outline:
  %fn_v = frame.Use fn : B
  %function_version = obj.FunctionVersion %fn_v, %fb : Bool
  cf.Check %function_version
  %space = frame.Space %thread, %fb : Bool
  cf.Check %space
  %c = frame.PushExact %thread, %frame, fn, args, %fb : NewFrame
  frame.Enter %c resume py.Call.Returned
```

Each arm has implicit `%thread`, `%frame`, and `%fb` values; block arguments
carry join values; macros see only their own `requires` and body. Each
primitive has two lowerings: C (for the interpreter) and `_PyJitIR` (for both
Method JIT and Trace JIT, where `cf`, `frame.Use`, and `frame.Publish` expand
to CFG/SSA).

### Body and shared JIT operations

- **`val`**: tag checks and conversions (`IsObject`, `BothInlineInt`,
  `BothInlineFloat`, `FloatOperands`, `IsTaggedIndex`, `AsObject`,
  `IntScaled`/`FromIntScaled`, `AsDouble`, `DoubleWord` [requires `val.NotNaN`],
  `FloatWord` [cold `nan`], `TagIndex`/`UntagIndex`, `Present`, `Same`).
- **`arith`**: exact-domain unboxed ops matching folder, C, and x86-64 (each
  machine-lowered op is differentially tested against C in
  `test_machine_lowerings`):

| Domain | Rule |
| --- | --- |
| `And`, `Or`, `Xor` | One integer scalar type |
| `Add`, `Sub`, `Mul` | 64-bit wrapping modulo `2^64` |
| `Shl`, `Shr` | 64-bit with constant shift `0..63` (`Shr` arithmetic) |
| `Eq`, `Ne`, `Lt`, `Le`, `LtU` | Bit equality (non-`F64`) and signed/unsigned order |
| `Scaled51` checked ops | `AddChecked`, `SubChecked`, `MulChecked`, `NegChecked`, `LshiftChecked`, `RshiftScaled`, `FloorDivChecked`, `ModScaled`, `FoldFromEnd`; out-of-int51 is a cold case |
| `F64` ops | IEEE doubles (`AddDoubles`, `SubDoubles`, `MulDoubles`, `DivDoubles`, `SqrtDouble`, `NegDouble`, `AbsDouble`, `Eq/Lt/LeDoubles`, `DoubleNonzero`, `IntToDouble`) |

- **`obj`**: typed layout access (`LoadField`, `StoreField`, `InitField`, `As`,
  `AddressAt`, `Allocate`, `Lock`/`Unlock`) and macros (`TypeIs`, `ShapeIs`,
  `IsExact`, `ListStep`, `TupleStep`, `RangeStep`).
- **`mem` & `trace.Tpl*`**: first-class width-explicit raw memory ops
  (`mem.Load{8,16,32,64}`, `mem.Store{8,16,32,64}`) and Method JIT template
  spill-slot ops (`trace.TplLoad`, `trace.TplStore`), classified by
  `_PyJitMemKind` (`FIELD`, `RAW`, `TPL`) in `Python/jit/ir/api/jit_ir.h` so JIT passes
  never spoof unrelated struct fields or overload `trace.Slot(0)`.
- **`own` & `frame`**: `own.{Dup,Close,Take,Evict,TakeRange}`;
  `frame.{Use,Publish,Allocate,Slot,EnterLinks,Enter,Depart,Disturbed,MarkDeparture}`.
- **`fb`, `call`, `cf`**: `fb.{Load,Recipe}` (constant-folded by JITs);
  extern calls including direct `METH_VALUE` `call.CValue0..4`
  ([externs](externs-and-call-backend.md)); control flow (`cf.Check`,
  `cf.Branch`, `cf.Match`, `cf.Goto`, `cf.Exit`, `cf.Miss`, `cf.Raise`,
  bounded `cf.Each`).

### Shared `_PyJitIR` operation aspects (`Python/jit/ir/api/jit_ir.h`)

The generator populates a bitmask of `_PyJIT_ASPECT_*` flags on every
`_PyJitOpInfo` row (queried via `_PyJitOp_*` predicates in `jit_ir.h`)
so Method JIT, Trace JIT, DCE, and verifiers never maintain duplicate op
switch tables:

| Aspect | Meaning |
| --- | --- |
| `GUARD`, `NEEDS_SNAP` | Op may side-exit; requires a valid snapshot / Method JIT guard target |
| `RC` | Reference-count op (`own.Dup`, `own.Close`) participating in RC elision |
| `HAS_IMM`, `CONCRETE_REP` | Carries a meaningful `imm` field; result rep is fixed (not `_PyJIT_REP_ANY`) |
| `DCE_ROOT`, `PINNED` | Must survive dead-code elimination; cannot be hoisted or reordered |
| `METHOD_ONLY`, `METHOD_FORBIDDEN`, `KERNEL_FORBIDDEN` | Enforces which JIT tier/mode may emit the op in `_PyJitIR_VerifyBlockStruct` |
| `LINK_WRITER`, `INLINE_CASES` | Writes frame links; Method JIT expands its `CASES` terminator inline |

## Speculation edges, layouts, facts, and effects

### Speculation edges and resume labels

Terminators (`cf.Branch`, `cf.Check`, ops/macros with `cases`) carry `Edge`
metadata: case name, target block or `miss`, and frequency (`likely`, normal,
`cold`). The verifier labels every edge **restartable** (no action, no
outstanding owner, no modified home; mandatory for `miss`) or **post-action**
(must reach a declared `py.F.Point` with no further action). In C, `cold`
emits `__builtin_expect` and `miss` tail-calls the generic arm; in JIT tiers,
untaken edges emit `trace.Guard` resuming before the word (restartable) or at
the declared point (post-action). `rop_verify.py --edges` audits every edge.

### Layouts (`lib/layouts.rop`)

C structs remain hand-written; `generated_rop_inline.h` static-asserts size,
C type, and member offsets for every declared field:

```
layout List : Object c PyListObject dealloc owns(items) {
  size: Size mutable c ob_base.ob_size;
  items: Ptr<Array<V>> mutable c ob_item;
}
```

| Field kind | Meaning |
| --- | --- |
| `V`, `B` | Owned or borrowed word; loading `V` gives an interior borrow killed by writes to that field |
| `Maybe<V>`, `Maybe<B>` | Same or vacant (`NULL`); unwrapped by `val.Present` / `val.OwnerPresent` |
| `Head` | Instruction head (`Frame.return_pc`), dies at reentry |
| `Ptr<L>`, `Own<Ptr<L>>`, `Inline<...>` | Pointers, owned pointees, and inline tails/structs |
| `G` | Version-guarded borrow (dies at reentry, not storable) |
| Scalars | `Bool`, `U8`/`U16`/`U32`/`U64`, `I8`/`I32`/`I64`, `F64`, `Size` |

Mutability is `init` (set once by `obj.InitField` or `alloc(... sets(...))`
before escape), `mutable`, `atomic`, `shared`, or `acquire`. `Frame` fields
add `virtual(...)` derivation clauses consumed by `Python/jit/trace/passes/vframe.c`.
Destructor classes (`leaf`, `owns(...)`, `custom(SYM)`) record release cost.
Storing to an owned field returns the displaced owner and optionally names a
dominating load as its **keeper** (checked by `Python/jit/trace/passes/verify.c`).

### Facts (`lib/facts.rop`) and rules (`lib/rules.rop`)

Facts are named predicates over fields (`obj.TypeIs`, `obj.HasValues`,
`obj.InBounds`, `obj.IsExact`, tag tests, context facts). A fact's kill set is
the fields its definition reads minus `keeps(static)` fields.
- `test(...)` states necessary facts; `test(...) decides` (and optional
  `sufficient(...)` clauses) states sufficient facts enabling folding and
  trace-local admission. `implies(...)` closes fact sets.
- Three checked fact kinds:

| Kind | Examples | Proved by |
| --- | --- | --- |
| Lattice | `obj.IsExact`, `str.CompactAscii`, `obj.ExactAnySet` | Guard on a test's result; never killed |
| Home | Lattice fact of a by-address operand (`fn` for `push_plan`) | Trace verifier, of the slot's value |
| Witnessed | `obj.InBounds`, `obj.TypeIs`, `obj.ShapeIs`, `entry_frame` | Dominating check recorded in `_PyTraceDep` |

- `lib/rules.rop` declares pattern/engine fold rules (`rule ... in fold ... => ...`),
  checked for rep/purity/witnesses and indexed per op.
- `lib/machine.rop` and `lib/x64.rop` declare target-neutral `machine`
  constraints and x86-64 `lower x64` families/clobbers (`_PyJit_Machine`,
  `_PyTraceTarget_Rows`). `test_trace_contracts` tests every `decides`/`ensures`
  extern over a value corpus.

### Effects, allocation failure, and ownership

Closed effect set: `reads(F...)`, `writes(F...)`, `allocates(L)` /
`allocates(absorbed)`, `raises(E...)`, `releases` / `releases(nodrain)`,
`runs_python`, `polls`, `switches_frame`. Reentry (`runs_python`, `polls`,
`switches_frame`, draining `releases`) kills `Head` values, interior borrows,
and heap facts. `allocates` and `releases(nodrain)` are not reentry.

- **Implicit allocation failure (`rop_alloc.py`)**:

| Row kind | Declaration | Failure edge |
| --- | --- | --- |
| Allocation-only | `allocates`, no `raises` | Implicit cold `alloc_failed` -> generated `F.AllocFailed[Spent<Names>]` |
| Mixed | `allocates` + `raises` | Single declared error edge carrying both |
| Infallible | Neither (or `frame.Allocate` under `frame.Space`) | None |

- **Ownership statements**: `own.Dup`, `own.Take`, `own.Evict`, `own.Close`
  (C: `_PyValue_XCloseDraining`), `own.TakeRange` (moves `Args`/`Span` owners
  into fresh allocations like `frame.PushExact` and `obj.BuildTuple`), and
  `frame.Publish {dst = %v} retire [...] at P` (writes homes before closing
  retired owners so frames are coherent at drain points).
- **Bounded loops & builds**: `cf.Each` bounds loops from `init`/feedback/
  immediate counts with balanced ownership and no reentry (unrolled up to 16
  in traces). Macros differing under `Py_GIL_DISABLED` declare both `gil {}`
  and `free_threaded {}` bodies (generator-verified only); `locked(v)` marks
  critical sections. `adapts(quiet: ...)` / `adapts(counter)` tag feedback
  mutators.

### Verifier rules (`rop_check` / `rop_verify.py`)

| Area | Enforced invariant |
| --- | --- |
| Restart & speculation | Every edge is labelled; `miss` is restartable (no action, no live owner, no modified home) |
| Ownership | Every `O` value is published, spent, or closed once per path; interior borrows die on field write or draining release |
| Layouts & allocation | Static asserts match C structs; `init` fields written once before escape; `Maybe` unwrapped via `val.Present` |
| Facts & effects | `decides` macros match fact definitions; macro effects equal body union; `cf.Each` balances ownership with no reentry |

## Words, slots, and executing copy

`Include/internal/pycore_ir.h` defines the 8-byte `_PyIRWord`:

```
 63      52 51      40 39      28 27      16 15       0
+----------+----------+----------+----------+----------+
|    D     |    C     |    B     |    A     |  handler |
+----------+----------+----------+----------+----------+
```

Low 16 bits select the arm (`handler`); `A`, `B`, `C`, `D` are 12-bit fields
(`CD = C | (D << 12)`), with no prefix words.
- **Frame slots** share `localsplus` numbering: locals, cells, free variables,
  hidden inline-scalar constant homes, then compacted compiler temporaries
  (0..4094; `0xFFF` is `IR_NO_DST`). Compaction tracks owned references through
  consumption, not just last read.
- **Operands & jumps**: Register-form ops name dst + inputs; window-form ops
  name a base slot + consecutive range (calls, unpacks). Feedback fields are
  8-byte offsets into `_PyCodeExec`'s feedback pool (entry 0 is the shared
  header-only entry). Ordinary jumps store an absolute word index in `CD`;
  `FOR_ITER`, `SEND`, and fused compare-jumps store a forward distance in `D`
  (relaxed by `ir_assemble.c` when out of range).
- **Executing copy & magic**: `Python/ir.c:make_exec` allocates one mutable
  `_PyCodeExec` per code object (words + feedback pool + constant image), kept
  alive by the code object. Feedback holds borrowed predictions, not GC edges.
  `co_fbinit` serializes feedback geometry (changes bump `PYC_MAGIC_NUMBER`).
  `co_exceptiontable`, `co_linetable`, `f_lasti`, and `co_positions()` use
  word indices; `co_lines()` retains zero-width source entries.
- **Feedback & calls**: Each adapting word owns a typed feedback schema
  (`Fb<Attr>`, `Fb<Call>`, `Fb<Binary>`, etc.) read through `fb.Load` so
  Method JIT and Trace JIT fold feedback as constants under guards.
  Interpreter and Method JIT share one profile. Generic call arms call
  `record_call_target`; `frame.Deliver` stores the result and closes the old
  owner before reading `Frame.return_pc` (since finalizers may toggle tracing).
  `FOR_ITER`, `SEND`, `CLEANUP_THROW`, and `YIELD_VALUE` share owning
  completions (`_PyEval_Complete{ForIter,Send,SendThrow}`); `_PyIR_Outcome` /
  `_PyIR_{Reads,Defines}Home` (`pycore_ir_outcomes.h`) drive cold/observer
  consumers.

## Boundary

Register IR is an executable frame-slot instruction stream, not optimizing
SSA. SSA lives in `.rop` bodies and the shared `_PyJitIR` consumed by both the
Method JIT and Trace JIT, which preserve this runtime's frame-home and explicit
ownership contract.
