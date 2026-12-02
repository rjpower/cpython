# Native boundary: borrowed results from PyValue storage

Source references are to the golden runtime tree (`pyjit/golden`). Status:
[STATUS](../STATUS.md).

## Decision

Legacy C APIs hand out a borrowed `PyObject *` read from argument storage.
Tuples and dicts store canonical `PyValue`s (see [pyvalue.md](pyvalue.md)), and
an inline int or float has no object to lend. Container getters
(`PyTuple_GET_ITEM`, `PyDict_GetItem`, ...) return owned references; that is
the [extension API](extension-api.md). This document covers the borrowed
boundary that remains: the `PyArg_*` parsers on a tuple or kwargs dict.

Each thread state holds a **borrow stack** of owned references. The runtime
opens a **borrow scope**, a mark on that stack, around every call into a
native function body and every eval-loop activation. A parser that must hand
out a `PyObject *` for a stored `PyValue` pushes an owned reference (a fresh
box for an inline scalar, else a new reference) and returns that pointer as
borrowed. The scope releases the entries when the native body returns. Parser
signatures are the upstream ones. Explicit scopes exist only for loops,
embedders and the few runtime functions that turn a tuple into an object
vector.

Why a stack and not an owner argument on each parser:

- The lifetime wanted is the native frame, and the runtime already brackets
  that call. A scope argument would add a declaration, a Begin and an End on
  every exit path to every parse call in every extension.
- A parse pushes at most the tuple's length plus the keyword values it
  matched, so growth is bounded by the parse, not by reads. Container getters
  stay owning for the opposite reason: a getter that pushed would grow with
  every read of a loop.
- A missing scope retains entries until an outer scope exits. It is
  memory-safe. A misplaced eval floor or an Exit out of LIFO order is not
  (see "The release invariant").

Value-form natives take `PyValue` arguments and push nothing; see
[value-api.md](value-api.md). The stack serves object-form natives. When the
interpreter calls a builtin that has no value form, an extension `tp_call` or
an extension vectorcall, `_PyValue_CallAdapter` (Objects/call.c) builds the
object vector in a C array (heap above 16 words), boxes inline arguments,
opens a native-call scope around the call and drops the boxes after it.

## API and lifetime contract

### Internal: `Include/internal/pycore_borrow.h`, `Python/borrow.c`

The chunk and stack types are in `Include/internal/pycore_tstate.h`
(`_PyBorrowChunk`, `_PyBorrowStack`, `_PyBorrowBase`) because
`_PyThreadStateImpl` embeds the stack as field `borrow`. The first chunk is
embedded in the thread state with 1024 slots (`_PY_BORROW_BASE_SLOTS`), so the
first scope of a thread allocates nothing.

| Name | Meaning |
|---|---|
| `_PyBorrowMark` | A stack top, `PyObject **`. |
| `_PyBorrowScope_Enter(tstate)` | Returns the current top. Inline. |
| `_PyBorrowScope_Exit(tstate, mark)` | If `top != mark`, calls `_PyBorrowScope_Release`. Inline. |
| `_PyBorrowScope_Release(tstate, mark)` | Pops and decrefs entries above `mark`, newest first. Cannot fail, leaves the error indicator alone, and is reentrant: a deallocator may push above `top` and release its own entries. |
| `_PyBorrowCall_Enter(tstate, &was_in_call)`, `_PyBorrowCall_Exit(tstate, mark, was_in_call)` | A scope for a native callee that an adapter runs for the eval loop. Sets `in_call` so pushes request no eval-breaker release, because Exit releases them; an eval loop that the callee runs clears `in_call` for its activation. |
| `_PyBorrow_Keep(owned)` | Steals `owned`, pushes it, returns it as borrowed until the scope exits. On allocation failure releases `owned`, sets MemoryError, returns NULL. |
| `_PyBorrow_TupleItems(tuple, n)` | Returns the first `n` items (0 <= n <= size) as one contiguous read-only run. Items that are objects are borrowed from the tuple; only inline scalars are boxed, and the boxes stay until the scope exits. The caller keeps the tuple alive. `n == 0` returns a static array and pushes nothing. The caller checks arity first, so a rejected call (`f(*range(10**7))` to a one-argument function) pushes nothing. The only failure is memory (NULL, MemoryError). The run has no slot before element 0: never pass `PY_VECTORCALL_ARGUMENTS_OFFSET` with it. |
| `_PyBorrow_ValueVector(values, n)` | The vector form `_PyBorrow_TupleItems` uses: an offset slot, then `n` borrowed object pointers, then a tagged skip entry that release steps over. Inline values get owned boxes above the skip entry. The caller keeps `values` alive and holds its own scope. |
| `_PyBorrow_RequestRelease(tstate)` | Sets `_PY_BORROW_RELEASE_BIT` in the eval breaker. A no-op outside an eval loop (`eval_floor == NULL`) and inside a native-call scope (`in_call`). `_PyBorrow_Keep` and `_PyBorrow_TupleItems` call it. |
| `_PyBorrowStack_Init`, `_ReleaseAll`, `_Fini`, `_Visit` | Thread-state lifecycle and the GC verifier's view (Python/gc_verify.c). Visit skips vectors. |
| `_PyBorrow_Depth(tstate)` | Number of entries, for tests and debug checks. |

`_PyBorrow_TupleItemsFor` (Include/internal/pycore_value_api.h) names the box
site in `Py_STATS` builds and is `_PyBorrow_TupleItems` elsewhere.

Implementation rules for `Python/borrow.c`:

- **Chunks.** A push that does not fit takes the cached `spare` chunk or
  allocates `max(n, 1024)` slots (`borrow_grow`) from `PyMem_RawMalloc`, so any
  thread can free a thread state's chunks. A run never straddles two chunks.
  Release keeps an emptied chunk as `spare` only when it has exactly 1024 slots
  (`borrow_chunk_retire`), so one long tuple does not pin memory.
- **Release** re-reads the stack fields on every iteration, because a
  deallocator may push or pop. It steps over skip entries without decref.
- **Eval-breaker bit.** `_PY_BORROW_RELEASE_BIT` is `1U << 7`
  (Include/internal/pycore_ceval.h). `_Py_HandlePending` tests it after pending
  calls, the finalizer queue and GC have run, because they can push. If set it
  clears the bit and exits to `eval_floor` (Python/ceval_gil.c).
- **Reentry.** `_PyEval_EvalFrameLoop` (Python/ceval.c) saves `eval_floor` and
  `in_call`, sets `eval_floor = top` and `in_call = 0`, runs, exits to the
  floor and restores both. On exit it renews the request only if the bit was
  set at entry and `top` is above the outer floor. Entries below the nested
  floor can only have requested a release before the activation started, so
  that is the only request the activation can consume.
  A live argument vector sits above the outer floor during every callback from
  a builtin; it requested nothing, so a callback does not run
  `_Py_HandlePending` for it.

### The release invariant

The eval-breaker release is safe only under this invariant:

> When `_Py_HandlePending` releases, no live C frame between the eval floor
> and the current instruction holds a mark or a borrow.

Every caller of `_Py_HandlePending` (`check_periodics` in
Python/ceval_macros.h and the leaf in Python/ceval_leaves.h) is at an
instruction boundary, where all native code that the activation called has
returned. The floor is therefore set in `_PyEval_EvalFrameLoop`, which
`_PyEval_EvalFrameDefault` runs, and not in the inline `_PyEval_EvalFrame`
wrapper. A PEP 523 hook (the perf trampoline in Python/perf_trampoline.c,
`record_eval` in Modules/_testinternalcapi.c, third-party evaluators) runs C
code between the wrapper and the evaluator; anything it pushed would be
released while live. The wrapper opens a scope for the hook instead.

A broken invariant is worse than a dangling borrow. Release leaves `top` below
a live mark; the owner's later Exit then pops entries of outer scopes and runs
off the bottom chunk. Debug builds catch this (see "Debug checks").

### Public: `Include/cpython/modsupport.h`

```c
typedef struct { void *_mark; } PyBorrowScope;
PyAPI_FUNC(void) PyBorrowScope_Enter(PyBorrowScope *scope);
PyAPI_FUNC(void) PyBorrowScope_Exit(PyBorrowScope *scope);
#define Py_BEGIN_BORROW_SCOPE \
    { PyBorrowScope _py_borrow_scope; PyBorrowScope_Enter(&_py_borrow_scope);
#define Py_END_BORROW_SCOPE \
    PyBorrowScope_Exit(&_py_borrow_scope); }
```

`PyArg_Parse`, `PyArg_ParseTuple`, `PyArg_ParseTupleAndKeywords`, the `Va`,
`_SizeT` and `_PyArg_*` variants, `PyArg_UnpackTuple` and `PyArg_ParseArray*`
keep their upstream signatures.

### Lifetime contract

1. A borrow scope is the interval between Enter and Exit on one thread. Scopes
   nest strictly.
2. The runtime opens a scope around every call into a native function body
   made through the call protocol and around every eval-loop activation. At
   instruction boundaries it also releases entries left by slot code that
   bytecode called directly.
3. Object outputs are borrowed references valid until the innermost scope open
   during the parse exits: the `O`, `O!`, `S`, `U` and `Y` outputs, the object
   passed to an `O&` converter, objects inside a nested `(...)`, and every
   object written by `PyArg_UnpackTuple`.
4. Pointer outputs (`s`, `z`, `y`, `s#`, `z#`, `y#`) stay valid while their
   object lives, which is at least as long as rule 3.
5. To keep an output past its scope (in an object or global, returned, or used
   after `Py_END_BORROW_SCOPE`), take a strong reference. The stored args tuple
   does not keep an `O` output alive for the caller.
6. Owned outputs (`es`, `et`, `es#`, `et#`, the `*` buffer formats, `O&`
   results) keep their upstream ownership. The stack never owns them.
7. Release is LIFO, cannot fail and leaves the error indicator unchanged. A
   deallocator that runs during release may parse; its entries are released by
   the same loop.
8. Code outside every scope uses the thread's base region: code before the
   first eval loop, core initialization (`pyinit_core`), embedders between
   `PyGILState_Ensure` and `PyGILState_Release`. Long-running code there opens
   an explicit scope. No explicit scope may span `Py_FinalizeEx`.
9. Growth bound. Per parse a scope gains at most the tuple's length (bounded by
   `min(nargs, max)`), plus the length of a nested `(...)` tuple, plus the
   keyword values matched, plus up to `len(kwargs)` keys on the
   extraneous-keyword error path. The bound is transitive: it sums every parse
   made while the scope is innermost, including parses in slot code, setters,
   converters, and direct `tp_new`, `tp_init` and vectorcall bodies that C code
   calls and that open no scope. Loops of parses need their own scope (rule L
   below).

### Thread-state lifecycle

`init_threadstate` calls `_PyBorrowStack_Init`. `PyThreadState_Clear` calls
`_PyBorrowStack_ReleaseAll` twice: first, and again after the finalizers that
Clear runs, because those parse. `interpreter_clear` releases the finalizing
thread's entries a third time after its finalizer drain. `free_threadstate`
calls `_PyBorrowStack_Fini`, which frees the chunks; debug builds assert the
stack is empty. Pushes after Clear are legal, so there is no "cleared" state.
`_Py_Finalize` and `Py_EndInterpreter` release the base region after atexit
callbacks and before `finalize_modules`, so objects retained there run
`__del__` before module teardown. A thread that still has a frame (a daemon
thread stopped in mid-evaluation) keeps its entries, as it keeps its frames,
because GIL-free code may still read them.

## Entry points that establish scopes

Each trampoline wraps only the body call:

```c
_PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
PyObject *result = meth(PyCFunction_GET_SELF(func), args, nargs);
_PyBorrowScope_Exit(tstate, mark);
```

| File | Functions |
|---|---|
| Python/ceval.c | `_PyEval_EvalFrameLoop` (floor, per activation); `_PyEval_CallMethodDescriptorO` and `_PyEval_CallMethodDescriptorNoArgs` |
| Include/internal/pycore_ceval.h | `_PyEval_EvalFrame`: a scope around a PEP 523 hook |
| Python/ceval_gil.c | `_Py_HandlePending`: the release to `eval_floor` |
| Include/internal/pycore_call.h | `_PyObject_VectorcallTstate`: the generic vectorcall dispatch, which reaches builtin-type `tp_vectorcall` and third-party function objects |
| Objects/methodobject.c | `cfunction_vectorcall_FASTCALL`, `_FASTCALL_KEYWORDS`, `_FASTCALL_KEYWORDS_METHOD`, `_NOARGS`, `_O`, `cfunction_call` (METH_VARARGS), `_PyCFunction_CallScoped` |
| Objects/descrobject.c | `method_vectorcall_FASTCALL`, `_FASTCALL_KEYWORDS`, `_FASTCALL_KEYWORDS_METHOD`, `_NOARGS`, `_O`; `method_value_call_varargs` and `wrapperdescr_value_raw_call` (the latter covers the `wrap_*` slot wrappers) |
| Objects/call.c | `_PyObject_MakeTpCall`, `_PyObject_CallFunctionVa` and `callmethod` (tuple-to-vector bridges through `_PyBorrow_TupleItemsFor`); `adapter_call` and `value_tp_call` (native-call scopes) |
| Objects/typeobject.c | `_Py_type_call` (one scope around `tp_new` and `tp_init`), `type_call_value`, `_PyType_CallWithOriginalDict`, `tp_new_wrapper` |
| Python/ceval_call.c | `eval_frame_push_and_init_ex_code` (`*args`/`**kwargs`: reads positionals with `_PyBorrow_TupleItems` for `_PyStack_UnpackDict`) |
| Objects/unicodeobject.c | the four codec error-handler callers: a scope per handler result, so a long input does not hold entries until the codec returns |
| Modules/_pickle.c | `save_reduce` and `load_newobj`: a scope per reduction and per `tp_new` call |
| Python/pylifecycle.c | `init_interp_main` (Enter/Exit around `init_interp_main_impl`); `_Py_Finalize` and `Py_EndInterpreter` (release of the base region) |
| Python/pystate.c | `init_threadstate`, `PyThreadState_Clear`, `interpreter_clear`, `free_threadstate` (lifecycle, above) |

Covered without new code:

- **Module init** runs under `_imp.create_dynamic` and `_imp.exec_dynamic`, which
  are builtin functions.
- **Finalizers, GC and weakref callbacks** run inside whatever scope triggered
  them. Python-level `__del__` and callbacks enter through `_PyEval_EvalFrame`.
- **atexit and `Py_AddPendingCall` callbacks.** atexit callbacks use the call
  protocol. Pending calls run in `_Py_HandlePending`, which releases after
  them. `Py_MakePendingCalls` inside a native body leaves its pushes in that
  body's scope.
- **C trace and profile functions** (`PyEval_SetTrace`) run inside instrumented
  instructions, so the eval-breaker bit releases their entries.
- **Setters and member descriptors** can parse (`PyArg_Parse(arg, "i")` in
  `set_min_max_proto_version`, Modules/_ssl.c). They follow the slot rule below.

**Slots, `tp_new` and vectorcall bodies called from C.** Slots such as
`tp_iternext`, `tp_richcompare`, `tp_hash`, `nb_*`, `sq_*`, `mp_*`,
`tp_getattro`, `tp_descr_get`, `tp_repr` and `bf_getbuffer` open no scope.
Called from bytecode, the eval-breaker bit releases their pushes. Called from a
C loop (`map_next` and `zip_next` in Python/bltinmodule.c, `list.sort` calling
`tp_richcompare`), their pushes stay in the caller's scope until it exits. That
is memory-safe and is the transitive bound of rule 9.

**Generators and coroutines.** Native code cannot suspend, so a scope never
spans a yield. Each resumption from C is a new activation with its own floor.
Resumption from Python (`SEND`, `FOR_ITER_GEN`) stays in the current
activation, which is safe because the native code that pushed has returned by
the next instruction boundary.

**Reentrancy.** When a native body calls back into Python, the nested
activation's floor sits above the body's entries, so releasing the nested
activation cannot touch them. A slot that parses and then runs Python is the
harder case: the nested activation can consume the per-thread release bit, so
on exit it renews the request (see "Reentry"). `longjmp` across an activation
skips the floor restore; that is already undefined behaviour in CPython.

**Exceptions and threads.** C code returns through the trampoline's single
exit, and Exit does not touch the error indicator. Each thread has its own
stack, in `_PyThreadStateImpl`.

## Parser rules (`Python/getargs.c`)

- **Arity first, then the run.** Every tuple parser checks arity, then calls
  `_PyBorrow_TupleItemsFor(tuple, n, ...)` with `n` bounded by what it reads:
  `vgetargs1_impl` (`nargs`, after the min/max check), `vgetargskeywords_impl`
  (`keywords_positional_limit`), `vgetargskeywordsfast_impl`, `PyArg_UnpackTuple`
  and `converttuple` (the nested `(...)` run, pushed only when the length
  matches). A rejected call pushes nothing. Compat-mode parsers over a stack
  array push nothing.
- **Dict values are kept.** A value from `kwargs` is boxed if inline and pushed
  with `_PyBorrow_Keep` in `vgetargskeywords_impl`, `vgetargskeywordsfast_impl`
  and `unpack_keywords`. Values from the caller's `kwnames`/`kwstack` are
  borrowed from that stack (`find_keyword`, `find_keyword_str` return borrowed
  references; the parser decrefs the owned result back) and are not kept.
- **Extraneous-keyword path.** The error loop in `vgetargskeywords_impl`
  keeps up to `len(kwargs)` keys with `_PyBorrow_Keep`; rule 9 counts them.
- **Keyword names** come from the parser's interned keyword tuple or
  `kwnames`, which hold only str, and are read as borrowed objects.
- **Failure.** `_PyBorrow_TupleItems` and `_PyBorrow_Keep` fail only with
  MemoryError; the parser returns through `cleanreturn` or the `seterror`
  path, which defers to the set exception.
`PySequence_Fast_ITEMS` and `PySequence_Fast_GET_ITEM` are still defined in
Include/cpython/abstract.h. No C file in the tree uses them. They read
`ob_item` as a `PyObject **` and are not valid on a tuple that stores
`PyValue`s.

## Caller migration rule

For the handwritten `PyArg_*` calls in extensions:

- **Default.** No source change; rebuild.
- **Rule L (loops).** If a parse runs inside a loop whose trip count depends on
  input, wrap the loop body in `Py_BEGIN_BORROW_SCOPE` ...
  `Py_END_BORROW_SCOPE` and take a reference to anything kept past the body. As
  with `Py_BEGIN_ALLOW_THREADS`, `break`, `continue` and `return` must not leave
  the block. A skipped Exit delays release; it does not dangle.
  Embedders that parse in long loops outside any callback need it too.
- **Rule E (escapes).** Every parsed object stored in a struct field, global or
  cache, or returned, is taken with `Py_NewRef`. To audit, look for assignments
  of a parse output to `->field` with no `Py_NewRef`, `Py_INCREF` or
  `Py_XSETREF` near the parse. An escape shows only when the value was inline,
  because other objects stay alive through their source tuple or dict. Run the
  suite under ASan with inline-valued inputs to find the rest.
- **Error paths.** Do not wrap `Py_DECREF` in saved-exception blocks;
  deallocators preserve the pending exception.

Parse loops that are scoped in the tree: the codec error-handler callers in
Objects/unicodeobject.c, `save_reduce` and `load_newobj` in Modules/_pickle.c.
A lexical census names more candidates: Modules/socketmodule.c (two loops),
Modules/_ctypes/_ctypes.c, Modules/_ctypes/stgdict.c, Modules/_winapi.c (two)
and Modules/_io/textio.c (the `read(n)` and `readline` loops). They are not
scoped.

Limited-API (abi3) extensions have no remedy for rule L: `PyBorrowScope` is in
`Include/cpython`, outside the limited API.

## Argument Clinic (`Tools/clinic/libclinic/parse_args.py`)

- **One run for tuple receivers.** For a function that receives a
  `PyObject *args` tuple (METH_VARARGS, `tp_new`, `tp_init`), Clinic emits
  after the existing arity and `_PyArg_NoKeywords` checks:
  ```c
  PyObject *const *_args_items = _PyBorrow_TupleItems(args, Py_MIN(nargs, N));
  if (_args_items == NULL) {
      goto exit;
  }
  ```
  `_tuple_items_count` chooses the count: `nargs` after the arity check without
  `*args`, `Py_MIN(nargs, max_pos)` before it, and `nargs` for an array-valued
  `*args` converter. A count of 0 emits a static one-element array and no call.
  Positional reads are `_args_items[i]`, and `_args_items` is the `args` array
  passed to `_PyArg_UnpackKeywords`. FASTCALL output is unchanged: its
  arguments are already the caller's object array.
- **`tp_new`/`tp_init` helpers.** `_new_or_init_delegate_to_helper` emits a thin
  slot entry that takes the run and calls `{c_basename}_helper`.
- **Limited-API form.** `_parse_pos_only_limited_tuple` reads a tuple receiver
  with `PyTuple_Size` and `PyArg_UnpackTuple`, whose outputs the scope
  backs. A limited-API function with positional parameters before `*args` on a
  tuple receiver is rejected: use METH_FASTCALL.
- **Generated code.** Regenerate with `python3 Tools/clinic/clinic.py --make
  --srcdir .`; expected output is in Lib/test/clinic.test.c. `Parser/asdl_c.py` emits `ast_type_init` in
  Python/Python-ast.c, which reads positional fields from
  `_PyBorrow_TupleItems(args, nargs)` inside the scope that `type_call` opens.

## Debug checks

Debug builds add these checks:

- **Depth on Exit.** `_PyBorrowScope_Release` asserts it runs on the current
  thread state and computes the depth of `mark` (`borrow_depth`, using each
  chunk's `base_depth`). If `mark` is not on the stack at or below `top`, it
  fails with `_Py_FatalErrorFormat` naming the mark, the top and the thread
  state, instead of popping past the bottom.
- **Floor.** `_Py_HandlePending` asserts that `eval_floor` is non-NULL when it
  releases. `_PyEval_EvalFrameLoop` asserts the floor is still its own at exit.
- **Empty on free.** `_PyBorrowStack_Fini` asserts that the stack is empty
  unless the thread still has a frame.
- **Size warning.** `borrow_check_size` warns once per push site (up to 32
  sites) when the entries above the innermost eval floor pass 10000
  (`BORROW_SCOPE_WARN_SIZE`), and dumps the stack. It is the analogue of JNI's
  `-Xcheck:jni` and measures rule L.

## Tests

`Lib/test/test_capi/test_borrow_scope.py` with helpers in
`Modules/_testinternalcapi/borrow_scope.c` (`borrow_depth`, `parse_then_churn`,
`parse_pairs`, `borrow_bad_exit`, `borrow_grow_oom`, `borrow_release_requested`,
`borrow_hold_and_wait`):

- `BorrowScopeTests` covers inline items and keywords surviving churn, release
  at call boundaries, loops in C with and without a scope, slot entries
  released (also after a nested activation), nested sequences, reentrant
  converters, generators resumed from C, errors after boxing, wrong arity
  pushing nothing, chunk growth out of memory, callbacks that request no
  release, a PEP 523 hook, borrowed native-call arguments, codec error
  handlers and `pickle.loads`.
- `FinalizationTests`: a finalizer that parses after clear; a daemon thread
  that keeps its entries.
- `DebugChecksTests` (debug builds): the fatal bad Exit and the size warning.

`test_borrow_scope_outside_eval` in Programs/_testembed.c (run by
Lib/test/test_embed.py) parses inside `Py_BEGIN_BORROW_SCOPE` with no eval
loop, checks the depth after Exit, and checks that an object kept in the base
region runs `__del__` before module teardown.

Clinic output: Lib/test/test_clinic.py, Lib/test/clinic.test.c and
Lib/test/test_pyvalue_clinic_keyword.py.


## Known gaps

- **Stack switching is not built.** Code that switches C stacks inside one
  thread state (greenlet, gevent, eventlet) must give each C stack its own
  `_PyBorrowStack`, including `eval_floor` and `in_call`, and swap it with
  `datastack_*`, `current_frame` and the activation-record pointer. The
  runtime has no save and restore function for it. Without one, greenlet A's
  Exit releases greenlet B's live entries, and B's later Exit finds `top` below
  its mark.
- **`converttuple` on a non-tuple sequence.** The path builds a temporary tuple
  with `_PyValue_SequenceTuple`, takes the run, and drops the tuple. Object
  items are borrowed from that tuple, not pushed, so an item that the sequence
  creates on access (for example `array.array`) can be freed before the
  converter reads it. Lists and tuples are not affected.
- **No limited-API remedy.** abi3 extensions cannot scope a parse loop.
- **Rule L census.** A parser-aware scan for parses in input-sized loops has not
  run; the lexical list above is the starting point.
- **Slots called from C loops.** They open no scope, so their pushes live until
  the caller's scope exits (rule 9). Only the debug size warning reports a
  loop that grows past 10000 entries.
- **JIT code.** `_Py_HandlePending` runs only at instruction boundaries. Any
  periodic check that the [JIT](jit.md) emits must keep that property, or the
  release invariant breaks.
