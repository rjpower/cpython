# Native boundary: borrowed results from PyValue storage

Source references are to the golden runtime tree (`tj95`). Status:
[STATUS](../STATUS.md).

## Decision

Legacy C APIs hand out a borrowed `PyObject *` read from argument storage.
Tuples and dicts store canonical `PyValue`s ([pyvalue.md](pyvalue.md)), so an
inline int or float has no object to lend. Container getters
(`PyTuple_GET_ITEM`, `PyDict_GetItem`, ...) return owned references
([extension API](extension-api.md)). This page covers the borrowed boundary that
remains: `PyArg_*` parsers on a tuple or kwargs dict.

Each thread state holds a **borrow stack** of owned references. The runtime
opens a **borrow scope** (a mark on that stack) around every call into a native
function body and every eval-loop activation. A parser that must hand out a
borrowed `PyObject *` for a stored `PyValue` pushes an owned reference (a fresh
box for an inline scalar, else a new reference) and returns that pointer as
borrowed; the scope releases it when the native body returns. Parser signatures
stay unchanged. Explicit scopes are needed only for input-sized parse loops,
embedders, and the few runtime helpers converting a tuple into an object vector.

Why a stack instead of an owner argument on each parser:

- The desired lifetime is the native call frame, which the runtime already
  brackets; an explicit owner argument would touch every exit path of every
  extension parser call.
- A parse pushes at most the tuple length plus matched keyword values (bounded
  per parse, unlike container getters in loops, which stay owning).
- A missing scope only delays release to an outer scope and remains memory-safe,
  whereas a misplaced eval floor or non-LIFO Exit is unsafe (see "The release
  invariant").

Value-form natives take `PyValue` arguments and push nothing
([value-api.md](value-api.md)). For object-form natives (non-`METH_VALUE`
builtins, extension `tp_call` or object vectorcalls), `_PyValue_CallAdapter`
(`Objects/call.c`) builds the object vector (stack-allocated up to 16 words,
else heap), boxes inline args inside a native-call scope, and drops them after
the call.

## API and lifetime contract

### Internal: `Include/internal/pycore_borrow.h`, `Python/borrow.c`

`_PyBorrowChunk`, `_PyBorrowStack`, and `_PyBorrowBase` live in
`Include/internal/pycore_tstate.h` and are embedded in `_PyThreadStateImpl.borrow`.
The embedded base chunk holds 1024 slots (`_PY_BORROW_BASE_SLOTS`), so a
thread's first scope allocates nothing.

| Name | Meaning |
|---|---|
| `_PyBorrowMark` | Stack top (`PyObject **`). |
| `_PyBorrowScope_Enter(tstate)` / `_Exit(tstate, mark)` | Inline mark capture and conditional call to `_PyBorrowScope_Release` when `top != mark`. |
| `_PyBorrowScope_Release(tstate, mark)` | Pops and `Py_DECREF`s entries above `mark` newest-first; infallible, preserves the active exception, and reentrant if a deallocator pushes/pops. |
| `_PyBorrowCall_Enter(tstate, &was_in_call)` / `_Exit(...)` | Scope for adapter-dispatched native callees; sets `in_call` so pushes skip `_PY_BORROW_RELEASE_BIT` requests (a nested eval loop clears `in_call`). |
| `_PyBorrow_Keep(owned)` | Steals `owned`, pushes it, returns it borrowed until scope exit; on OOM releases `owned`, sets `MemoryError`, returns NULL. |
| `_PyBorrow_TupleItems(tuple, n)` | Returns a contiguous read-only run of the first `n` items (`0 <= n <= size`): objects are borrowed from `tuple` (caller keeps `tuple` alive), only inline scalars are boxed until scope exit. `n == 0` returns a static empty array without pushing. Arity is checked first so rejected calls push nothing. Never pass `PY_VECTORCALL_ARGUMENTS_OFFSET`. |
| `_PyBorrow_ValueVector(values, n)` | Vector form: offset slot, `n` borrowed object pointers, tagged skip entry, then owned inline boxes above it. Caller keeps `values` alive and holds its own scope. |
| `_PyBorrow_RequestRelease(tstate)` | Sets `_PY_BORROW_RELEASE_BIT` when `eval_floor != NULL && !in_call`; called by `_PyBorrow_Keep` and `_PyBorrow_TupleItems`. |
| `_PyBorrowStack_Init`, `_ReleaseAll`, `_Fini`, `_Visit`, `_PyBorrow_Depth` | Thread-state lifecycle, GC verifier traversal (`Python/gc_verify.c`, skipping vectors), and depth query. |

`_PyBorrow_TupleItemsFor` (`pycore_value_api.h`) tags the box site in `Py_STATS`
builds and aliases `_PyBorrow_TupleItems` elsewhere.

Implementation rules (`Python/borrow.c`):

- **Chunks.** Growth (`borrow_grow`) reuses a single cached 1024-slot `spare`
  chunk or allocates `max(n, 1024)` slots via `PyMem_RawMalloc` (freeable from
  any thread). A run never straddles chunks; oversized chunks are freed rather
  than cached in `spare`.
- **Release** re-reads stack fields every iteration (reentrant deallocators may
  push or pop) and skips tagged vector entries without decref.
- **Eval-breaker bit.** `_PY_BORROW_RELEASE_BIT` is `1U << 7`
  (`Include/internal/pycore_ceval.h`). `_Py_HandlePending` (`Python/ceval_gil.c`)
  checks it after pending calls, the finalizer queue, and GC (since they can
  push), clears it, and exits to `eval_floor`.
- **Reentry.** `_PyEval_EvalFrameLoop` (`Python/ceval.c`) saves `eval_floor` and
  `in_call`, sets `eval_floor = top` and `in_call = 0`, runs, releases to
  `eval_floor`, and restores both. On exit it renews `_PY_BORROW_RELEASE_BIT`
  only if the bit was set on entry and `top` remains above the outer floor, so
  live argument vectors from outer native calls do not trigger spurious
  `_Py_HandlePending` runs.

### The release invariant

> When `_Py_HandlePending` releases, no live C frame between `eval_floor` and
> the current instruction holds a mark or a borrow.

Every `_Py_HandlePending` call runs at an instruction boundary after native
callees have returned. `eval_floor` is therefore set inside
`_PyEval_EvalFrameLoop`, not in the inline `_PyEval_EvalFrame` wrapper: a PEP
523 hook (e.g. perf trampoline or third-party evaluator) runs C code between the
wrapper and the loop, so `_PyEval_EvalFrame` opens a normal borrow scope around
the hook instead. Violating this invariant leaves `top` below a live mark so a
later Exit pops outer entries; debug builds catch it fatally.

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

All `PyArg_Parse*`, `PyArg_UnpackTuple`, and `_PyArg_*` variants keep their
upstream signatures.

### Lifetime contract

1. A borrow scope spans Enter to Exit on one thread; scopes nest strictly LIFO.
2. The runtime opens scopes around every native call through the call protocol
   and every eval-loop activation, and releases slot pushes at instruction
   boundaries.
3. Object outputs (`O`, `O!`, `S`, `U`, `Y`, `O&` inputs, nested `(...)`,
   `PyArg_UnpackTuple`) stay valid until the innermost scope open during the
   parse exits.
4. Pointer outputs (`s`, `z`, `y`, `s#`, `z#`, `y#`) stay valid at least as long
   as their backing object (rule 3).
5. Anything kept past its scope (stored in a field/global, returned, or used
   after `Py_END_BORROW_SCOPE`) needs a strong reference; the source tuple does
   not keep an inline-boxed `O` output alive.
6. Owned outputs (`es`, `et`, `es#`, `et#`, `*` buffers, `O&` results) keep
   upstream ownership and are never owned by the borrow stack.
7. Release is LIFO, infallible, exception-preserving, and reentrant.
8. Code outside any scope uses the thread's base region (startup, embedders
   between `PyGILState_Ensure`/`Release`); long-running loops there must open an
   explicit scope, and no explicit scope may span `Py_FinalizeEx`.
9. **Transitive growth bound.** Each parse adds at most `min(nargs, max)` plus
   nested `(...)` length, matched kwargs, and up to `len(kwargs)` keys on the
   extraneous-keyword error path, summed over all parses (including unscoped
   slots/converters) while a scope is innermost. Input-sized parse loops need
   rule L.

### Thread-state lifecycle

`init_threadstate` initializes the stack. `PyThreadState_Clear` calls
`_PyBorrowStack_ReleaseAll` before and after its finalizer drain, and
`interpreter_clear` calls it once more after finalizers (since finalizers can
parse). `_Py_Finalize` and `Py_EndInterpreter` release the base region after
`atexit` and before `finalize_modules`. `free_threadstate` frees chunks via
`_PyBorrowStack_Fini` (asserting emptiness in debug builds). Daemon threads
stopped mid-evaluation with live frames retain their entries, as they retain
their frames.

## Entry points that establish scopes

Each trampoline wraps only the native body call:

```c
_PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
PyObject *result = meth(PyCFunction_GET_SELF(func), args, nargs);
_PyBorrowScope_Exit(tstate, mark);
```

| File | Functions |
|---|---|
| `Python/ceval.c`, `pycore_ceval.h`, `ceval_gil.c` | `_PyEval_EvalFrameLoop` (floor), `_PyEval_CallMethodDescriptorO`/`NoArgs`, `_PyEval_EvalFrame` (PEP 523 hook scope), `_Py_HandlePending` (release to floor) |
| `Include/internal/pycore_call.h` | `_PyObject_VectorcallTstate` (builtin `tp_vectorcall` and third-party callables) |
| `Objects/methodobject.c` | `cfunction_vectorcall_*`, `cfunction_call`, `_PyCFunction_CallScoped` |
| `Objects/descrobject.c` | `method_vectorcall_*`, `method_value_call_varargs`, `wrapperdescr_value_raw_call` |
| `Objects/call.c` | `_PyObject_MakeTpCall`, `_PyObject_CallFunctionVa`, `callmethod`, `adapter_call`, `value_tp_call` |
| `Objects/typeobject.c` | `_Py_type_call` (`tp_new` + `tp_init`), `type_call_value`, `_PyType_CallWithOriginalDict`, `tp_new_wrapper` |
| `Python/ceval_call.c` | `eval_frame_push_and_init_ex_code` (`*args`/`**kwargs` unpacking) |
| `Objects/unicodeobject.c`, `Modules/_pickle.c` | Codec error-handler loops; `save_reduce` and `load_newobj` per-step scopes |
| `Python/pylifecycle.c`, `Python/pystate.c` | `init_interp_main`, `_Py_Finalize`, `Py_EndInterpreter`, thread-state lifecycle |

Module init (`_imp.*`), `atexit`, pending calls, C trace/profile callbacks, and
finalizers/weakrefs are covered automatically by their enclosing call/eval
scopes. Type slots (`tp_iternext`, `tp_richcompare`, `nb_*`, `tp_getattro`,
etc.) open no scope of their own: bytecode calls release them via
`_PY_BORROW_RELEASE_BIT`, while C loops (`map_next`, `list.sort`) retain them
until the caller's scope exits (rule 9). Native code cannot yield, so scopes
never span generator suspension. Reentrant Python calls push a nested
`eval_floor` above the outer native entries.

## Parser rules (`Python/getargs.c`)

- **Arity first.** Every tuple parser checks arity before calling
  `_PyBorrow_TupleItemsFor(tuple, n, ...)`, so rejected calls push nothing;
  compat-mode parsers over stack arrays push nothing.
- **Kwargs values.** Dict values are boxed if inline and pushed via
  `_PyBorrow_Keep` (`vgetargskeywords*`, `unpack_keywords`); caller
  `kwnames`/`kwstack` values stay borrowed from the stack. Extraneous-keyword
  errors keep up to `len(kwargs)` keys; interned keyword names are read as
  borrowed strings.
- **Failure.** `_PyBorrow_TupleItems` / `_PyBorrow_Keep` fail only on OOM
  (`MemoryError`), returning via `cleanreturn`/`seterror`.

`PySequence_Fast_ITEMS` and `PySequence_Fast_GET_ITEM` remain declared in
`Include/cpython/abstract.h` with zero in-tree callers; they are invalid on
`PyValue`-backed tuples.

## Caller migration rule

- **Default:** no source change; rebuild.
- **Rule L (loops):** wrap input-sized parse loops (and long embedder loops
  outside callbacks) in `Py_BEGIN_BORROW_SCOPE` ... `Py_END_BORROW_SCOPE`,
  taking strong references to anything kept past the body and avoiding
  `break`/`continue`/`return` out of the block.
- **Rule E (escapes):** take `Py_NewRef` before storing any parsed output in a
  field/global/cache or returning it; escapes surface under ASan with inline
  scalar inputs.
- **Error paths:** do not save/restore exceptions around `Py_DECREF`;
  deallocators preserve the pending exception.

Codec error handlers (`Objects/unicodeobject.c`) and `_pickle.c` (`save_reduce`,
`load_newobj`) are scoped; a lexical audit notes additional unscoped parse loops
in `socketmodule.c`, `_ctypes`, `_winapi.c`, and `_io/textio.c`. Limited-API
(`abi3`) extensions lack `PyBorrowScope` (`Include/cpython/`).

## Argument Clinic (`Tools/clinic/libclinic/parse_args.py`)

For tuple-receiving functions (`METH_VARARGS`, `tp_new`, `tp_init`), Clinic
emits `_PyBorrow_TupleItems` after arity and `_PyArg_NoKeywords` checks:

```c
PyObject *const *_args_items = _PyBorrow_TupleItems(args, Py_MIN(nargs, N));
if (_args_items == NULL) {
    goto exit;
}
```

It omits the call when `count == 0`, reads positionals from `_args_items[i]`,
and passes `_args_items` to `_PyArg_UnpackKeywords`; FASTCALL output is
unchanged. Limited-API tuple functions use `PyTuple_Size` + `PyArg_UnpackTuple`
(and reject positional args before `*args`). `Parser/asdl_c.py` uses
`_PyBorrow_TupleItems` for `ast_type_init` (`Python/Python-ast.c`). Regenerate
with `python3 Tools/clinic/clinic.py --make --srcdir .`.

## Debug checks and tests

Debug builds check: (1) `_PyBorrowScope_Release` verifies `tstate` and computes
`borrow_depth(mark)`, failing fatally via `_Py_FatalErrorFormat` if `mark` is
missing or out of LIFO order; (2) `_Py_HandlePending` and
`_PyEval_EvalFrameLoop` assert `eval_floor` integrity; (3) `_PyBorrowStack_Fini`
asserts emptiness unless the thread retains a frame; (4) `borrow_check_size`
warns once per push site (up to 32 sites) when entries above `eval_floor` exceed
`BORROW_SCOPE_WARN_SIZE` (10,000), flagging rule-L violations.

Test coverage: `Lib/test/test_capi/test_borrow_scope.py` (backed by
`Modules/_testinternalcapi/borrow_scope.c`: `BorrowScopeTests`,
`FinalizationTests`, `DebugChecksTests`), `test_borrow_scope_outside_eval` in
`Programs/_testembed.c` (`test_embed.py`), and Clinic tests (`test_clinic.py`,
`clinic.test.c`, `test_pyvalue_clinic_keyword.py`).

## Known gaps

- **Stack switching.** Coroutine libraries switching C stacks on one thread
  (greenlet/gevent/eventlet) need per-stack `_PyBorrowStack` (`eval_floor` and
  `in_call`) swapped alongside `datastack_*`, `current_frame`, and
  `eval_activation`; no save/restore API exists yet.
- **`converttuple` on non-tuple sequences.** Builds a temporary tuple, borrows
  object items from it, and drops it; sequences synthesizing items on access
  (e.g. `array.array`) can free an item before the converter reads it.
- **No abi3 remedy** for rule L, and a parser-aware rule-L census has not run.
- **Unscoped slots in C loops** retain pushes until the caller's scope exits
  (monitored only by the 10,000-entry debug warning).
- **JIT periodic checks** ([jit.md](jit.md)) must run `_Py_HandlePending` only
  at instruction boundaries to preserve the release invariant.
