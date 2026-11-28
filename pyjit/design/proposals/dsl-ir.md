# The DSL and IR an advanced JIT needs

Unit DR, 2026-11-28.  Design only: no product code.  Source read: the rir90
tree at `1b22f7f63c7` (`pyjit/golden`).  Measurements on `rir90-release`,
single process, under `nice`, on CPUs 0-6 and 8-14.  Raw evidence is in
`R/dr/evidence/` (`helpers.csv`, `flocals.txt`, `anchors.txt`,
`finalization.txt`).  Statements about other systems come from memory of
their designs and are marked *(memory)* where a detail matters.

The user asked: "Can we reflect on our DSL and IR and make sure we're
building towards the design we need for an advanced JIT?"  "Advanced" means
the tiers ahead: tracing v0, then v1's allocation sinking, virtual frames,
watchers and LICM, store-to-load forwarding on fields, and possibly a
Maglev- or TurboFan-style method tier.  One statement of semantics must
serve the interpreter, the baseline's stencils and all of these.

## 0. Summary

The tracing design's extra machinery comes from three facts, two about
the runtime and one about the language:

1. **A release can run Python.**  Any close may reach a `__del__`, a
   generator's `finally` or a weakref callback.  Hence the release epoch,
   the leaf/reentrant split, the leaf type list, and `releases` counted as
   reentry by the verifier.
2. **Python can rewrite a running frame's homes.**  `f_locals` writes and
   debugger jumps reach a frame that is waiting on a call.  Hence the call
   anchors (60 `anchor_for_call` sites), the frame-locals epoch bumps, the
   kill mode after calls, and 43 post-call redirect checks.
3. **The language cannot say "load field F of object O".**  So every load
   of a list size, a shape byte or a frame header field hides inside an
   opaque C helper.  Hence the hand-written alias classes and the separate
   unit that decomposes `list_step`, `push_exact` and their kind.

Fix the three at their source and the workarounds disappear instead of
moving.  The decisions:

| # | Point | Decision |
|---|---|---|
| D1 | Frame locals | A write to a frame that is waiting on a call **parks the old owner** on the frame until the frame exits, and marks the frame.  No writer breaks.  Anchors go.  Read-only is the alternative, offered to the user as a choice in §4.1. |
| D2 | Debugger redirects of a waiting caller | Refuse them, as upstream does ("can't jump during a call").  The 43 post-call `redirect_status` checks outside `calls.rop` guard a state the setter already refuses; delete them. |
| D3 | Finalization | **Python never runs inside a release.**  Finalizers and weakref callbacks go to a per-thread FIFO.  It drains on the zero path of inline closes (after publish), at `process_error`, before a `runs_python` leaf returns, at polls, and at `gc.collect()` and teardown.  An arm without a call gains no instruction; a `runs_python` leaf call gains one load and one branch.  `releases` leaves the reentry set. |
| D4 | Layouts | Object layouts are declared in the DSL with typed fields, checked against the C structs.  Fields are the alias classes.  Facts are named predicates over fields.  Destructor classes are declared and checked, but after D3 they carry cost, not correctness. |
| D5 | IR level | **One level**, as in LuaJIT: object-model-aware memory operations (`load`, `store`, `alloc` over declared fields).  V8-level checks (CheckTypeVersion, CheckShape, LoadSlot, LoadGlobal) are DSL macros over them.  Generic attribute access is one opaque leaf. |
| D6 | Speculation | **One construct**: a branch over a row's cases, each edge with facts, a frequency (`likely`, normal, `cold`) and a target (a block, or `miss`).  `guard ... else miss`, `cold` cases and branch specialization are sugar for it. |
| D7 | Helpers | **Visible by default** (PyPy's rule).  A helper is a DSL macro unless declared `leaf` with a contract.  Of 300 helper rows, 141 become visible (18 of them primitives) and 159 stay leaves (§3.4).  The language gains `load`/`store`, `alloc`, bounded `each`, and typed object handles. |
| D8 | Front end | **Keep the parsed language** and extend it.  Add a reference evaluator over the model graphs for differential tests.  Restricted Python (c) is the runner-up (§2). |
| D9 | Feedback | The per-word feedback is V8's feedback vector at the monomorphic and polymorphic states.  Add one gap: the target and a count at generic call sites.  Skip branch and allocation-site feedback (§5). |

What breaks: one upstream test under D3 (`test_sort::test_key_with_mutating_del`),
three that keep passing but lose their intent, and this project's own
tests of anchors, redirects and finalizer reentry, each rewritten or
deleted once (§4).  Under D1 nothing breaks; under the read-only
alternative, 14 upstream `test_frame` proxy tests and 3 other upstream
tests break.

The tracing design loses the release epoch, the epoch guard, the
kill-versus-speculate choice per site, the frame-locals epoch, anchors,
the leaf list, the hand-written alias classes and the helper
decomposition unit (§6).

The migration is 11 units (§7).  The interpreter and baseline pass after
each one.  Tracing v0's recorder hook, path log and backend scaffolding can
start now; the trace templates and the optimizer start after M6 (layouts), and inlining through `push_*` after M7.

## 1. Prior art that bears on the decisions

| System | What it does | What we take, or avoid |
|---|---|---|
| V8: CSA and Torque *(memory)* | Builtins were written in the CodeStubAssembler, a staged C++ builder of TurboFan graphs.  Torque, a parsed language with types, macros and a checker, replaced most CSA for readability and checking.  TurboFan cannot inline most builtins, so `JSCallReducer` restates the semantics of hot builtins (`Array.prototype.push`, `map`, `forEach`) as graph reductions.  That restatement is a second statement of semantics, and it has had bugs where the two disagreed. | A parsed language over a staged builder (D8).  Builtins visible to the optimizer from their one statement, so nothing is restated (D7). |
| V8: TurboFan and Maglev *(memory)* | Simplified operators (`CheckMaps`, `LoadField(FieldAccess)`, `LoadElement`, `Allocate`) carry the field's offset, representation and write barrier.  Later phases lower them to machine loads.  Feedback vectors hold IC states up to 4 maps, call targets and counts, and binary-op hints. | Field accesses as the unit of alias analysis (D4, D5).  We lower straight to machine code, so we need no second level.  The feedback comparison is §5. |
| PyPy and RPython *(memory)* | The interpreter is written in RPython.  The meta-tracer runs *jitcodes*, a serialized form of the interpreter's own flow graphs.  Everything is visible unless marked: `@dont_look_inside` (opaque), `@elidable` (pure, foldable), `@jit.unroll_safe` (loops unrolled), `promote` (turn a value into a constant with a guard), quasi-immutable fields with `guard_not_invalidated`, virtualizables (frames kept in registers and forced when inspected). | Visible by default with declared opaque leaves (D7).  Bounded loops that unroll (`each`).  Quasi-immutables become v1 watchers.  Frames as allocations, so virtual frames are allocation sinking of the Frame layout. |
| Truffle and Graal *(memory)* | Partial evaluation of AST interpreters written in Java.  `@CompilationFinal` fields fold to constants.  `transferToInterpreterAndInvalidate()` marks a slow path that deoptimizes.  Profiles (`BranchProfile`, `ConditionProfile`) are explicit objects in the interpreter. | The `miss` and `cold` targets of D6 are `transferToInterpreter` and a branch profile in declared form.  We do not need Truffle's whole-interpreter PE.  Our arms are small, and the tracer walks templates. |
| JSC: offlineasm, DFG, B3 *(memory)* | The LLInt is written in offlineasm, a portable assembler DSL.  DFG nodes are declared in `DFGNodeType.h` with result types and clobber sets (`DFGClobberize.h`, an abstract heap per field).  B3 is the low-level backend. | Clobber sets by abstract heap (a field) are our D4 alias classes.  offlineasm shows a DSL for an interpreter can be readable to C reviewers. |
| HHVM HHIR *(memory)* | One IR with typed instructions declared in a table (`ir-opcode.h`): each opcode lists its destination type, effects (`memory-effects.h`) and whether it may raise or reenter.  Refcount operations are explicit. | Declared per-operation effects and explicit refcounting, as we already have. |
| Cinder *(memory)* | HIR built from bytecode, with refcount insertion from declared borrow and steal behaviour.  Static Python types allow field loads. | Already rejected for refcount insertion (tracing §4.4).  Typed field loads are D4. |
| LuaJIT | One IR level whose memory operations know the object model: `FLOAD` with field ids (`IRFL_TAB_ARRAY`, `IRFL_TAB_ASIZE`), `HREFK` and `HLOAD` for hash slots, `ALOAD`/`ASTORE`, `TNEW`/`TDUP` with stores, and alias analysis keyed on field ids.  Allocation sinking works on `TNEW` plus stores. | D5's one level, field ids as alias classes, allocation as an operation with initialising stores. |
| CPython `bytecodes.c` and `optimizer_bytecodes.c` | The tier-2 optimizer is a hand-written abstract interpreter that restates each micro-op's type effect.  The two files drift apart, and every new op needs both. | The warning: no second statement.  Facts and effects are declared once and verified (D4, D6). |

## 2. The front end: parsed `.rop` against an embedded Python DSL

### 2.1 What is compared

- **(a)** Today's parsed language (`rop_syntax.py`, 746 lines, and its
  diagnostics), extended as §3 describes.
- **(b)** A staged builder in Python, in CSA's style: Python code calls
  `b.guard(...)`, `b.call(...)` and `b.block(...)` to build `rop_model`
  graphs.
- **(c)** Restricted Python read with `ast`, in the style of RPython,
  Numba and Triton.  The functions are Python, with structured `if` and
  `match` turned into blocks.  Bound to a model runtime, they also execute
  as a reference model.

All three produce the same `rop_model` graphs.  The checker
(`rop_check.py`, `rop_verify.py`) and the back ends (`rop_cgen.py`, the
stencils, the trace templates) do not change with the front end.

### 2.2 The four examples

The examples are written in the extended language of §3, so that the
visible bodies of `list_step` and `push_exact` can be shown.  Each is
shown in (a) in full, then in (b) and (c) for the parts that differ.

#### `Add.Int` (a)

The body is today's, except that the cold case is visible at the use site.

```
arm Add.Int inline over(locals: TLL, TTL; rest)
  effects(writes(Frame.slots), allocates, raises, releases on (dst))
  exits(next, miss, raise)
  ensures(next.exact<int>(dst))
{
  entry():
    let l:B = use(x);
    let r:B = use(y);
    guard both_inline_int(l, r) else miss;
    let a:Scaled51 = int_scaled(l);
    let b:Scaled51 = int_scaled(r);
    call add_checked_scaled(a, b) {
      fits -> Fits();
      cold overflow -> Overflow();
    }
  Fits(s:Scaled51):
    goto Finish(from_int_scaled(s));
  Overflow(full:I64):
    call box_i64(full) { ok -> Finish(); cold err -> Failed(); }
  Failed(e:Err):
    exit raise(Add.BoxFailed, e);
  Finish(z:O):
    publish [dst = z] retire [spent(y), spent(x), old(dst)] at Add.Done;
    exit next();
}
```

#### `GetAttr.Shape` (a)

The `admitted_shape` reader and the three checks become loads and guards.
The predicates are macros whose `test` is the catalog's definition of the
fact (§3.2), which the verifier checks.

```
// A feedback reader: visible, so the tracer folds it to constants
macro admitted_shape(f:Fb<Attr>) cases(hit(r:Recipe<Attr>), absent())
  feedback(read(entry.kind), read(entry.type_version), read(entry.shape), read(entry.offset))
{
  entry():
    branch eq(fb_load(f, kind), ATTR_SHAPE) { true -> Hit(); false -> Absent(); }
  Hit():
    exit hit(recipe(f, type_version, shape, offset));
  Absent():
    exit absent();
}

// type_version(o, r) is defined as this equality: the macro states it
macro type_is(o:Obj, r:Recipe<Attr>) -> Bool
  test(type_version(o, r))
{
  entry():
    exit eq(load(load(o, Object.type), Type.version), r.type_version);
}

macro shape_is(o:Obj, r:Recipe<Attr>) -> Bool
  requires(type_version(o, r))
  test(has_values(o))
{
  entry():
    exit eq(load(inline_values(o, r), InlineValues.shape), r.shape);
}

arm GetAttr.Shape inline over(locals: TL; rest) entry(shape)
  effects(reads(Type.version, InlineValues.shape, InlineValues.values),
          writes(Frame.slots), releases on (dst))
  feedback(read(entry.kind), read(entry.type_version), read(entry.shape), read(entry.offset))
  exits(next, miss)
{
  entry():
    call admitted_shape(fb) { hit -> Check(); absent -> Miss(); }
  Check(r:Recipe<Attr>):
    let v:B = use(obj);
    guard is_object(v) else miss;
    let o:Obj = as_object(v);
    guard type_is(o, r) else miss;
    guard shape_is(o, r) else miss;
    let iv:Obj<InlineValues> = inline_values(o, r);
    let result:O = dup(load(iv, InlineValues.values[r.offset]));
    publish [dst = result] retire [spent(obj), old(dst)] at GetAttr.Done;
    exit next();
  Miss():
    exit miss();
}
```

`inline_values(o, r)` is an address computation (a `primitive`): the
recipe's type has inline values at a fixed offset.  It requires the
`type_version` fact.

#### `ForIter.List` with `list_step` (a)

```
macro list_step(it:Obj<List>, c:B) cases(item(v:O, next:O), end(v:O))
  effects(reads(List.size, List.items))
  requires(tagged_index(c))
{
  entry():
    let i:Size = untag_index(c);
    // in_bounds(i, it) is defined as this comparison
    branch below(i, load(it, List.size)) { true -> Item(); false -> End(); }
  Item():
    let v:O = dup(published_item(load(it, List.items[i])));
    exit item(v, tag_index(add(i, 1)));
  End():
    exit end(none());
}

arm ForIter.List inline
  effects(reads(List.size, List.items), writes(Frame.slots), allocates, releases on (item))
  exits(next, branch, miss)
{
  entry():
    let r:B = use(pair.receiver);
    guard exact_list_iter(r) else miss;
    call list_step(as<List>(r), use(pair.cursor)) { item -> Item(); end -> Exhausted(); }
  Item(iv:O, nc:O):
    publish [item = iv, pair.cursor = nc] retire [old(item), old(pair.cursor)] at ForIter.Stepped;
    exit next();
  Exhausted(ev:O):
    publish [] retire [spent(pair), owned(ev)] at ForIter.Exhausted;
    exit branch(done);
}
```

`as<List>(r)` needs the fact `exact<list>(r)` (from `exact_list_iter`'s
test).  The catalog maps each builtin type to its layout.

#### `Call.Exact` with `push_exact` (a)

The frame is an allocation in the thread's arena.  `frame_space` is the
guard that makes the allocation infallible.  Argument moves are a bounded
`each` over the operands, and their count is a feedback constant.

```
macro push_exact(t:Thread, f:Frame, fn:Src, a:Args, fb:Fb<Call>) -> NewFrame
  effects(reads(Thread.datastack_top), writes(Thread.datastack_top), allocates(Frame))
  feedback(read(entry.callee))
  spends(fn, a)
  requires(exact<function>(fn))
{
  entry():
    let ce:Callee = fb_load(fb, callee);
    let func:O = take(fn);                       // a temporary moves, a local is counted
    let fo:Obj<Function> = as<Function>(func);
    let c:NewFrame = alloc Frame in arena(t, ce.nslots) {
      executable = dup(ce.code);
      previous = f;
      funcobj = func;
      globals = load(fo, Function.globals);
      builtins = load(fo, Function.builtins);
      locals = null;  frame_obj = null;
      instr_ptr = ce.entry;  ir_words = ce.words;  return_pc = ce.entry;
      return_slot = 0;  owner = FRAME_OWNED_BY_THREAD;  flags = 0;
    };
    each k in 0 .. ce.operands {
      store(c, Frame.slots[k], take(operand(a, ce.first + k)));
    }
    branch ce.closure { true -> Free(); false -> Done(); }
  Free():
    let cl:Obj<Tuple> = load(fo, Function.closure);
    each k in 0 .. ce.nfree {
      store(c, Frame.slots[ce.free_base + k], dup(load(cl, Tuple.items[k])));
    }
    goto Done();
  Done():
    exit c;
}

arm Call.Exact split
  effects(runs_python, switches_frame)
  feedback(read(entry.func_version), read(entry.callee))
  exits(enter, miss)
{
  entry() outline:
    guard default_eval_frame(thread) else miss;
    guard function_version(use(fn), fb) else miss;
    guard exact_positional(frame, args, fb) else miss;
    guard frame_space(thread, fb) else miss;
    let c:NewFrame = push_exact(thread, frame, fn, args, fb);
    exit enter(c) resume Call.Returned;
}
```

The other 24 `exit enter(` sites have the same form (guards, a `push_*`
macro that returns a `NewFrame`, `exit enter`).  Each `push_*` becomes a
macro over `alloc Frame` and `each`, with the binding work that does not
fit (`push_plan`'s keyword binding, `push_python_ex`'s star unpacking) as
leaf calls inside the macro.  The tracer then inlines all 25 through one
rule: an `alloc Frame` followed by `exit enter`.

#### The same in (b), a staged builder

```python
@arm("Add.Int", region=INLINE, over=Over(locals=("TLL", "TTL"), rest=True),
     effects=E(writes("Frame.slots"), ALLOCATES, RAISES, releases_on("dst")),
     exits=(NEXT, MISS, RAISE), ensures={NEXT: exact(int_t, "dst")})
def add_int(b: ArmBuilder) -> None:
    l, r = b.use("x"), b.use("y")
    b.guard(both_inline_int(l, r), else_=MISS)
    a, c = int_scaled(l), int_scaled(r)
    fits, over, finish, failed = b.blocks("Fits", "Overflow", "Finish", "Failed")
    b.call(add_checked_scaled(a, c), fits=fits, overflow=over.cold())
    with b.at(fits, s=Scaled51):
        b.goto(finish, from_int_scaled(b.param("s")))
    with b.at(over, full=I64):
        b.call(box_i64(b.param("full")), ok=finish, err=failed.cold())
    with b.at(failed, e=Err):
        b.exit_raise("Add.BoxFailed", b.param("e"))
    with b.at(finish, z=O):
        b.publish(dst=b.param("z"),
                  retire=[spent("y"), spent("x"), old("dst")], at="Add.Done")
        b.exit(NEXT)

@macro("list_step", cases=(("item", ("v", O), ("next", O)), ("end", ("v", O))),
       effects=E(reads("List.size", "List.items")), requires=[tagged_index("c")])
def list_step(b: MacroBuilder, it: Obj["List"], c: B) -> None:
    i = untag_index(c)
    item, end = b.blocks("Item", "End")
    b.branch(below(i, b.load(it, List.size)), true=item, false=end)
    with b.at(item):
        v = b.dup(published_item(b.load(it, List.items[i])))
        b.exit("item", v, tag_index(add(i, 1)))
    with b.at(end):
        b.exit("end", none())
```

`GetAttr.Shape` and `Call.Exact` follow the same pattern: blocks as
objects, parameters by name, effects and feedback as keyword arguments.
`each` becomes `with b.each(0, ce.operands) as k:`.

#### The same in (c), restricted Python

```python
@arm(region=inline, over=locals_("TLL", "TTL") | rest,
     effects=writes(Frame.slots) | allocates | raises | releases_on("dst"),
     exits=next_ | miss | raise_, ensures=next_.exact[int]("dst"))
def Add_Int(x: Src, y: Src, dst: Dst):
    l: B = use(x)
    r: B = use(y)
    if not both_inline_int(l, r):
        return miss()
    match add_checked_scaled(int_scaled(l), int_scaled(r)):
        case fits(s):
            z: O = from_int_scaled(s)
        case cold.overflow(full):
            match box_i64(full):
                case ok(z):
                    pass
                case cold.err(e):
                    return raise_(Add.BoxFailed, e)
    publish(dst=z, retire=[spent(y), spent(x), old(dst)], at=Add.Done)
    return next_()

@macro(effects=reads(List.size, List.items), requires=tagged_index("c"))
def list_step(it: Obj[List], c: B) -> Cases[item(v=O, next=O), end(v=O)]:
    i: Size = untag_index(c)
    if below(i, it.size):
        return item(dup(published_item(it.items[i])), tag_index(i + 1))
    return end(none())

@macro(effects=reads(Thread.datastack_top) | writes(Thread.datastack_top) | allocates(Frame),
       feedback=read(entry.callee), spends=("fn", "a"), requires=exact[function]("fn"))
def push_exact(t: Thread, f: Frame, fn: Src, a: Args, fb: Fb[Call]) -> NewFrame:
    ce = fb.callee
    func: O = take(fn)
    fo = as_(Function, func)
    c = alloc_frame(t, ce.nslots, executable=dup(ce.code), previous=f, funcobj=func,
                    globals=fo.globals, builtins=fo.builtins, locals=null, frame_obj=null,
                    instr_ptr=ce.entry, ir_words=ce.words, return_pc=ce.entry,
                    return_slot=0, owner=FRAME_OWNED_BY_THREAD, flags=0)
    for k in each(ce.operands):
        c.slots[k] = take(operand(a, ce.first + k))
    if ce.closure:
        for k in each(ce.nfree):
            c.slots[ce.free_base + k] = dup(fo.closure.items[k])
    return c
```

### 2.3 Comparison

| Criterion | (a) parsed `.rop` | (b) staged builder | (c) restricted Python |
|---|---|---|---|
| Readability for C reviewers | Good.  Explicit blocks and joins match the generated C and the templates; ownership edges (`publish`, `retire`, block parameters) are visible where they happen. | Poor.  Blocks are objects, control flow is `with` statements, and the semantics hide in builder calls.  V8 replaced most CSA with Torque for this reason *(memory)*. | Best for straight-line logic and `match`.  But joins become variables assigned in branches (`z` above), so the owner state at a join is implicit.  Python's own meaning (`i + 1` as an unbounded int, `if` on a Python bool, `it.size` as attribute access) does not hold, and readers must unlearn it. |
| Abstraction | Typed macros, generics (`tick<K>`), operand modes (`over`).  Gains `each`, layouts and `alloc` (§3).  No general metaprogramming, on purpose. | Full Python metaprogramming.  It is powerful, but the reviewed artifact becomes the program that builds the graph, not the graph. | Macros are functions; generics via type parameters.  Metaprogramming must be banned to keep the source reviewable, and the ban is a convention the front end has to enforce. |
| Error reporting | Own spans and messages, already good (`rop_verify` messages name the rule, the value and the site). | Errors point at builder call sites through stack inspection.  Workable. | `ast` gives line and column.  As good as (a). |
| Static checking | The same checker for all three.  (a) also rejects a misspelt row at parse time. | Same checker, plus Python name errors at build time. | Same checker, plus an editor's type checker for names and arity, if the stubs are kept current. |
| Executing the semantics in tests | Through an evaluator over `rop_model` graphs (§2.4).  The evaluator serves all three forms. | Same as (a). | Runs directly on a model runtime.  But that runtime (a heap, frames, refcounts, PyValue tags, models of the leaf rows) is the same work as (a)'s evaluator, and the C leaves cannot run in Python in either form. |
| Back ends | Unchanged: they work on `rop_model`. | Unchanged. | Unchanged, after a structuring pass from `if`/`match` to blocks with parameters (an SSA conversion, as Numba does). |
| Migrating 13.9k lines | None for existing text.  The new constructs land row by row with the units of §7. | Scriptable: parse with `rop_syntax`, print with a new printer next to `rop_print.py`.  About 2 days of tooling, then review churn on every file.  Comments need carrying. | Scriptable, with residue.  Graphs with joins need care: of 314 arm and macro graphs, 61 have a block reached by two or more edges, and 39 have two or more such blocks; those become assigned variables or local functions, partly by hand.  About 3-4 days of tooling, then review churn on every file. |
| Build | The generator's own parser; any Python 3.10+ regen interpreter. | The regen interpreter runs the builder code. | The regen interpreter's `ast` must parse the source; `match` needs 3.10, PEP 695 generics need 3.12. |

### 2.4 Decision

**Keep (a), the parsed language, and extend it** (§3).  Add a reference
evaluator over `rop_model` graphs.

The reasons:
1. Half the language is declarations: effects, cases, feedback,
   facts, points, evidence.  Of the 13.3k lines of `.rop`, 6.5k are
   arm and macro bodies; the rest are declarations and comments
   (`add.rop`: 183 body lines of 417).  A dedicated syntax states declarations compactly; Python
   turns them into decorator keyword arguments and strings.
2. Linear ownership is the language's core (`B`/`O`, block parameters,
   `publish ... retire`).  Python syntax suggests garbage-collected
   values and implicit joins, which is the wrong model for exactly the
   part reviewers must check.
3. Executability belongs to the model, not to the front end.  A Python
   evaluator over `rop_model` graphs (about 600 lines), with the 74
   primitive models already in `rop_primitives.py` and the leaves called
   through `ctypes` into the build (as `test_ir_leaf` does), gives
   differential tests for every form.  Tracing's template evaluation
   mode in C (tracing §8.2) is the second leg.
4. V8 went from a staged builder to a parsed language *(memory)*.  (b)
   is the form the field moved away from.
5. Migration buys no semantics, and costs a churn of every file while
   the units of §7 are changing the same files.

(c) is the strongest alternative.  It would win if a Python reference
model became the central test strategy, for example property-based
fuzzing of whole arms in Python on every change.  Nothing in the current
plan needs that, and the model evaluator gives most of it.

Rejected: (b), for readability and for what the reviewed artifact
becomes.

## 3. The language changes

### 3.1 Layouts

```
layout Object c PyObject {
  type: Ptr<Type> mutable c ob_type;            // __class__ assignment writes it
}
layout Type : Object c PyTypeObject {
  version: U32 mutable c tp_version_tag;        // written only by PyType_Modified (a leaf)
  flags: U64 mutable c tp_flags;
}
layout List : Object c PyListObject dealloc owns(items) {
  size: Size mutable c ob_base.ob_size;
  items: Ptr<Array<V>> mutable c ob_item;
}
layout Tuple : Object c PyTupleObject dealloc owns(items) {
  size: Size init c ob_base.ob_size;
  items: Inline<Array<V>, size> init c ob_item;
}
layout RangeIter : Object c _PyRangeIterObject dealloc leaf {
  start: I64 mutable c start;
  step: I64 init c step;
  len: I64 mutable c len;
}
layout InlineValues c _dictvalues {
  valid: U8 mutable c valid;
  shape: U8 mutable c shape;
  values: Inline<Array<V>> mutable c values;
}
layout Frame c _PyInterpreterFrame dealloc custom(_PyFrame_Retire) {
  executable: Own<Ptr<Code>> init c f_executable;
  previous: Ptr<Frame> init c previous;
  funcobj: Own<Ptr<Function>> init c f_funcobj;
  ...
  slots: Ptr<Array<V>> init c base;
}
layout Thread c PyThreadState {
  eval_breaker: U64 mutable atomic c eval_breaker;
  datastack_top: Ptr mutable c datastack_top;
  ...
}
```

A field states its value kind (`V`, an owned value word; `B`, a borrowed
one; `Ptr<L>`; `Own<Ptr<L>>`; a scalar), its mutability (`init`: written
only while the object is unpublished; `mutable`; `atomic` for fields that
other threads write) and its C member.  The feedback entries
(`FB_LAYOUT`) and recipes (`RECIPE_LAYOUT`) in `rop_catalog.py` move into
the same form.  They are the precedent: the C struct stays hand-written,
and the generator checks it.

First layouts, from the visible helpers of §3.4: Object, Type, HeapType
(`_spec_cache`), InlineValues, Dict, DictKeys (unicode entries), List,
Tuple, RangeIter, ListIter, TupleIter, Cell, Function, Method, Code
(the fields a frame push reads), Frame, Thread, and the feedback entries.
Strings, sets and the dict's hash table internals stay behind leaves.

Verifier rules:
- Every field binds a C member.  The generator emits a static assert on
  the member's C type and takes the offset from C (`offsetof`), as
  `write_layout_checks` does today.
- A `load` or `store` names a field of the layout that the operand's type
  proves: `Obj<L>` comes only from `as<L>(v)`, which requires a fact that
  maps to `L` (`exact<list>` gives `List`, `type_version(o, r)` with a
  values recipe gives `InlineValues` through `inline_values`).
- `init` fields are stored only inside `alloc` blocks, or by leaves whose
  contract names them.
- Reference counts are not fields.  Only `dup` and `close` touch them.
- `dealloc leaf` holds only when the layout has no `V` and no `Own<...>`
  field.  `owns(f, ...)` must list exactly the owned fields.  `custom(SYM)`
  binds a C destructor with a review and contract entry.

The destructor class serves allocation sinking (how to materialize and
how to release an unmaterialized object) and the cost model.  After D3 it
no longer decides correctness: no release runs Python, whatever the class.

### 3.2 Field operations, facts and alias classes

- `load(o, L.f)`, `load(o, L.f[i])`, `store(o, L.f, v)`, `store(o, L.f[i], v)`.
  A load of a `V` field gives a `B` that is an *interior* borrow of `o`:
  it dies at any write to `L.f`, as interior references do today
  (`rop_verify.py`, `RefKind.interior`).  A store of a `V` field takes an
  `O` and gives back the old value as an `O` to retire.
- `fb_load(f, field)` reads a feedback entry field (the `Fb` layouts).
- **Alias classes are fields.**  `reads(...)` and `writes(...)` name
  fields or whole layouts (`writes(List.*)`).  A bare `reads` or `writes`
  means all fields, so the change is additive and leaves can stay coarse.
  The tracing design's ten hand-written classes (§7.1 there) map to field
  sets: `homes` = `Frame.slots`, `type` = `Type.version` and the type
  dict, `shape` = `InlineValues.shape`, `values` =
  `InlineValues.values`, `list` = `List.*`, `iter` = `RangeIter.*`,
  `thread` = `Thread.*`, `feedback` = the `Fb` layouts.
- **Facts are named predicates over fields**, defined once in the catalog:

  | Fact | Definition |
  |---|---|
  | `type_version(o, r)` | `load(load(o, Object.type), Type.version) == r.type_version` |
  | `has_values(o)` | `load(inline_values(o), InlineValues.valid) != 0` (a shape match implies it) |
  | `in_bounds(i, o)` | `i <u load(o, L.size)` for `L` in List, Tuple |
  | `exact<T>(v)` | `is_object(v) && load(as_object(v), Object.type) == &T` |

  A row or macro that declares `test(F)` is checked against F's
  definition.  For a macro, its body must compute the definition.  For a
  C row, its review evidence must name it.  The kill set of a heap fact
  follows from its definition: `type_version(o, r)` dies at writes of
  `Object.type` or `Type.version`, so a store to `List.items` no longer
  kills it.  This replaces `HEAP_FACTS` and the all-or-nothing `KILLS`
  with sets derived from declarations, which the verifier checks.  The
  tracer's guard elimination becomes CSE of loads plus compares under the
  same rule.

### 3.3 Allocation

```
let t:O = alloc Tuple(size: 2) { items[0] = a; items[1] = b; };
let c:NewFrame = alloc Frame in arena(thread, n) { ... };
```

`alloc L(...) { field = value; ... }` allocates and initialises every
`init` field.  It has the effect `allocates(L)` and the cases
`ok`/`cold err` when the allocator can fail.  `in arena(t, n)` places a
frame on the thread's value stack, and the dominating guard
`frame_space` makes it infallible.

Verifier rules: every `init` field is set exactly once.  Every `V`
initialiser is an `O`, which the object takes.  The result is an `O` (or
a `NewFrame`) that has not escaped until it is stored or published.
Allocation is not reentry: collection only schedules (`gc.c:2006`).

Allocation sinking (v1) works on `alloc` plus its stores.  An
unmaterialized object's snapshot entry is the layout and the SSA values
of its fields; the exit handler materializes it with the same `alloc`.
Virtual frames are this rule applied to `alloc Frame`.

### 3.4 Visible helpers and opaque leaves

The rule: a helper is a macro (visible) unless it is declared
`leaf`.  A leaf keeps its C body, `c SYMBOL as CONVENTION` and its
`evidence(review, contract)`, and gains PyPy's two marks: `pure`
(foldable on constants, like `@elidable`) and the default, opaque.

Counts (from `helpers.csv`; method in §8):

The tree has 98 primitives, 300 helpers, 56 macros and 258 arms.  Of the
300 helpers, 141 are visible candidates (V) and 159 stay leaves (L):

| V subclass | Rows | Examples |
|---|---|---|
| guard: boolean tests | 59 | 18 are one load or none (`default_eval_frame`, `events_pending`, `self_absent`, `no_weakrefs`, `recursion_budget`): these become primitives.  41 combine a tag test, a type test and a field compare (24 in `calls.rop`): these become macros. |
| frame | 29 | `push_exact`, `push_bound_exact`, `push_init`, `retire_frame_empty`, `retire_frame`, `deliver`, `depart`, `frame_space` |
| fb-read | 11 | `admitted_shape`, `admitted_instance_slot`, `admitted_global_module`, `poly_shape` (a bounded search) |
| container | 7 | list and tuple size and item, `list_exchange_locked` |
| attr store | 5 | `store_instance_locked` and the other slot stores |
| adapt | 5 | `tick<K>`, `backoff<K>`, `install<K>` (232 lines of C under it; a leaf in practice) |
| iter-step | 3 | `list_step`, `tuple_step`, `range_step` |
| other | 22 | cell reads and writes, exception-state moves, value moves |

| L subclass | Rows |
|---|---|
| protocol (generic object protocol; runs Python) | 64 |
| other (the `classify_*` adaptation classifiers, monitoring callbacks) | 38 |
| dict internals | 18 |
| exception machinery | 13 |
| generators | 9 |
| string building | 8 |
| allocation internals | 6 |
| import | 3 |

By file, V of all helpers: `calls` 53 of 85, `getattr` 12 of 19,
`values` 9 of 10, `core` 7 of 9, `displays` 8 of 18, `iteration` 8 of
17, `suspend` 8 of 17, `attrs` 7 of 21, `items` 4 of 15; `functions`,
`resume`, `text` and `tests` have almost none.  The full list is in
`helpers.csv`.

The visible rows need:
- **typed field access** on these layouts (rows that touch each): Thread
  34, Frame 34, feedback entries 27, Function 25, Type 23, Code 15, List
  9, Generator 7, InlineValues 6, Tuple 6, Cell 4, DictKeys 2;
- **bounded loops** in 18 rows (at most 4 operands, a poly table, a span
  of homes, a frame's slots); none needs an unbounded loop;
- **allocation** in 6 rows (cell, dict, two ints, list, tuple), plus the
  frame pushes as arena allocations;
- **calls to leaves** inside 30 rows (`list_resize`, `handle_poll`,
  object locks);
- **object locks**: several `*_locked` rows take a critical section.  The
  language gets `locked(o) { ... }`, which prints the critical section in
  the free-threaded build and nothing in the GIL build, so ports stay 1:1
  with their locks.  Traces are GIL-only (tracing §10.4) and drop it.

`each` is a bounded loop: `each k in lo .. hi { body }`.  Rules: `hi` is
read before the loop from an `init` field, a feedback field or an
immediate.  The body has no exits, no `runs_python`, `polls` or
`switches_frame`, and is ownership-balanced per iteration.  The C back
end prints a C loop.  The tracer unrolls it when the bound is a constant
in the trace (a feedback or code constant) up to a cap (16), and calls an
out-of-line copy of the macro otherwise.

### 3.5 The speculation construct

One model node replaces three forms:

```
branch row(args) {
  case_1 [likely|cold] -> Target(...);     // a block of the arm
  case_2 miss;                             // restart the word in its generic arm
}
```

- Each case edge has the facts its row declares (`test`, `ensures`), a
  frequency (`likely`, normal by default, `cold`) and a target (a block,
  or `miss`).
- A row's declaration gives each case a default frequency
  (`cases(fits(s), cold overflow(w))`, as today); a use may override it.
- `guard p(args) else miss;` is sugar for `branch p(args) { true -> next; false miss; }`.
  `call r(...) { ... }` with cases is the same node.  The adaptation
  macros' `branch` is the same node with normal frequencies.

The verifier labels each edge **restartable** (no action, no outstanding
owner, no home changed before it: today's `restart` rule) or
**post-action**.  A `miss` edge must be restartable (today's rule).  A
post-action cold edge can become a trace guard only if its path reaches
a declared point (a raise point or a publish) with no further action; the
verifier marks the others, and a trace compiles their path out of line
instead of exiting, because no interpreter state exists in the middle of
a word.

Lowering:

| Edge | Interpreter and stencils | Trace (path log front end) | Method tier |
|---|---|---|---|
| likely | fall-through | follows the path; the other edges are guards | the graph keeps it |
| normal | branch | the logged edge is followed, the others are guards | both kept, ordered by profile if any |
| cold | `__builtin_expect`, block placed out of line | a guard; restartable edges resume before the word, post-action edges at the word's declared point | a deopt point |
| miss | tail call to the generic arm | a guard resuming before the word | a deopt point |

This is what TV's rev 3 front end needs: the compiler settles a
multi-case row from the log and the feedback, and every edge not taken
becomes a guard with a resume state the verifier has already classified.
Tracing's "trace determinability" rule becomes: every edge is either
recoverable from {logged facts, edge, feedback} or `cold`.

## 4. The runtime-model changes

### 4.1 Frame locals (D1, and the choice for the user)

**Today.**  `framelocalsproxy_setitem` (`Objects/frameobject.c:304`) is
the one writer of fast slots.  It is reached from `update`, `setdefault`,
`|=` and pdb's `exec`.  Because a waiting frame's arm reads its operands
in place (borrowed homes), a write would free an operand the arm is
using.  The DSL defends with anchors: `anchor_for_call` dups each local
operand before a `runs_python` call (60 sites in 14 families; 86 `arg` reads), and
`retire [roots(a)]`, `retire_failed_call` and `retire_abandoned` close
them.  The verifier forces this: a home borrow may not cross a reentry
effect (`rop_verify.py:925`).

**What the anchors cost** (`anchors.txt`).  In `ir_tail_Add_Generic`,
an anchored local object operand costs about 19 instructions on the hot
path: a flag test and a conditional increment before the call, a null
test, a tag test and a decrement after it, plus a stack spill of the
`Anchors` struct for the cold paths.  An inline-number local costs about
12 and a temporary about 6.  A micro-benchmark (`z = a + b` with a
user `__add__`) costs about 46 instructions more per local operand than
with temporaries, interpreted (36 with the JIT on); that is an upper
bound.  Per kernel, counted with gdb hit counts on the anchoring arms:

| Kernel | Instructions | Anchoring arm executions | Anchored operands | Anchor instructions (upper bound) | Share |
|---|---|---|---|---|---|
| richards | 462M | 377k (`BranchTruth.Generic` 315k) | 432k | 8.2M | 1.8% |
| raytrace | 3.04G | ~1.4M (`Binary.Generic`, estimated from samples) | ~2.8M | ~55M | ~1.8% (±50%) |
| chaos | 815M | 251k | 406k | 7.7M | 0.95% |
| go | 1271M | 387k | 594k | 11.3M | 0.89% |
| deltablue | 109M | 11k | 15k | 0.3M | 0.27% |
| float | 651M | 3k | 4k | 0.08M | 0.01% |

The anchors run on a hot path only in the `*.Generic` and `*.Extended`
arms; specialized arms anchor only on their slow paths (`AttrWrite.Slot`
in `Slow()`).  So the anchors cost up to about 2% on call-heavy kernels.  Their larger
cost is in design: they are why the verifier forbids home borrows across
calls, and why tracing needed an epoch that may not elide them.
(An aside for the interpreter work: `BranchTruth.Generic` runs 315k
times in one richards run, which suggests a truth test that never
specializes.)

**Who writes** (`flocals.txt`):

| Class | Sites | Tests | Upstream tests among them |
|---|---|---|---|
| (a) the frame writes its own `f_locals` | 28 | 14 | 13 in `test_frame` (PEP 667 proxy tests), 1 project |
| (b) a callee writes a waiting caller | 44 | 35 | `test_frame::test_overwrite_locals`, `test_free_threading::test_races::test_racing_cell_set`, `test_peepholer::test_subscript_augassign_keeps_the_read_across_a_call`; the other 32 are this project's tests of anchors and home writers |
| (c) a tracer or debugger writes the traced frame | 17, plus pdb | 15, plus 6 `test_pdb` tests | pdb `!x = 1`, `__return__`, `__exception__`; `test_sys_settrace` 1 |
| (d) a suspended generator | 3 | 3 | all upstream |
| (e) a finished frame | 7 | 3 | 1 upstream |
| stdlib outside tests | pdb only (`pdb.py:740, 751, 1129, 1147`, `_exec_in_closure`, `_exec_await`) | | |

No stdlib module other than pdb writes `f_locals`.  `PyFrame_LocalsToFast`
has no caller.  `locals()` returns a snapshot (PEP 667), so its 28
`locals()[...] = ` lines in `Lib/` write nothing through.

**Option P, parking (recommended).**  A write through the proxy always
comes from C code (the proxy's `__setitem__` and its kin), so its target
frame is always waiting on a call, suspended or finished.  For a frame
that is waiting on a call, the write stores the new value and moves the
old owner onto the frame object's *parked* list (the proxy exists only
with a frame object).  Suspended and finished frames have no operation in
flight and release at once, as today.  It also sets a `disturbed` bit in the frame.  The parked
owners are closed when the frame retires.  A frame with a frame object
already takes the out-of-line retire (`frame->frame_obj != NULL` in
`_PyEval_RetireThreadFrameWithResult`), so that costs nothing on the
normal path.  This covers a frame writing its own `f_locals`: it is waiting on the
proxy call.  This is
CPython's stack semantics exactly: the in-flight operation keeps the
operand it already read, and the next read sees the new value.
- Arms: no post-call test is needed.  The interpreter does not cache
  homes across a call; borrowed operands stay alive because their owners
  are parked.
- Traces: the trace caches homes in its slot map.  After each opaque
  `runs_python` call it tests the frame's `disturbed` bit: one load and
  one branch, beside a call that costs 100 or more instructions.  When
  the bit is set it takes a post-call exit (the homes were flushed before
  the call, so the exit writes only the call's result) and the
  interpreter rereads the homes.
- What breaks: nothing upstream.  The project's tests that check anchors
  are rewritten to check parking.

**Option R, read-only.**  Writes through the proxy raise for any frame
that is running and not observed (a frame waiting on a call is running).
They are allowed when the frame is suspended or finished, and when it
executes in the observing evaluator.
- Only writes to fast slots need refusing; writes of extra names
  (pdb's `__return__` and `__exception__`, the mapping tests' extra keys)
  touch no home and can stay.
- What breaks: class (a) and (b): 14 upstream `test_frame` proxy tests
  plus 3 other upstream tests, and pdb writes to an upper frame (`up`,
  then `!x = 1`) when that frame was already running before tracing
  started (it switches evaluators only when the callee returns).
- What it saves: the trace's post-call `disturbed` test and about 100
  lines of parking code.  Arms save nothing, because under option P they
  need no test either.
- Note: "observed" must mean "executes in the observing evaluator", per
  frame.  If it meant "its code is instrumented", a waiting frame of an
  instrumented code could be written while a trace holds its homes, and
  traces would need the post-call test anyway.

Both options delete the anchors.  The difference is one load and branch
per opaque call in traces, against 17 broken upstream tests and a pdb
case.  **Recommendation: P.**  If the user prefers R's invariant ("a
running frame's homes change only by its own code"), R is sound with the
per-frame definition of "observed".

### 4.2 Debugger redirects of a waiting caller (D2)

The setter admits a jump of a frame with a call in flight only when the
waiting word is a `Call` or `CallKw`, the result is discarded and the
code has no exception table (`Objects/frameobject.c:3634-3641`).  A jump
of a caller waiting in `Add.Generic` raises "jump requires an unsupported
active call recipe" (checked on `rir90-release`).  The 43
`redirect_status` checks are all outside `calls.rop` (tests 11, items 7,
truth 4, and 21 more in 9 files).  So they and the `redirected` cases of
their macros (151 mentions, with `retire_abandoned` and
`discard_result`) guard a state the setter never creates.

Decision: refuse every jump of a frame with a call in flight, as
upstream does ("can't jump during a call").  Delete `pending_redirect`,
the 43 checks, the `redirected` cases, `retire_abandoned` and the Call
family's pending-redirect completion in `deliver`.  What breaks: 3 tests
in `test_ir_debugger_entry` (`test_callee_redirects_its_caller`,
`test_pending_ignored_call_jump`,
`test_used_result_inspection_does_not_authorize_jump`) and a few
`test_ir` redirect tests.  If the user wants to keep the Call-site
feature, keep it in `deliver` only and still delete the 43 dead checks.

### 4.3 Finalization (D3)

**The rule.**  Python never runs inside a release.  Deallocation is C:
decrement, cascade, free.  The Python parts are queued:
- An object whose type has `tp_finalize` (Python `__del__`, generators,
  coroutines, async generators and their awaitables, `_io` objects,
  asyncio Future and Task, socket, scandir, sqlite) is resurrected into a
  per-thread FIFO at `PyObject_CallFinalizerFromDealloc`
  (`Objects/object.c:606`), `gen_dealloc` and `_PyIOBase_finalize`.  The
  `_PyGC_FINALIZED` flag still makes it run once.
- Weakref callbacks are queued at the one place they run on a release:
  the last loop of `PyObject_ClearWeakRefs` (`weakrefobject.c:1098`),
  which already gathers `(ref, callback)` pairs.  Plain references are
  still cleared at once.
- The few C deallocators that call Python directly (`_tkinter`'s
  warning, the `PyErr_FormatUnraisable` calls in curses, sqlite statement
  and `unicode_dealloc`, and the dict, function, code and type watchers)
  queue their call instead.  Watchers that are C and run no Python keep
  running inline.

**Drain points.**  In order, with their cost:

| Point | When | Normal-path cost |
|---|---|---|
| The zero path of an inline close | an arm's retire reaches zero; today it parks the value and leaves through `close_dispatch`, after publish | none: the drain test sits in `close_dispatch`, which runs only when a close reached zero |
| `process_error` | every raise, after the frame is published | none on the normal path |
| The end of a `runs_python` leaf | before the leaf returns to its arm | one load and one branch per such call (below) |
| A poll | backedges, function starts | none: queueing sets an eval-breaker bit, which polls already test |
| `gc.collect()`, `PyThreadState_Clear`, interpreter finalization | explicit | none |

Root asked whether an arm needs a generated pending test after publish,
or whether the test can sit on the zero path of inline closes only.  It
can sit there only.  101 of 258 arms call a helper that declares `releases`
without `runs_python`, but after D1 and D2 nearly all of those calls are
gone or on error paths:

| Helpers | Arms | After D1 and D2 |
|---|---|---|
| `retire_abandoned`, `discard_result`, `discard_maybe_result` (redirect paths) | 47 | deleted (D2) |
| `retire_failed_call`, `retire_failed_args`, `retire_failed_held*`, `retire_failed_operand`, `retire_sources` | 70 | raise paths: drained at `process_error` |
| `push_*` (12 helpers) | 21 | they spend operands whose counts cannot reach zero (moves, and the bound method that the child counts).  The declaration becomes `spends` without `releases`. |
| `retire_frame`, `retire_frame_empty`, `deliver` | `Return.*` | become visible closes with the zero path above (§3.4) |
| `make_cell`, `close_completed_receiver` | 2 | visible closes |

Leaves that release inside C (a dict store replacing a value,
`list.clear`, the C functions behind `Call.Builtin*`) set the
eval-breaker bit when they queue, so the next poll drains.  That alone
is too late for about 28 upstream tests that read a finalizer's effect
in the statement after a C call (`test_dict`'s clear tests, `test_list`,
`test_math::test_prod`, `test_import`'s cleanup order).  So the contract
of a `runs_python` leaf gains one clause: **it drains the queue before
it returns.**  That is Python running inside a call that already runs
Python, with the frame already published, so the rule "Python never
runs inside a release" holds, and no verifier assumption changes.  It
costs one load and one branch at the end of each `runs_python` leaf
call, inside the leaf, beside a call of 50 to several hundred
instructions; arms gain nothing.  Leaves that release but do not run
Python (none on a hot normal path once the table above is applied) wait
for the next poll or the next `close_dispatch`.  On the kernels the count of such calls is the
anchoring arms' executions above plus native calls: at 2 instructions
each, richards gains about 0.8M instructions (0.17%), go 0.8M (0.06%),
chaos 0.5M (0.06%), before native calls.  And M1 deletes the
`redirect_status` load and branch that 43 of these arms run after the
same call today, so for them the change is net zero.

The tests show the drain at the word is needed, and polls alone are not
enough.  Polls alone break `test_unpack`'s frame-depth check, `test_call`'s
argument lifetime test and the `del x; self.assertEqual(flag, ...)`
pattern in `test_iter`, `test_descr` and `test_rc_runtime`.

**What breaks** (`finalization.txt`):
- Of 173 upstream tests with a `__del__` class, 107 call `gc.collect()`
  or run a subprocess (drained there).  Of the other 66, I read all:
  about 14 release in a Python statement and 28 inside a C call, and all
  of these pass with the drain at the word.  4 need the drain at thread
  and interpreter clear, and about 15 are false positives.
- **One upstream test breaks under any deferral**:
  `test_sort::test_key_with_mutating_del` expects a key's `__del__`,
  run inside `list.sort`, to make `list.sort` raise "list modified
  during sort".  It is rewritten to check the list after the sort.
- Three tests pass but lose their intent: `test_gc_verify::test_owners_held_during_release`,
  the `test_capi` heap-type `__del__` refcount test, and the `test_dict`
  clear-reentrancy tests.
- This project's finalizer-reentrancy tests (part of 64 project files
  that use `__del__`) are rewritten once, to check the queue order.
- The queue must be FIFO in zero-count order, preserve the pending
  exception, queue the finalizer before the weakref callbacks, and drain
  in the frame that released (`test_unpack` reads `sys._getframe(2)`).

**What it buys.**  `releases` leaves `REENTRY` in `rop_verify.py`.  A
home borrow crosses a release.  Heap facts survive a release, because a
dealloc writes only unreachable objects and weakref objects, whose
fields no fact names.  `retire_frame_empty` no longer NULLs each local
before its close "so that a finalizer sees a consistent frame", and
close order stops mattering.  The `no_weakrefs` guard of
`Call.BoundExact` goes.  In traces, CLOSE is never reentrant (§6).

## 5. Feedback as the input of optimizing tiers

The per-word feedback is the input a trace compiler (TV rev 3: path log
plus IR words plus templates plus feedback) or a method tier reads.  The
comparison with V8's feedback vector *(memory)*:

| V8 feedback | Ours | Gap |
|---|---|---|
| Property-access IC: maps and handlers, up to 4 (polymorphic), then megamorphic | `Fb<Attr>`: one recipe (type version, shape or keys version, offset or index, descriptor, class value), or a poly table of 2-4 rows (`GetAttr.PolyShape`) | none for attributes |
| Keyed and element access | `Fb<Item>` records type versions; arms per container kind | none that a tier needs now |
| Binary-op and compare hints (SignedSmall, Number, String, Any) | the installed arm (`Add.Int`, `Add.Float`, `Add.Text`, generic); `Fb<Binary>.kind` | a site that has gone generic forgets which types it saw.  The trace's path log carries the kinds on its path, so traces do not need more.  A method tier would like a type set for generic sites; the cost is a store in the generic arm, which is already slow.  **Defer to the method tier.** |
| Call IC: target (or megamorphic) and call count | `Fb<Call>`: function version and callee facts for exact sites; nothing at `Call.Generic` and `CallKw.Generic` | **the target at generic sites.  Add it.**  The generic arm already does the slow work; storing the callable's identity or function version and a saturating count costs a few stores there and nothing on specialized arms.  TV wants it to inline at generic sites without a log entry; a method tier needs it for inlining decisions. |
| Call counts for inlining heuristics | none per site; a warm-up counter per code | covered by the generic-site count above, and by the baseline's counters for exact sites if a method tier needs them.  Not on the interpreter's normal path. |
| Branch feedback | none in V8's Ignition either; V8 prunes through missing type feedback | **skip.**  A store per branch on the normal path is not worth it while traces have a path log.  A method tier gets direction counts from the baseline's copies if it needs them. |
| Allocation sites (elements-kind transitions, pretenuring) | none | **skip.**  We have no elements kinds and no generational moving collector.  Allocation sinking needs escape analysis, not site feedback. |
| Field representation and constness, tracked in maps (field type, const fields) | none: inline values hold any PyValue | the trace guards a slot's kind at the load (tracing §8.5).  A method tier would want per-shape slot kinds; the cost is a check on every attribute store.  **Defer**, and measure first. |

Two properties make the feedback usable as compile-time input, and the
DSL already has both: every read of feedback is declared
(`feedback(read(entry.f))`), and every field has a declared layout.  The
specializer's lattice (an arm per admitted state, `again` on a change) is
V8's IC state machine with the state stored as the arm.  What it lacks is
V8's "megamorphic but here is what I saw" memory, which is the generic
type-set and call-target gap above.

## 6. Effects on the tracing design (for TV)

| Mechanism in rev 2/rev 3 | After these decisions |
|---|---|
| Release epoch, `EPOCH_GUARD` after reentrant releases | **Gone.**  No release runs Python (D3).  A CLOSE is a decrement and a cold C call at zero.  Queued finalizers set the eval-breaker bit; the trace's next `POLL_GUARD` exits and the interpreter drains. |
| Leaf or reentrant split, the leaf type list, `_PyObject_DestroyMayReenter` | **Gone.**  The destructor class is only a cost hint. |
| Frame-locals epoch bumps | **Gone.**  Under P, a post-call test of the frame's `disturbed` bit after each opaque `runs_python` call; under R, nothing. |
| Epoch after `runs_python` calls; kill mode versus speculate mode per site | **Gone.**  Homes survive every call (D1).  Heap facts die at `runs_python` in v0, and are kept by watchers in v1 with the trace's invalidation flag (PyPy's `guard_not_invalidated`).  The epoch's other sources (GIL reacquisition, activations from C) protected only homes and facts, which are now covered. |
| Anchors, and "an anchor DUP may be elided only by declaration" | **Gone** (D1). |
| FLUSH before `runs_python` calls | **Kept.**  Readers of a waiting frame (`f_locals` reads, tracebacks, `inspect`) need coherent homes.  PyPy-style forcing on inspection is a later option. |
| Redirect guard after calls | **Gone** (D2).  The continuation guard after an inlined return stays: the monitoring walk still rewrites a waiting caller's `return_pc`. |
| Hand-written alias classes (§7.1) | **Derived from fields** (§3.2).  The tracer keys load CSE, store-to-load forwarding and fact kills on field ids. |
| `list_step` decomposition (U2) | **Absorbed** into migration unit M7: the rows are written visible once, and the interpreter, stencils and templates all come from them. |
| Three guard sources (§5.1) | **One** (§3.5), with each edge's resume class already proven. |
| Inlining through `push_*` | All 25 `exit enter(` sites inline by one rule: guards, then `alloc Frame` with stores, then `exit enter`.  v1 virtual frames are allocation sinking of that `alloc`. |

**The trace IR's operation set** becomes:

| Class | Operations |
|---|---|
| Constants | int, double, value word, static or immortal object, code, feedback fields |
| Fields | `LOADF field obj [index]`, `STOREF field obj [index] v` (field ids carry offset, kind, mutability and alias class; frame homes are `Frame.slots`) |
| Allocation | `ALLOC layout [arena]` with `STOREF` initialisers (v1 sinks them) |
| Primitives | the primitive rows (tag tests, untag and tag, checked and double arithmetic, compares) |
| Guards | `GUARD cond -> snapshot`, one kind, its resume class from the verifier |
| Leaf calls | `CALL leaf(args)` with declared effects, ownership and facts |
| Ownership | `DUP`, `CLOSE` (never reentrant) |
| Frames | `ENTER`, `LEAVE` (the switch after an `ALLOC Frame`, and the pop) |
| Control | `LOOP`, `PHI`, `POLL_GUARD`, `LINK`, `EXIT`, `FLUSH`, the post-call `disturbed` guard (option P) |

Gone from rev 2's list: `HLOAD`/`HSTORE` as separate kinds (they are
`LOADF`/`STOREF` of `Frame.slots`), `EPOCH_GUARD`, `FPUSH`/`FPOP` as
opaque operations.

## 7. Migration plan

Each unit leaves the interpreter and the baseline passing (smoke set per
unit; full suites at the joins marked). Sizes: S about 2-4 agent-hours,
M 4-8, L 8-16; guesses.

| Unit | Goal | Size, model | Depends on |
|---|---|---|---|
| **M1** Redirect cleanup | Refuse jumps of a frame with a call in flight.  Delete `pending_redirect`, the 43 `redirect_status` checks, the `redirected` cases, `retire_abandoned`, and the pending-redirect completion in `deliver`.  Update `test_ir_debugger_entry` and the redirect tests. | S-M, Sonnet (Opus review of the setter change) | none |
| **M2** Parked writes | The parked list on the frame object, the `disturbed` bit, the proxy writer change; or option R if the user picks it. | M, Opus | none |
| **M3** Anchors out | Delete `anchor_for_call`, `arg`, `retire_failed_call`'s anchor part and `roots(...)` debts at the 60 sites.  The verifier lets home borrows cross `runs_python`.  Rewrite the anchor tests.  Record per-arm instruction deltas. | M, Sonnet fan-out per family after an Opus checker change | M2 |
| **M4** Finalizer queue | The FIFO, the hooks in `object.c`, `genobject.c`, `iobase.c`, `weakrefobject.c` and the direct callers; the drain at `close_dispatch`, `process_error`, polls, `gc.collect()` and teardown; the drain before each `runs_python` leaf returns; `push_*` declarations corrected to `spends` without `releases`.  `releases` leaves `REENTRY`.  Rewrite `test_sort::test_key_with_mutating_del` and the project's reentrancy tests.  **Full suites (release and assert) at the end.** | L, Opus | M1 |
| **M5** One speculation construct | The model node, edge frequencies and targets, the restartable/post-action labelling; `guard` and `cold` as sugar.  The C output must not change (byte-identical arms are not a gate, but large deltas are flagged). | M, Opus design, Sonnet edits | none |
| **M6** Layouts and field operations | `layout`, `load`/`store`, `Obj<L>`, `as<L>`, facts as field predicates with derived kills, alias classes as fields.  Move `FB_LAYOUT`/`RECIPE_LAYOUT` into the form.  Declare the first layouts (§3.1). | L, Opus | M5 |
| **M7** `alloc`, `each` and the hot visible helpers | The two constructs; then `list_step`, `tuple_step`, `range_step`, the `admitted_*` and global readers, the boolean guard helpers, `push_exact`, `push_bound_exact`, `push_init`, `retire_frame_empty`, `deliver`, `events_pending`, `frame_space` as macros.  **Full suites at the end; timing recorded.** | L, Opus for the constructs, Sonnet fan-out for rows | M6 |
| **M8** The rest of the visible helpers | The remaining V rows of §3.4, family by family; the remaining `push_*` with their binding leaves.  Leaves marked `leaf` (and `pure` where true). | L total, Sonnet fan-out (Haiku for the guard-helper conversions) | M7 |
| **M9** Reference evaluator | A Python evaluator over `rop_model` graphs with primitive models and leaves through `ctypes`; a differential test of every arm against the build on generated operands. | M, Sonnet | M6 |
| **M10** Generic-site call feedback | The callable identity or function version and a saturating count at `Call.Generic` and `CallKw.Generic`. | S, Sonnet | none |
| **M11** Documentation | `register-ir.md`, `call-and-frame-lifetimes.md` (reentry section), `lifetimes-and-language-semantics.md`, the language reference. | S, Sonnet | each landing |

Order: M1 and M5 start at once (independent); M2 and M10 alongside; M3
after M2; M4 after M1; M6 after M5; M7 after M6; M8 and M9 after M7 and
M6.  Two Opus units at a time at most: (M2, M5), then (M4, M6), then M7.

**What tracing v0 can start now.**  TV rev 3's recorder hook in the
observing evaluator, the path-log format, saved-log replay, the baseline
backedge counter, the trace manager (penalties, blacklisting), and the
backend scaffolding (emitter, linear scan, exit stubs, code memory) do
not depend on the DSL's form.  They can start before M1.  The trace
templates and the optimizer passes should start on the new form after
M6, and inlining through `push_*` after M7.  TV's U1 (DSL work for traces)
shrinks to the template product and the fold and lowering tables, since
M5-M7 supply the rest; TV's U2 is absorbed by M7.

## 8. Method and limits

- Helper classification: every `extern helper` row read with its C body,
  classified by a rule of thumb (visible when the body is loads, tests
  and stores over runtime-owned layouts with at most a bounded loop; leaf
  when it enters hash tables, string building, generic protocols, or more
  than about 60 lines).  The boundary rows are judgement calls; the
  totals are good to about ±10.
- Anchor cost: static instruction counts from `objdump` of
  `ir_tail_Add_Generic` in `rir90-release`; dynamic executions from gdb
  breakpoint hit counts on the anchoring arms (`loops=1` workloads, JIT
  off); totals from `perf stat -e instructions:u` less the 100.6M of
  startup.  19 instructions per operand assumes every anchored operand
  is a local object, so the shares are upper bounds.  raytrace was too
  slow under gdb and is estimated from `perf record` samples.
- Finalization: an AST scan of `Lib/test` for `__del__` and weakref
  callbacks, then manual reading of the 66 tests without a gc call.  A
  prototype queue was not built, so the "passes" column is reasoned, not
  run.  The first act of M4 is to run the suites with the queue.
- f_locals: `rg` of `Lib/`, `Objects/`, `Python/`, `Modules/` for every
  write path into the proxy, classified by the target frame's state.
