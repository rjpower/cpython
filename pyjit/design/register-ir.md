# Register IR and its operation language

This page states the contract of the register IR: the executable words, the
language in which every operation is written once (`.rop`), and what the
generator checks. [jit.md](jit.md) describes the tiers that run the words.
[Status](../STATUS.md) owns qualification and performance.

| Page | Owns |
| --- | --- |
| This page | words, the operation language, layouts, facts, effects, ownership statements, allocation failure |
| [jit.md](jit.md) | the tiers, the trace IR, the tracing JIT |
| [Externs and the call backend](externs-and-call-backend.md) | the extern form, re-entry classes, call layouts, the register manager |
| [Call and frame lifetimes](call-and-frame-lifetimes.md) | frame homes, calls, parked writes, finalizer queue, call feedback |
| [Lifetimes and language semantics](lifetimes-and-language-semantics.md) | what Python requires, and what this runtime chooses |
| [Handler and observer contract](handler-and-observer-contract.md) | observation and debugger entry |

## One statement of semantics

Register families written in `.rop` define every operation. From them the
generator prints the interpreter's arms, the baseline's stencils, the
tracing JIT's templates and the input of a reference evaluator. The
sources are `Python/register_ops/*.rop`, the shared rows in
`Python/register_ops/lib/*.rop` and `Python/bltinmodule.rop`; the
generator is `Tools/cases_generator/rop_*.py`. `make regen-cases` writes
every product (`Python/generated_rop_*.h`, `generated_trace_ops.c.h`,
`generated_trace_templates.h`).

A family file holds:

- declarations: layouts, rows, points and feedback schemas;
- **arms**, one per specialization of a word, named `py.Family.Arm`;
- **macros**, visible helpers written in a body dialect;
- **externs**, opaque helpers with a C body, named `dialect.Name`.

Principles:

- Every arm, macro, extern and stub declares its effects, ownership, guards,
  facts, feedback and resume points. The generator verifies the
  declarations and infers none.
- A helper is a macro over visible primitives unless it is a reviewed
  extern, so every tier can optimize its loads, stores and guards.
- Ownership is explicit: values are borrowed (`B`) or owned (`O`), and every
  transfer, duplicate and release is written and checked.
- Observation is a mode: monitored code runs in a second compiled evaluator,
  and the normal path never tests for monitoring.

## Producer path

```mermaid
flowchart TD
    source[Python source] --> ast[AST and code generation]
    ast --> stackcfg[Optimized stack CFG]
    stackcfg --> prep[Pre-register preparation in flowgraph.c<br/>pseudo-op lowering, stack depth, jump normalization]
    prep --> regcfg[Register CFG conversion]
    regcfg --> passes[Register passes<br/>rename, copy propagation,
store and truth simplification]
    passes --> compact[Temporary liveness and slot compaction]
    compact --> assemble[Word and metadata assembly]
    assemble --> code[Code object<br/>immutable words + feedback init]
    code --> first[Lazy image creation<br/>ir.c: make_exec]
    first --> live[Per-code executing copy<br/>words + feedback vector]
```

`Python/compile.c` sequences CFG optimization, `_PyCfg_OptimizedCfgToRegCfg`
and code-object assembly. The register CFG and its passes are in
`Python/regcfg.c` and `Python/regcfg_passes.c`; word emission is in
`Python/assemble.c`. Line and exception tables use the same word-index
coordinates. `co_code` and `.pyc` files keep upstream stack bytecode with
pinned opcode numbers (level `stack`); only the word builder reads it, and
handler ids are internal.

The compiler lowers by these rules:

- The stack CFG supplies control flow, exception edges and source locations.
  Register conversion assigns frame slots and explicit operands.
- Local loads and result stores fold into consumer operands and producer
  destinations when eligible. Folding respects operations that can run
  Python or rebind state: a borrowed local read is not a snapshot across a
  reentrant call.
- Hidden control flow, exceptional results and call windows count as inputs
  and outputs. Analysis that cannot prove purity or liveness keeps the safe
  path.
- Assembly emits code, feedback and exception and location tables together.

## Levels and dialects

Every operation has a dialect name, and a name belongs to one level.

| Level | Dialects | What it is |
| --- | --- | --- |
| Transport | `stack` | upstream stack bytecode in `co_code` and `.pyc`, read only by the word builder |
| Instructions | `py` | families, arms and points of `*.rop`: family `py.GetAttr`, arm `py.GetAttr.Shape`, point `py.GetAttr.Done`; what every tier runs |
| Bodies | `val`, `arith`, `obj`, `own`, `frame`, `fb`, `call`, `cf` | what arm and macro bodies are written in, and what the trace IR is made of |
| Trace | `trace`, `x64` | the tracing JIT only |

Op names are CamelCase. A row's dialect is the layout family it reads
(`frame` for Thread and Frame, `fb` for feedback, `obj` for objects, `val`
for tags only, `arith` for unboxed numbers). Values are `%name`, blocks
`^Name`, externs `dialect.Name`, snapshots `#sN`, words `wN`. Every result
has a type after a colon, and the type carries ownership: `B`, `O`,
`Obj<L>`, `Scaled51`, `F64`, `Bool`, `Size`, `Recipe<Attr>`, `NewFrame`.

`py.GetAttr` is not `obj.LoadField`. The first is Python's `o.name` with its
whole meaning (MRO lookup, descriptors, `__getattr__`), a feedback entry and
adaptation; its arms are specializations. The second reads one declared
field at a fixed offset, cannot raise and never runs Python.

Rows shared by several families live in `lib/<dialect>.rop` (`val`, `arith`,
`obj`, `own`, `frame`, `call`, `fb`, `thread`, `dict`) with `layouts.rop` and
`facts.rop`. A family's declaration, points, arms and private rows are in its
file. The generator reads the tree recursively, so the file list is not a
contract.

## The body form

A body is a list of blocks. Each statement holds one operation and binds at
most one typed result:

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

- Block arguments carry values across joins. A nested operand is its own
  statement: an operand is a name, a number, a boolean, a null, a span
  literal or a field reference, and an operation appears only as the value of
  a `let`. No pass folds a temporary back into its consumer.
- The parser (`rop_syntax.py`) and the printer (`rop_print.py`) read and
  write the one flat model (`rop_model.Graph`), and every pass reads that
  model. `parse(print(parse(f)))` equals `parse(f)`. Comments round-trip.
- Every arm body has three implicit values: `%thread`, `%frame` and `%fb`,
  the word's feedback entry.
- A macro is a composite op whose body is in the same form. Its lowering
  sees only its own `requires` and body, never the caller's facts.
- The language stays a parsed DSL for three reasons. Half of it is
  declarations (effects, cases, feedback, facts, points, evidence), like
  MLIR's op definitions. Linear ownership is the core, and block arguments and
  `frame.Publish` show it where it happens. A reference evaluator
  (`rop_eval.py`) runs graphs directly, which gives every arm a differential
  test against the build.

Each primitive op has two lowerings: C, printed into the arm's function (the
interpreter runs it and the stencils are compiled from it), and a trace
lowering, which is the op itself except for the `cf` ops, `frame.Use` and
`frame.Publish`. Macros expand in both. So there is no second set of
operations in the optimizer.

### The body operations

`val` tests and converts `PyValue` words: `val.IsObject`, `IsInlineInt`,
`IsInlineFloat`, `IsTaggedIndex`, `BothInlineInt`, `AsObject`, `IntScaled`,
`FromIntScaled`, `AsDouble`, `DoubleWord` (requires `val.NotNaN`),
`FloatWord` (the checked double to word, cold `nan`), `UntagIndex`,
`TagIndex`, `Same`.

`arith` computes unboxed values. Every integer or float operation declares
one domain, which the folder, the C lowering and `x64` implement exactly:

| Domain | Rule |
| --- | --- |
| `And`, `Or`, `Xor` | one integer scalar type |
| `Add`, `Sub`, `Mul` | a 64-bit type, wrapping modulo 2^64 |
| `Shl`, `Shr` | a 64-bit type and a constant count in 0..63; `Shr` is arithmetic; a variable count is refused |
| `Eq`, `Ne` | the identity of the bits; not `F64` |
| `Lt`, `Le`, `LtU` | signed, signed and unsigned order |
| `Scaled51` externs | Python int semantics on inline ints; a result outside int51 is a cold case |
| `F64` externs | IEEE doubles: compares are false when unordered, signed zero is kept |

Checked arithmetic (`arith.AddChecked`, `SubChecked`, `MulChecked`,
`NegChecked`) has cases `fits` and cold `overflow`. The machine-lowered
externs are `LshiftChecked`, `RshiftScaled`, `FloorDivChecked`, `ModScaled`,
`FoldFromEnd`, the double ops (`SubDoubles`, `MulDoubles`, `DivDoubles`,
`NegDouble`, `EqDoubles`, `LtDoubles`, `LeDoubles`, `DoubleNonzero`,
`IntToDouble`) and `val.FloatOperands`; each has a differential test against
its C definition (`test_machine_lowerings`). `arith.IntAdmits` and
`arith.FloatAdmits` state once which operators `Binary` computes inline;
`arith.IntBinary` and `arith.FloatBinary` compute without boxing and the arm
boxes the cold cases. Integer NE, GT and GE are `Ne` and swapped `Lt`, `Le`.

`obj` reads and writes layouts: `obj.LoadField`, `StoreField`, `InitField`,
`As`, `AddressAt`, `InlineValues`, `ManagedDict`, `Allocate`, `Lock` and
`Unlock` (from `locked` macros), and the macros built on them (`obj.TypeIs`,
`ShapeIs`, `IsExact`, `ListStep`, `TupleStep`, `RangeStep`).

`own` handles counts: `own.Dup` (increment if counted), `own.Close`
(decrement; at zero the deallocator and the finalizer drain), `own.Take`
(move an owner out of a home), `own.Evict` (the same, a local too),
`own.TakeRange` (below).

`frame` covers homes and frames: `frame.Use`, `Publish`, `Allocate`, `Slot`,
`EnterLinks`, `Enter`, `Departed`, `Leave`, `Disturbed` and the push, retire
and deliver macros.

`fb` reads feedback: `fb.Load` (a field of the entry; the trace folds it to a
constant), `fb.Recipe`, and the admission macros.

`call` and every other extern: a C call in the extern's convention
([externs](externs-and-call-backend.md)).

`cf` is control. `cf.Check %t` is `cf.Branch %t -> ^next, miss`. `cf.Branch`
and any op with cases end a block. `cf.Match %e -> M1 ^A, ..., other ^C`
branches on an enum; the checker lowers it to `arith.Eq` and `cf.Branch`, the
flattener folds it on a constant, and the C lowering prints a `switch` for
two or more member tests. `cf.Goto`, `cf.Exit`, `cf.Miss` and `cf.Raise P, %e`
complete the set. `cf.Each` is below.

`trace` ops exist only in traces (jit.md, 'The trace IR').

## Speculation edges and resume labels

An op with cases, a macro with cases, `cf.Branch` and `cf.Check` end a
block. Each successor is one `Edge`:

| Part | Value |
| --- | --- |
| case | `true` and `false` on `cf.Branch`; the row's case names otherwise |
| target | a block, or `miss` |
| frequency | `likely`, normal, or `cold` |

- An unwritten frequency is the case's declared default. A branch has at
  most one `likely` edge. `miss` is cold, takes no word and is a tail call to
  the family's generic arm.
- An edge whose every path ends in a cold exit, leaving a block that has a
  path that does not, is declared cold. A macro's cold case counts as a cold
  exit inside it.
- The verifier labels each edge from the state it carries: **restartable**
  (no action, no outstanding owner, no home changed) or **post-action**. A
  `miss` must be restartable. Every post-action edge reaches a declared point
  with no action in between, which is where a tier can leave.

| Edge | C lowering | Trace lowering |
| --- | --- | --- |
| likely | fall-through | followed |
| normal | branch | the logged edge is followed, the others become `trace.Guard` |
| cold | `__builtin_expect`, block out of line | `trace.Guard`: restartable edges resume before the word, post-action edges at the word's point |
| miss | tail call to the generic arm | `trace.Guard` resuming before the word |

`rop_verify.py --edges` lists every edge with its frequency, label and point.

## Layouts, field operations and facts

`lib/layouts.rop` declares the object, frame and feedback layouts that bodies
read. The C structs stay hand-written; the generator checks each field against
its C member (`generated_rop_inline.h` asserts size, C type and offsets of
aliased members, and a debug build checks each owner-word store).

```
layout List : Object c PyListObject dealloc owns(items) {
  size: Size mutable c ob_base.ob_size;
  items: Ptr<Array<V>> mutable c ob_item;
}
```

A field states its kind, mutability and C member.

| Kind | Meaning |
| --- | --- |
| `V`, `B` | an owned or borrowed value word; a load of `V` gives an interior borrow that dies at any write to the field |
| `Maybe<V>`, `Maybe<B>` | the same, or vacant (NULL); `val.Present` or `val.OwnerPresent` consumes the `Maybe` |
| `Head` | an instruction head (`Frame.return_pc`): a control value that dies at reentry |
| `Ptr<L>`, `Own<Ptr<L>>`, `Ptr<Array<K>>` | a pointer; the struct owns the pointee for `Own` |
| `Inline<Array<K>>`, `Inline<L>` | a tail or struct held by value |
| `G` | a guarded word that a version guard keeps alive: a load is a borrow that dies at reentry; not storable |
| scalars | `Bool`, `U8`, `U16`, `U32`, `U64`, `I8`, `I32`, `I64`, `F64`, `Size` |

Mutability is `init` (written only while the object is unpublished),
`mutable` (its owner writes it), `atomic` (other threads write it: relaxed
atomics in the free-threaded build), `shared` (relaxed atomics in every build)
or `acquire` (acquire loads and release stores in the free-threaded build).
Other clauses: `keeps(static)` for a field that facts compare with a static
object (`Object.type`), `alias(...)`, `cast(L, "invariant")`, `exact(T)` (the
type object whose exactness proves the layout), `view(F)` (a second fact that
admits `obj.As`), `alloc(SYM sets(f, ...))` (the C allocator and the init
fields it sets) and a destructor class: `leaf`, `owns(f, ...)` or
`custom(SYM)`. The class states what a release costs. It does not affect
correctness, because no release runs Python. `lib/obj.rop` declares named C
constants (`const obj.HeapTypeFlag: U64 c Py_TPFLAGS_HEAPTYPE = 512;`), and
the generated header asserts the value.

`rop_check` refuses duplicate or inherited fields, parent cycles, an
`owns(...)` list that is not exactly the owned fields, `dealloc leaf` with an
owned field, and more than one layout for an exact type.

| Op | Contract |
| --- | --- |
| `obj.LoadField %o, L.f[%i]` | a member read; an `atomic` field is a relaxed load in the free-threaded build |
| `obj.StoreField %o, L.f[%i], %v` | a member store with effect `writes(L.f)`; a `V` field returns the old owner and a `Maybe<V>` field takes an owner or `0`; an `init` field is refused |
| `obj.InitField %o, L.f[%i], %v` | a store to an `init` or `mutable` field of a fresh allocation, before it escapes |
| `obj.As %v, L` | a typed view that requires a fact mapping to `L` |
| `fb.Load %f, field` | a read of the feedback entry or recipe |

A store to an owned field yields the old owner. When the last access of the
same field, object and index was a load, with no write that may reach it in
between, the store names that load as its **keeper**: the old owner's facts
are the loaded word's facts. The trace verifier checks the claim.

Alias classes are fields: `reads(L.f)` and `writes(L.*)`. A bare `reads` or
`writes` means every field. A pointer field compared with `0` is the null
test; an ordered compare of pointers is refused.

### Facts

`lib/facts.rop` defines each fact once, as a predicate over fields, named by
the test that establishes it. A definition keeps its type parameters in its
head (`fact obj.IsExact<T>(%v: B)`).

| Fact | Definition |
| --- | --- |
| `obj.TypeIs(o, r)` | `Type.version` of `Object.type` of `o` equals `r.type_version` |
| `obj.HasValues(o)` | `InlineValues.valid` is nonzero (`obj.ShapeIs` implies it) |
| `obj.InBounds(i, o)` | `i` is below `L.size` of `o`, for `L` in List, Tuple |
| `obj.IsExact(v, T)` | `v` is an object and `Object.type` of it is `&T` |
| `val.IsInlineInt(v)` and the other tag tests | a test of the word's tag bits |
| `thread_frame(f)`, `entry_frame(f)` and the other context facts | none: no body; an arm's `select` items state them at entry |

- A fact's kill set is the fields its definition reads, less a
  `keeps(static)` field that the definition compares with a static type
  object. A write whose field set meets the kill set ends the fact, and so
  do a bare write, any reentry, and a release that may drain the finalizer
  queue.
- A row declared `test(f1, ..., fn)` states facts that are necessary for its
  true result. `test(...) decides` says they are also sufficient. Only a
  deciding row folds on its operands' facts or serves as a kind guard. On a
  macro the checker verifies `decides`; on an extern it is the author's audit
  of the C body.
- `sufficient(f1, ..., fn)` clauses, after `test(...)`, give independent
  reasons for a true result; `decides` follows the last. `val.FloatOperands`
  is necessary on two inline numbers and sufficient when one is an inline
  float.
- `implies(...)` on a fact declares implications; the one conditional form is
  `unless inline(T)`. The verifier closes each fact set under them.
- A row that undoes its operand's producer is a pattern `rule` in
  `lib/rules.rop`, for example
  `rule unscale_of_scale in fold val.IntScaled(val.FromIntScaled(%s)) => %s;`.
  A rule declares its pass, its pattern, `when` facts and a result. The
  generator checks ops, arities, reps, purity, bound variables and spans, and
  that each `requires` is witnessed by a fact. A rule bound to a C function
  declares `operands_only` when its answer depends only on its operands'
  definitions and facts. An op may be `commutative`. The generator writes the
  rule index of each op.
- `machine OP (classes) -> class reads reg|any|none [reuse] [fuses] [phis]
  [leaves] [calls(...)];` in `lib/machine.rop`, or in the op's module file,
  says how any target treats a lowered op. `lower x64 OP family NAME
  [clobbers(...)];` in `lib/x64.rop` names the family function and the
  fixed registers. The generator holds classes to the op's reps, requires
  `fuses` on an op with a flag result, refuses a missing `lower` row and
  writes `_PyTrace_Machine` and `_PyTraceTarget_Rows`.
- `bind` rows bind builtins to targets; see
  [externs-and-call-backend.md](externs-and-call-backend.md#6-bindings-for-builtins).
- A fact a row requires or ensures is of one of three kinds, and the
  generator refuses any other:

  | Kind | Facts | Proved by |
  | --- | --- | --- |
  | lattice | facts of a word or of an immutable object: `obj.IsExact`, `str.CompactAscii`, `obj.ExactAnySet` | the guard on a test's result; never killed |
  | home | a lattice fact of a by-address operand (`obj.IsExact(fn, function)` for `push_plan`) | the trace verifier, of the value the slot holds |
  | witnessed | relational, heap and context facts: `obj.InBounds`, `obj.TypeIs`, `obj.ShapeIs`, `entry_frame`, `generator_frame` | a named check that dominates the use; the IR records `_PyTraceDep {at, by, want}` |

- Versioned type-slot facts (`obj.IterSelf`, `obj.IterByIndex`) have no body
  and declare `reads(Object.type, Type.version)` as their kill set. A trace
  runs the extern again at each use.
- `obj.HasLength` relates a container and its size but is not an admission
  fact, because the log records no length.
- The generator writes a contract table for every extern with `test(...)
  decides` or `ensures`. `test_trace_contracts` runs each row over a corpus
  (int edges, floats with NaN, `-0.0` and infinities, str kinds, containers
  and subclasses, `None`, objects with `__eq__`) and checks against facts
  computed in Python: a true result implies every fact; for `decides`, every
  fact implies a true result; an `ensures` fact holds of the payload; borrowed
  operands keep their counts.
- The verifier records the facts in force at each point (`rop_facts.py`,
  `GraphFacts`). The C lowering and the trace compiler read the same
  declarations, so one analysis answers what is known of a value.

Cells are a `Maybe<V>` field. `obj.CellGet`, `CellSwap` and `CellEmpty` follow
`pycore_cell.h`; `CellContents`, `CellExchange` and `CellTake` are macros.

## Effects

Effects come from a closed set:

- `reads(F...)` and `writes(F...)`: fields as alias classes;
- `allocates(L)`: implies the failure edge; `allocates(absorbed)`: the C body
  allocates and clears its own `MemoryError`;
- `raises(E...)`: semantic exceptions only;
- `releases on (x)`: an `own.Close` whose zero path may drain the finalizer
  queue; `releases(nodrain)`: a release whose evidence shows that no
  finalizer or callback is reachable from its deallocations;
- `runs_python`: implies all reads, writes, `allocates` and `raises`;
- `polls`, `switches_frame`.

Reentry is `runs_python`, `polls`, `switches_frame` and a release that may
drain. The verifier applies the reentry kills after it: `Head` values,
interior borrows, heap facts and facts about values in homes die, a borrow
passed to a draining callee is refused, and a draining release in a `cf.Each`
body is refused. `releases(nodrain)` and `allocates` are not reentry. A
`nodrain` macro over an `own.Close` is refused, and so is `nodrain` beside
`runs_python`. A borrow of a home may cross a release, because writers park
the old owner ([lifetimes](call-and-frame-lifetimes.md)).

Loads, stores, guards, moves, tag tests, inline arithmetic, compares and
branches cannot raise.

## Allocation and its failure

Allocation failure belongs to the allocation, not to the arm.
`rop_alloc.py` classifies each row against its C convention:

| Row | Declaration | Failure |
| --- | --- | --- |
| allocation-only | `allocates`, nothing that raises | an implicit cold `alloc_failed` case at the convention's raised outcome |
| mixed | `allocates` and `raises` | the one declared error edge, which carries both kinds |
| infallible | neither | none |

- A source that declares `alloc_failed` is refused, and so is `allocates` on
  a convention that reports no failure.
- Each use of an allocation-only row has an implicit cold edge. In an arm it
  raises at a generated point, `F.AllocFailed` or `F.AllocFailedSpent<Names>`:
  nothing is published, the word's operands stay in their homes (taken ones
  are spent), the arm's owned values are released, and the allocator sets
  `MemoryError`. In a macro the edge leaves by `alloc_failed`.
- An arm whose only raise paths are implicit declares neither `raises` nor
  the exit `raise`. `runs_python` implies `raises`.
- `obj.Allocate L, %n` is a use of an allocation-only row that the generator
  synthesises from the layout's `alloc(SYM sets(...))` clause. `obj.InitField`
  sets each `init` field exactly once before the object escapes; a field the
  allocator sets cannot be set again. A macro that spends an operand
  allocates before its first take of it, so a failure leaves the operand in
  its home.
- `frame.Allocate` places a frame on the thread's arena and requires a
  dominating `frame.Space` fact, which makes it infallible.

Tests that inject allocation failure (`_testcapi.set_nomemory`) expect
`MemoryError` from whatever allocation fails next, which is why the edge
exists on every allocation.

## Ownership statements and releases

`own.Dup`, `own.Take` and `own.Close` are primitive statements.
`frame.Use x` borrows a home, and `own.Take x` moves its owner out; both give
`Maybe` types for a home that may be NULL. `own.Close %v` consumes the owner
and declares `releases`; its C lowering is `_PyValue_XCloseDraining`, which
drains the finalizer queue where the count reaches zero.

`frame.Publish {dst = %v} retire [spent x, old dst, ...] at P` writes the homes,
then closes the retired owners, so the frame is coherent when a close reaches
zero. It is one op because its order is the contract that snapshots and the
drain rely on, and because it names the point.

`own.TakeRange %o, L.f[%d], a[%first], %n` moves the owners of
`a[first .. first + n - 1]` into elements `d ..` of the array field of `%o`.
The source is an `Args` or `Span<Src>` operand; the move spends it, so the
op appears only in a macro that declares `spends(a)`. `%o` is an unescaped
allocation, and `%n` is bounded as for `cf.Each`. The C lowering is
`_PyRop_TakeRange` for `Args` (one operand word per four operands) and
`_PyEval_rop_take_items` for a span; the trace lowering is a loop of
`own.Take` and `obj.InitField`. Its users are `frame.PushExact`,
`frame.PushBoundExact` and `obj.BuildTuple`.

`cf.Each %k = %lo to %hi { ... }` is the bounded loop. `%hi` is read before
the loop from an `init` field, a feedback field or an immediate. The body has
no exits, no `runs_python`, `polls` or `switches_frame`, and its ownership
balances. The C lowering is a loop. A trace unrolls it when the bound is
constant, up to 16 iterations, and otherwise calls an out-of-line copy.

Finalization, parked frame-local writes and debugger jumps are runtime rules
that these statements rely on; see [call and frame
lifetimes](call-and-frame-lifetimes.md).

## Macros and externs

A helper is a macro unless declared `extern dialect.Name(...)`. The extern
form, its conventions and its checks are in
[externs and the call backend](externs-and-call-backend.md). Three rules
belong here.

- `pure extern` is foldable on constants. It declares no `runs_python`,
  `polls`, `switches_frame`, `releases`, `writes` or feedback writes; it may
  declare `allocates` and `reads` of `init` fields only
  (`check_pure_extern`). A pure extern with no effects and no feedback is an
  expression: it is not a pc escape and is not logged.
- **Two bodies for two builds.** A macro whose meaning differs by build has
  one header (parameters, cases, effects, feedback, requirements, `test`) and
  two bodies, `gil { ... }` and `free_threaded { ... }`. Both are verified
  against the header; a macro with one is refused. The free-threaded body is
  its own table entry (`obj.ListItemDup.free_threaded`). A row only that build
  uses is declared `build(free_threaded)`. Templates, the recorder and the
  reference evaluator read the GIL body. The free-threaded build does not
  compile (`pycore_pyvalue.h` refuses `Py_GIL_DISABLED`), so the generator
  alone checks its bodies and the protocols stay unchecked at run time.
- **Locked macros.** `locked(v) else <case>`, after `test` and before `c`,
  takes the critical section of `v` (nothing in the GIL build) around the
  body. The body has no `cf.Check`, miss edge, Python call, poll, frame
  switch, release, allocation or raise, and holds no other locked macro.

`adapts(quiet: <case>)` on an adaptation macro names the case that leaves
feedback alone; `adapts(counter)` marks an extern that touches only a
counter. The checker refuses a macro that writes feedback in the shape of an
adaptation without one.

## Points

Each normal and raise edge of an arm ends at a declared point named in `py`
(`py.Add.Done`): its frame role, pc role, exception role, and its kept, spent
and defined homes. They are the states in which a tier can leave compiled
code. The generator numbers them into `_PyRop_Points`; the number is the
checkpoint that `process_error` receives. Points are in
[handler contract](handler-and-observer-contract.md).

## The verifier's rules

| Area | Rule |
| --- | --- |
| Restart | No `miss` after an action, with an owner outstanding, or with a home changed. |
| Ownership | Every owned value is published, spent or retired exactly once on every path. An interior borrow is not used after a write to its field or after a release that may drain. |
| Layouts | Every field binds a C member, checked by static assert. `init` fields are set only by `obj.InitField` before escape or by leaves whose contract names them. A `Maybe` is refused where a value is wanted until `val.Present` consumes it. |
| Field access | `obj.LoadField` and `obj.StoreField` name a field of the layout that the operand's type proves. |
| Facts | A `test(...) decides` macro's body computes its facts' definitions and nothing more. Kills derive from the fields in the definition. |
| Allocation | Every `init` field is set once or named by `sets(...)`. The failure edge's raise point is generated from the ownership state. |
| Speculation | Every edge is labelled. A `miss` is restartable. |
| Effects | A macro's effects are the union of its body's. An extern's are declared and reviewed. |
| `cf.Each` | The bound is read before the loop; no exits or reentry; ownership balances. |
| Form | One op per statement; every op has its dialect; every result has a type. |

## Words and operands

`Include/internal/pycore_ir.h` defines `_PyIRWord`, an eight-byte word:

```
 63      52 51      40 39      28 27      16 15       0
+----------+----------+----------+----------+----------+
|    D     |    C     |    B     |    A     |  handler |
+----------+----------+----------+----------+----------+
```

The low 16 bits select the handler (an arm). A, B, C and D are 12-bit
fields; CD is the 24-bit value `C | (D << 12)`. There are no prefix words.

- Slots share `localsplus` numbering: locals, cells, free variables,
  hidden scalar constant homes, then compiler temporaries. A slot field
  addresses 0-4094; `0xFFF` is `IR_NO_DST`, an unused destination.
- Register-form operations name a destination and their inputs, bottom
  first. Window-form operations name a base slot and read consecutive
  inputs by offset; call preparation and unpacking use this form.
- An immediate is a count, a local index, or a constant or name index in CD.
  A feedback field is an offset, in eight-byte units, into the executing
  copy's feedback pool.
- Ordinary jumps carry an absolute word index in CD. `FOR_ITER`, `SEND`
  and fused compare-and-jump handlers carry a forward word distance in D
  from the next word. The assembler relaxes long loop exits with real
  `IR_JUMP` words and leaves out-of-range fused branches unfused.

Handler metadata in `pycore_ir_metadata.h` and the generated arms
(`generated_rop_cases.c.h`) define each handler's field roles, effects and
points.

## Constants, temporaries and jumps

Only eligible inline scalar loop constants receive hidden homes. Other
constants use ordinary load forms. Hidden homes and local, cell and free
slots are fixed before temporaries are compacted; temporaries are assigned
from the remaining range and rewritten densely after liveness analysis.

Every home holds a valid `PyValue` or NULL. Future-read liveness does not
identify every owned reference: a slot may still own a value after its last
read, so compaction tracks an owner through its consumption. The verifier
checks slot ranges, window extents, destination legality and jump boundaries.
A jump target is a word index and lands on a word. See [call and frame
lifetimes](call-and-frame-lifetimes.md) before changing initialization.

## Executing copy, positions and magic

`Python/ir.c:make_exec` allocates one `_PyCodeExec` per code object: mutable
words and the feedback pool. Specialization and monitoring patch its
handlers; the code's words stay the template. A frame owns its code, which
keeps the copy alive. Feedback holds borrowed predictions and counters, not
owning GC edges. Entry zero is the shared header-only entry. Free-threaded
specialization is disabled.

The serialized `co_fbinit` records include feedback sizes and offsets, so a
change to their geometry needs a new pyc magic (`PYC_MAGIC_NUMBER`,
`pycore_magic_number.h`). Source-only operations occupy no word.
`co_exceptiontable` holds execution tables and stable recovery rows;
`co_linetable` holds word positions and optional source-event position
quads. `f_lasti`, disassembly offsets, jump targets and `co_positions()`
describe real words; `co_lines()` also keeps zero-width source entries.

Eligible unique fresh scalar results use `IR_NO_DST`. Calls use the same
plain recipient, including across lines and generator control flow.

## Feedback

Each word that adapts owns a feedback entry with a declared schema
(`Fb<Attr>`, `Fb<Call>`, `Fb<Binary>`, ...).

- The installed arm is the specializer's state: one arm per admitted state,
  and `again` on a change. `Fb<Attr>` holds one recipe (type version, shape or
  keys version, offset or index, descriptor, class value) or a table of 2-4
  rows. `Fb<Binary>.kind` records the binary-op kind. `Fb<Call>` holds the
  function version and callee facts at exact sites, and at generic sites the
  callable's identity or function version with a saturating count.
- Every read of feedback is a declared `fb.Load`, so a JIT folds it to a
  constant and the guards on the object keep the code sound when the entry
  changes.
- The interpreter and the baseline fill the same feedback: one profile.

## Calls and completion

The call families are `py.Call`, `py.CallKw` and `py.CallEx`; their arms and
the frame contract are in [call and frame
lifetimes](call-and-frame-lifetimes.md). Two IR-level rules:

- A generic call arm (`py.Call.Generic`, `py.CallKw.Generic`) calls
  `record_call_target` first. Specialized arms that miss run the generic arm
  on the same entry. A respecialization rewrites every field but `seen`.
- `frame.Deliver` stores the result into the caller's return slot, closes the
  displaced owner with `own.Close`, and only then reads `Frame.return_pc`,
  because a finalizer the close drains can change the caller's tracing and so
  its return head.

`FOR_ITER` defines its item recipient only on its body edge; exhaustion
retires its iterator and cursor and keeps the last item binding. `SEND`
yields into its receiver window and completes into its explicit result
recipient. `CLEANUP_THROW` has its own real target and shares `SEND`'s
completion. `YIELD_VALUE` names its incoming resume recipient apart from its
outgoing value. A terminal `IR_ENTER_GENERATOR` supplies the child's yield
recipient: `FOR` uses A and `SEND` uses B+2. Completions lower to
`_PyEval_CompleteForIter`, `_PyEval_CompleteSend` or
`_PyEval_CompleteSendThrow`, which share one owning body.

`_PyIR_Outcome`, `_PyIR_ReadsHome`, `_PyIR_DefinesHome` and
`_PyIR_NullableInputs` (`pycore_ir_outcomes.h`) tell cold consumers which
homes an edge reads and defines. Observation and the debugger setter are in
the [observer contract](handler-and-observer-contract.md).

## Boundary

The IR is an executable register instruction stream, not optimizing SSA. The
SSA form is the form of bodies. Machine registers, deoptimization snapshots
and recovery from compiled code belong to the tracing JIT, which recovers
this runtime's frame state and introduces no second ownership convention.
