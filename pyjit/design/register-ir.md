# Register IR: contract of the runtime

This page states the contracts of the register IR on `pyjit/ir91`: the
executable words, the form in which operations are written, and what the
generator checks. [jit.md](jit.md) gives the design and its reasons; this
page does not repeat them. [Status](../STATUS.md) owns qualification and
performance.

| Page | Owns |
| --- | --- |
| This page | words, body form, speculation, layouts, facts, allocation failure |
| [Call and frame lifetimes](call-and-frame-lifetimes.md) | frame homes, calls, parked writes, call feedback |
| [Lifetimes and language semantics](lifetimes-and-language-semantics.md) | what Python requires, and what this runtime chooses |
| [Handler and observer contract](handler-and-observer-contract.md) | observation and debugger entry |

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
pinned opcode numbers (jit.md §4.1, level `stack`); only the word builder
reads it, and handler ids are internal.

## Levels and dialects

Every operation has a dialect name, and a name belongs to one level
(jit.md §4.1).

| Level | Dialects | Written in |
| --- | --- | --- |
| Instructions | `py` | the families of `Python/register_ops/*.rop`: `py.GetAttr`, arm `py.GetAttr.Shape`, point `py.GetAttr.Done` |
| Bodies | `val`, `arith`, `obj`, `own`, `frame`, `fb`, `call`, `cf` | arm, macro and fact bodies |
| Trace | `trace`, `x64` | the tracing JIT only |

Rows shared by several families are in `Python/register_ops/lib/<dialect>.rop`:
`val`, `arith`, `obj`, `frame`, `call`, plus `layouts.rop` and `facts.rop`.
A family's own declaration, points, arms and private rows are in its file.
`source_files()` in the generator reads the tree recursively, so the file
list is not a contract.

## The body form

A body is a list of blocks. Each statement holds one operation, named with
its dialect, and binds at most one typed result:

```
^entry:
  %fn_v = frame.Use fn : B
  %ok = call.Leaf @function_version(%fn_v, %fb) : Bool
  cf.Check %ok
  %c = call.Leaf @push_exact(%thread, %frame, fn, args, %fb) : NewFrame
  frame.Enter %c resume py.Call.Returned
```

- Values are `%name`, blocks `^Name(%param: Type)`, leaves `@name`. A
  nested operand is its own statement. The printer, `rop_print.py`, and
  the parser, `rop_syntax.py`, accept only this form; `rop_ssa.py` folds a
  single-use temporary back into its consumer for the checker's model.
- Block arguments carry values across joins. Comments before a
  declaration, block or statement round-trip through the printer.
- Every arm declares its effects, feedback, exits and points. The
  generator verifies the declarations and infers none (jit.md §1).
- A macro is a composite op whose body is in the same form. A leaf is an
  opaque `call.Leaf @row` with a C symbol, a convention, effects and review
  evidence.

The C lowering of each op is in jit.md §4.3. The checker is `rop_check.py`
and `rop_verify.py`; its rules are in jit.md §3.9.

## Speculation edges and resume labels

An op with cases, a macro with cases, `cf.Branch` and `cf.Check` end a
block. Each successor is one `Edge`:

| Part | Value |
| --- | --- |
| case | `true` and `false` on `cf.Branch`; the row's case names otherwise |
| target | a block, or `miss` |
| frequency | `likely`, normal, or `cold` |

- An unwritten frequency is the case's declared default. `miss` is cold and
  takes no word. A branch has at most one `likely` edge.
- `cf.Check %t` is `cf.Branch %t -> ^next, miss`. Its target `miss` is a
  tail call to the family's generic arm.
- An edge whose every path ends in a cold exit, leaving a block that has
  a path that does not, must be declared cold. A macro's cold case counts
  as a cold exit inside it.
- The verifier labels each edge from the state it carries: **restartable**
  (no action, no outstanding owner, no home changed) or **post-action**. A
  `miss` must be restartable. Every post-action edge reaches a declared
  point with no action in between, which is where a tier can leave.
- A cold edge facing a non-cold one is `if (Py_UNLIKELY(...))`; cold blocks
  are placed out of line, and a cold region entered from a hot block is
  outlined when it makes a call.

`rop_verify.py --edges` lists every edge with its frequency, label and
point; implicit edges are marked. The reasons and the trace lowering are
in jit.md §3.5.

## Layouts, field operations and facts

`lib/layouts.rop` declares the object, frame and feedback layouts that
bodies read. Each field names its kind (`V`, `B`, `Ptr<L>`,
`Own<Ptr<L>>`, arrays or scalars), its mutability (`init`, `mutable`,
`atomic`, `keeps(static)`) and its C member. A layout declares its C
type, an `exact(T)` type object, and a destructor class: `leaf`,
`owns(f, ...)` or `custom(SYM)`.

The C structs stay hand-written. `generated_rop_inline.h` asserts each
member's size, its C type where the kind fixes it, and the offsets of
aliased members. `rop_check` refuses duplicate or inherited fields, parent
cycles, an `owns(...)` list that is not exactly the owned fields, and more
than one layout for an exact type.

| Op | Contract |
| --- | --- |
| `obj.LoadField %o, L.f[%i]` | a member read; an `atomic` field is a relaxed atomic load in the free-threaded build; a `V` field gives an interior borrow |
| `obj.StoreField %o, L.f[%i], %v` | a member store with effect `writes(L.f)`; a `V` field returns the old owner; an `init` field is refused |
| `obj.As %v, L` | a typed view that requires a fact mapping to `L` |
| `obj.TypeObject T` | the address of the static type object |
| `fb.Load %f, field` | a read of the feedback entry or recipe |
| `arith.Eq`, `Ne`, `Lt`, `LtU` | integer compares; `Lt` is signed |

Alias classes are fields. `reads(L.f)` and `writes(L.*)` name them; a bare
`reads` or `writes` means every field.

`lib/facts.rop` defines each fact once, as a predicate over fields:
`exact<T>(v)`, `type_version(o, r)` and `in_bounds(k, v)`, which jit.md
§3.2 names `obj.IsExact`, `obj.TypeIs` and `obj.InBounds`. A fact's kill
set is the fields its definition reads, less a `keeps(static)` field. A
write whose field set meets the kill set ends the fact, and so do a bare
write and any reentry. A `test` macro's body must compute one definition,
and a leaf that establishes a fact names it in its evidence.

## Implicit allocation failure

Allocation failure belongs to the allocation, not to the arm
(jit.md §2.4). `rop_alloc.py` classifies each row against its C
convention:

| Row | Declaration | Failure |
| --- | --- | --- |
| allocation-only | `allocates`, nothing that raises | an implicit cold `alloc_failed` case at the convention's raised outcome |
| mixed | `allocates` and `raises` | the one declared error edge, which carries both kinds |
| infallible | neither | none |

- A source that declares `alloc_failed` is refused, and so is `allocates`
  on a convention that reports no failure.
- Each use of an allocation-only row has an implicit cold edge. In an
  arm it raises at a generated point; in a macro it leaves by
  `alloc_failed`, which becomes the implicit edge of the macro's uses.
- The verifier derives the point from the state at the failure block: it
  releases the owners the arm holds, keeps intact sources and spends
  taken ones. It refuses a published destination or another linear token.
  The points are `F.AllocFailed` or `F.AllocFailedSpent<Names>`, marked
  implicit.
- An arm whose only raise paths are implicit declares neither `raises` nor
  the exit `raise`; the generator refuses it if it does.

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
points. They are products of the `.rop` sources; `make regen-cases`
writes all of them.

## Constants, temporaries and jumps

Only eligible inline scalar loop constants receive hidden homes. Other
constants use ordinary load forms. Hidden homes and local, cell and free
slots are fixed before temporaries are compacted; temporaries are
assigned from the remaining range and rewritten densely after liveness
analysis.

Every home holds a valid `PyValue` or NULL. Compaction tracks an occupied
owner through its consumption, not only to its last read, because a live
owner can need cleanup with no later read. The verifier checks slot ranges,
window extents, destination legality and jump boundaries. A jump target is
a word index and lands on a word.

## Executing copy, positions and magic

`Python/ir.c:make_exec` allocates one `_PyCodeExec` per code object:
mutable words and the feedback pool. Specialization and monitoring patch
its handlers; the code's words stay the template. A frame owns its code,
which keeps the copy alive. Feedback holds borrowed predictions and
counters, not owning GC edges. Entry zero is the shared header-only entry.
Free-threaded specialization is disabled.

The serialized `co_fbinit` records include feedback sizes and offsets, so a
change to their geometry needs a new pyc magic, which is 64422 now. Source-only
operations occupy no word. `co_exceptiontable` holds execution tables
and stable recovery rows; `co_linetable` holds word positions and optional
source-event position quads. Removing positions keeps the recovery rows,
their ids and the execution semantics. `f_lasti`, disassembly offsets,
jump targets and `co_positions()` describe real words; `co_lines()` also
keeps zero-width source entries.

Eligible unique fresh scalar results use `IR_NO_DST`. Calls use the same
plain recipient, including across lines and generator control flow.

## Calls and feedback

The call families are `py.Call`, `py.CallKw` and `py.CallEx`; their arms
and the frame contract are in
[call and frame lifetimes](call-and-frame-lifetimes.md). Two IR-level
rules:

- A generic call arm (`py.Call.Generic`, `py.CallKw.Generic`) calls
  `record_call_target` first. The site's `Fb<Call>` entry holds
  `seen`: the last callable's word, a key, and a saturating count
  ([feedback](call-and-frame-lifetimes.md#generic-site-call-feedback)).
- Specialized arms that miss run the generic arm on the same entry. A
  respecialization rewrites every field but `seen`.

## Semantic completion

`FOR_ITER` defines its item recipient only on its body edge; exhaustion
retires its iterator and cursor and keeps the last item binding. `SEND`
yields into its receiver window and completes into its explicit result
recipient. `CLEANUP_THROW` has its own real target and shares `SEND`'s
completion. `YIELD_VALUE` names its incoming resume recipient apart from its
outgoing value. These edges override the frontend's stack-shape union.

A terminal `IR_ENTER_GENERATOR` supplies the child's yield recipient: `FOR`
uses A and `SEND` uses B+2. Completions lower to `_PyEval_CompleteForIter`,
`_PyEval_CompleteSend` or `_PyEval_CompleteSendThrow`, which share one
owning body.

`_PyIR_Outcome`, `_PyIR_ReadsHome`, `_PyIR_DefinesHome` and
`_PyIR_NullableInputs` (`pycore_ir_outcomes.h`) tell cold consumers which
homes an edge reads and defines. Observation, the source-callback scopes
and the setter's plans are in the
[observer contract](handler-and-observer-contract.md).

## Boundary of the baseline

The IR is an executable register instruction stream, not optimizing SSA.
The SSA form is the form of bodies. Machine registers, deoptimization
snapshots and recovery from compiled code belong to the tracing JIT
(jit.md §6.5), which recovers this runtime's frame state and introduces no
second ownership convention.
