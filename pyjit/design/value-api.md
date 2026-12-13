# Value API

This page specifies the internal value-form API of the runtime: `PyValue` and
`PyValueBorrow` conventions, value slots, dispatchers, value vectorcall, the
compatibility layer preserving the `PyObject *` API, static enforcement, and
remaining gaps. Paths are relative to the runtime tree. Related:
[PyValue representation](pyvalue.md), [native boundary](native-boundary.md),
[extension API](extension-api.md), [register IR](register-ir.md).

## 1. Two forms and one boundary

The core operates on values; the `PyObject *` API keeps its names as a layer of
thunks over the value form. An object becomes a value once on entry to the core
and becomes an object only on exit to object-form code.

```mermaid
flowchart LR
    X["Extensions and object-form callers<br/>(PyObject *)"] -->|"entry: PyValue_FromObjectBorrow / Steal / _PyValue_FromObjectKnown"| T["Thunks with the object API names"]
    T --> V["Value core: _PyValue_Op, Py&lt;Type&gt;_OpValue,<br/>value slots, value vectorcall"]
    V -->|"exit: PyValue_AsObject"| T
    I["Interpreter and JIT"] --> V
    V -->|"slot adapter (value slot 0):<br/>box inline operands, call object slot"| E["Object slots of extension types"]
    V -->|"call adapter: object vector"| N["Object-form natives"]
```

- **Value-native unit.** Built with `PY_CORE_CFLAGS`, or defining `Py_VALUE_CORE`
  (section 8).
- **Thunk.** An object API function with a value form: converts operands via an
  entry primitive, calls the value form, boxes the result, and calls no other
  thunk.
- **Two adapters.** The slot adapter calls an object slot of a type without a
  value slot; the call adapter calls an object-form native with an object
  vector. They are the only places where the core invokes external object-form
  code.
- **No box inside the core.** Boxes happen only at the compatibility boundary
  (thunks called from outside the core and the two adapters). Allocating a
  bigint outside int51 or any other heap object is normal object creation, not a
  box.

### 1.1 Positions

Generic means a value; concrete means a typed pointer.

| Position | Type | Example |
|---|---|---|
| Python operands of generic ops (operands, receivers, keys, items, callables, args) | `PyValueBorrow` | `_PyValue_GetAttr(PyValueBorrow v, PyObject *name)` |
| Result of arbitrary type | `PyValue` (owned) | `_PyValue_GetAttr(...) -> PyValue` |
| Result of known type | typed pointer | `_PyValue_Repr(PyValueBorrow) -> PyObject *` (str) |
| Names, `kwnames`, `PyTypeObject *`, code, frames, modules | typed pointer | unchanged |
| Receiver of a slot `int`/`float` lack (`subscript`, `item`, `ass_*`, `contains`, `iternext`, `send`) | `PyObject *` | dispatcher tests the tag first |

An inline value in a generic position needs no box: the dispatcher reads
`PyValue_TYPE` and raises the upstream `TypeError` directly (`len(5)`, `5()`,
`iter(2.5)`, `5[0]`).

### 1.2 Conversions

Header: `Include/internal/pycore_value.h` (`_PyValue_FromObjectKnown` in
`pycore_value_api.h`).

| Direction | Primitive | Contract |
|---|---|---|
| Entry, borrowed | `PyValue_FromObjectBorrow(o)` | Returns `PyValueBorrow`; canonicalizes exact int51/non-NaN float inline, tags immortals, maps NULL to `PyValue_NULL` |
| Entry, typed | `_PyValue_FromObjectKnown(o)` | For pointers that cannot be exact `int`/`float`; skips type load, asserts in debug builds |
| Entry, owned | `PyValue_FromObjectSteal(o)` | Consumes `o` and returns canonical owner; releases inline-capable box at once |
| Exit, owned | `PyValue_AsObject(v)` | New reference; boxes inline scalars (`_PyValue_BoxInlineValue`), NULL + `MemoryError` on failure |
| Known object | `PyValue_AsKnownObjectBorrow(v)`, `PyValue_AsKnownObjectSteal(v)` | Mask tag; requires pointer or `PyValue_NULL`, else aborts via `_PyValue_FatalNotObject` in every build |
| Exit, borrowed | `_PyBorrow_ValueVector`, `_PyBorrow_TupleItems`, `_PyBorrow_Keep` | Valid until the enclosing native scope exits |

Public entries keep their own NULL checks, pending-error handling and validation
order before calling value providers. Inline ints beyond the small-int cache and
inline floats receive a fresh box on each crossing to `PyObject *`; Python
identity uses value identity ([pyvalue.md](pyvalue.md)).

### 1.3 Conventions

- **Ownership.** Arguments are borrowed (`PyValueBorrow`); the caller holds an
  owner across the whole call including Python callbacks. Results are owned
  (`PyValue`). Functions that consume an argument include `Take` or `Steal` in
  their name. `PyValue_DUP`/`XDUP` acquire an owner; `PyValue_CLOSE`/`XCLOSE`
  release one.
- **Error.** A `PyValue` return signals error with `PyValue_NULL` and a pending
  exception. As an argument, `PyValue_NULL` means "absent" (e.g. `setattr`
  delete).
- **Absence and exhaustion.** `_PyStatusValue {int status; PyValue value;}`
  (returned in two registers) uses `PySendResult`: `PYGEN_NEXT` (1, found),
  `PYGEN_RETURN` (0, absent/exhausted), `PYGEN_ERROR` (-1, error). No value
  function uses an out-parameter for a result.
- **`NotImplemented`.** `PyValue_NotImplemented` wraps immortal
  `_Py_NotImplementedStruct`; dispatchers compare via `PyValue_Is`.
- **Call windows.** `const PyValue *args` borrowed for the call; callees read
  `args[i]` only through `PyValue_Borrow`, `PyValue_DUP` or `_PyValue_Window*`.

### 1.4 Naming

Generic ops use `_PyValue_<Op>` (dropping `PyObject_`/`PyNumber_`/`PySequence_`/
`PyMapping_`/`PyIter_`; on clashes `PyObject_` takes the bare name). Concrete
types replace `Item`/`ItemRef`/`EntryRef` with `Value` or append `Value`
(`PyList_GetValue`, `PySet_AddValue`). Unchecked inline accessors are uppercase
(`PyTuple_GET_VALUE`).

### 1.5 The representation boundary

`Tools/build/check_value_api.py` enforces three rules so the bit layout can
change in one place:

1. **Who may know the encoding.** Accessing `.bits`, constructing words from
   bits/pointers, or naming encoding constants (`Py_INT_BASE`, `Py_TAG_*`, etc.)
   is permitted only in `ENCODING_FILES` — `Include/internal/pycore_pyvalue.h`,
   `pycore_value.h`, `pycore_value_api.h`, `pycore_typecache.h`,
   `pycore_debug_offsets.h`, `Python/pyvalue.c`, the JIT/trace emitters and
   exits (`Python/jit/core/{asm,memory,unwind}.c`, `Python/jit/backends/x86_64/{asm.h,masm.c,trace.c,trace_lower.c}`, `Python/jit/trace/exit.c`,
   `Python/jit/generated/generated_jit_ops.c.h`), `Modules/_remote_debugging/`, and the
   encoding/reference-evaluator test modules — plus `ENCODING_FUNCTIONS`
   (`_PyIR_AdoptTemp`, `_PyDataStack_Slots`, `_PyDataStack_Address`).
2. **Opaque public headers.** `Include/pytypedefs.h` declares `PyValue` and
   `PyValueBorrow` outside the limited API. Outside `Include/internal/`, no
   inline function takes or decodes a word and no macro names a value type.
   Only five frozen fields hold words (`PUBLIC_WORD_FIELDS`:
   `PyListObject.ob_item`, `PyTupleObject.ob_item`, `PyCellObject.ob_ref`,
   `setentry.key`, `_PyValueIndexPair.value`); value slots use opaque
   `_Py_valuefunc` storage.
3. **No encoding in an extension ABI.** Third-party value APIs must use
   exported functions or opaque handles, never raw bit layout.

## 2. Value slots

### 2.1 The table

`PyTypeObject` ends with `_PyValueSlots tp_value`, `tp_value_vectorcall_offset`
and `tp_value_vectorcall` (`Include/cpython/object.h`). `_PyValueSlots` holds 55
`_Py_valuefunc` fields (16 hot, 39 cold); 0 means dispatch falls back to the
object slot through the slot adapter.

`_Py_VALUE_SLOT_TABLE` (`Include/internal/pycore_value_slots.h`) is the single
source of truth driving field order, typed signatures, inheritance, debug
invariant checks, `slotdef` pairs, and `Python/slots.toml` internal spec IDs.
Covered families: number ops (`nb_add`..`nb_matrix_multiply`, `nb_inplace_*`,
unaries, `nb_index`, `nb_bool`), `richcompare`, `hash`, `repr`, `str`,
`getattro`, `setattro`, `descr_get`, `descr_set`, `subscript`, `ass_subscript`,
`item`, `ass_item`, `contains`, `sq_concat`, `sq_inplace_concat`, `iternext`,
`send`, `call`, `new_` (`tp_new`), and `init_` (`tp_init`). `sq_length`,
`mp_length`, `tp_iter`, `sq_repeat`, `sq_inplace_repeat`, `am_await`,
`am_aiter`, and `am_anext` stay object-only.

Access slots with `_PyType_VALUE_SLOT`, initialize with `_Py_VALUE_SLOT_INIT`
(compile-time signature check) or `_PyType_SET_VALUE_SLOT`.

### 2.2 Who defines which side

| Type | Value side | Object side |
|---|---|---|
| Core static type | Defined in the type's file | Per-type thunk via `_Py_VALUE_THUNK_<kind>`; generic shared slots left 0 and populated by `PyType_Ready` from `_PyValueSlot_Pairs` |
| Extension type | 0, unless inherited under 2.3 | Extension's object slot |
| Python class | `slot_*_value` | `slot_*` thunks |

`_PyValueSlot_Pairs` (`Objects/value_pairs.c`, built with `Py_VALUE_PAIR_TABLE`
so it may take addresses of marked functions) pairs shared object slots with
their value forms (`PyObject_GenericGetAttr`/`SetAttr`, `_Py_slot_tp_getattro`,
`PyObject_HashNotImplemented`/`GenericHash`, `_PyObject_NextNotImplemented`,
`_Py_type_call`, `PyVectorcall_Call`, `_Py_slot_tp_new`, `_Py_object_init`,
`_Py_slot_tp_init`) so object pointer identity checks stay true.

### 2.3 Inheritance

`PyType_Ready` asserts one invariant in debug builds
(`_PyType_CheckValueInvariant`):

> A value slot is non-zero only beside the object function paired with it: a
> core per-type thunk, a `slot_*` thunk, or a pair-table entry.

After `type_ready_inherit` finalizes object slots, `type_ready_inherit_value`
fills each zero value slot (where the object slot is non-zero) from
`_PyValueSlot_Pairs`, or else from the first MRO base with the exact same object
slot pointer. An extension subtype of `int` overriding `nb_add` therefore gets
value slot 0 for `nb_add` (dispatched via the adapter) while keeping `int`'s
value slots for everything else. `tp_value.call` and
`tp_value_vectorcall_offset` follow `tp_call`/`tp_vectorcall_offset` (including
`Py_TPFLAGS_HAVE_VECTORCALL`); `tp_value_vectorcall` is not inherited.

### 2.4 Python classes and slot updates

`slotdefs` records both offsets and both wrappers (`d_wrapped` keeps the object
function; `PyWrapperDescrObject.d_wrapped_value` holds the value function, so
`int.__add__(5, 3)` boxes nothing). `update_one_slot` and
`_PyType_WriteSlotPair` always write the object slot and value slot together:
inherited core wrapper descriptors keep their value slot, extension descriptors
clear the value slot to 0, Python dunders install `slot_*_value` + `slot_*`,
and `__hash__ = None` / `__next__ = None` install the not-implemented pairs.
`slot_*_value` calls dunders through value vectorcall so inline scalars pass
without boxing. `type_call_value` uses `new_`/`init_` when set, falling back to
`tp_new`/`tp_init`.

## 3. Dispatchers

Dispatchers in `Include/internal/pycore_value_ops.h` mirror upstream's protocol
functions (which become their thunks): `Py_TYPE` becomes `PyValue_TYPE`, and
each slot dispatch tries the value slot first, falling back to the object slot
via the adapter (`_PyValue_AdapterBox` / `_PyValue_AdapterRelease` /
`PyValue_FromObjectSteal`). Slot equality checks compare object-slot pointers so
distinct extension types never merge. Files implementing dispatch define
`Py_VALUE_ADAPTER` (exempting them from `slot-call`).

| Operation | Function | Preserved semantics |
|---|---|---|
| Binary / ternary number ops | `binary_op1`, `binary_op`, `ternary_op` (`Objects/abstract.c`) | Right slot skipped if equal to left; proper-subtype right goes first; `NotImplemented` continues |
| `+`, `*` | `_PyValue_Add`, `_PyValue_Multiply` | `sq_concat` / `sq_repeat` fallback after `NotImplemented` with upstream index errors |
| Compare | `do_richcompare` (`Objects/object.c`) | Reflected subtype first, left, right, identity for `==`/`!=`, then `TypeError` |
| Truth / `__index__` / Hash | `_PyValue_IsTrue`, `_PyValue_Index`, `_PyValue_Hash` | Singleton identity fast paths; `nb_bool` then `mp_length`/`sq_length`; inline int/address hash |
| Container/call ops on inline values | `_PyValue_Size`, `_PyValue_GetIter`, `_PyValue_GetItem`, `_PyValue_SetItem`, `_PyValue_Contains` | Upstream `TypeError` with no box |

### 3.1 Iteration, send and base-slot calls

`iternext` and `send` return `_PyStatusValue`: `PYGEN_RETURN` signals clean
exhaustion without raising, while a raised `StopIteration` stays `PYGEN_ERROR`
(preserving subclass, args and traceback for `next()`). Adapters turn NULL + no
exception into `PYGEN_RETURN`, and `_PyValue_IterNext`/`FOR_ITER`/`list()`
accept either `PYGEN_RETURN` or `PYGEN_ERROR` with `StopIteration`. `map`,
`filter`, `zip` and `enumerate` propagate inner `PYGEN_RETURN`.

Code that must invoke one specific base slot without redispatching uses
`_PyValue_CallRepr`, `_PyValue_CallRichCompare`, `_PyValue_CallSetAttrBase`, or
`_PyValue_CallPowerBase`.

## 4. Calls

- **Value vectorcall.** `_Py_vectorcallvaluefunc` is `PyValue (*)(PyThreadState
  *, PyObject *callable, const PyValue *args, size_t nargsf, PyObject *kwnames)`.
  Per-instance value vectorcalls live at `tp_value_vectorcall_offset` (Python
  functions use `_PyEval_VectorValue`; `type` uses `tp_value_vectorcall`);
  `tp_value.call` is the type fallback.
- **Dispatch.** `_PyValue_VectorcallTstate` (`pycore_value_call.h`) rejects
  inline callables without boxing, then tries per-instance value vectorcall,
  object vectorcall via `_PyValue_CallAdapter`, `tp_value.call`, or `tp_call`
  via `_PyValue_TpCallAdapter`. Wrappers: `_PyValue_Vectorcall`, `_PyValue_Call`,
  `_PyValue_CallNoArgs`, `_PyValue_CallOneArg`, `_PyValue_VectorcallMethod`.
- **Object vectorcall thunk.** Core callables keep an object vectorcall for
  `PyVectorcall_Function` / Cython (`_PyValue_VectorcallThunk` outside Python
  functions; `_PyFunction_Vectorcall` for Python functions, kept synchronized by
  `PyFunction_SetVectorcall`).
- **Bound calls & `METH_VALUE`.** `im_self`, `m_self` and method-wrapper `self`
  are `PyValue` homes (`PyMethod_GetSelfRef` / `PyCFunction_GetSelfRef` replace
  borrowed getters); `_PyValue_VectorcallPrepend` honors
  `PY_VECTORCALL_ARGUMENTS_OFFSET`. `METH_VALUE` (`0x0400`) passes
  `(PyValueBorrow self, const PyValue *args, Py_ssize_t nargs, PyObject
  *kwnames)` (plus `defining_class` with `METH_METHOD`) and combines with
  `METH_KEYWORDS`, `METH_NOARGS`, `METH_O`, `METH_CLASS`, `METH_STATIC`,
  `METH_COEXIST`.
- **Argument Clinic.** The `value_emission` directive emits `METH_VALUE`
  wrappers whose converters read inline words directly without boxing.
- **Object-form natives.** Non-`METH_VALUE` builtins and extension callables run
  through the call adapter inside a native borrow scope (`_PyBorrow_ValueVector`).

## 5. Compatibility layer and extensions

Object API functions with value forms carry `Py_VALUE_ENTRY` (compatibility
entry) or `Py_VALUE_COMPAT(replacement)` (disallowed in value-native units). In
`Py_STATS` builds, entries are never inlined or merged, and `_PyValue_THUNK_*`
macros capture the caller return address so boxes are attributed to the caller.
Marked families cover `PyNumber_*`, `PySequence_*`, `PyMapping_*`, core
`PyObject_*` ops, container item accessors, and `PyLong_As*`/`PyFloat_AsDouble`.

Extensions keep the object API and pay a box at compatibility exits and adapter
calls; an opaque-handle API is the planned way to avoid those boxes
([extension API](extension-api.md)).

## 6. Scope

`Objects/`, `Python/`, `Parser/`, and nearly all in-tree `Modules/` (except test
modules, Windows-only modules, and `xx*` examples) build with `Py_VALUE_CORE`.
Hot fields holding exact ints/floats (`m_self`, `im_self`) are `PyValue` homes.

## 7. Measurement

`Py_STATS` builds count boxes in `ObjectStats` (`box[site]`, `box_kind[kind]`,
`box_cached`, `entry_unbox`) via `_PyBox_AT`. `Tools/build/check_r27.py`
attributes every box in a stats run and fails on `core`, `core-pending`, and
`unresolved` boxes across regrtest and the 29 kernels (uncounted tests live in
`Tools/build/r27_uncounted.txt`; see [process accounting](process-accounting.md)).

## 8. Enforcement

`Include/pyport.h` enables `Py_VALUE_CORE` for core units (`PY_CORE_CFLAGS`),
turning `Py_VALUE_COMPAT(REPLACEMENT)` into `__attribute__((unavailable(...)))`
(hard `#error` on compilers lacking `unavailable`). External extensions never
define `Py_VALUE_CORE`.

`make check-value-api` runs `Tools/build/check_value_api.py` against
`compile_commands.json` (or invoke directly:
`python3 Tools/build/check_value_api.py --cdb compile_commands.json`), executing
self-tests (including `_PyValue_CompatProbe` compile failure and typed-borrow
misuse tests), `clang-query` matchers across every value-native unit, and
tree-wide text checks:

- `variadic`: forbids passing `PyValue`/`PyValueBorrow` (or pointers to them) to
  variadic calls except literal `%vR`/`%vS`/`%vA`/`%vT`/`%vN` format specs taking
  `PyValueBorrow`.
- `slot-call`: forbids direct calls through object slots in
  `MARKED_SLOT_FAMILIES` — all 9 families (`number`, `compare`, `hash`, `repr`,
  `attribute`, `descriptor`, `subscript`, `iteration`, `call`) are marked
  (units defining `Py_VALUE_ADAPTER` are skipped; reads report as `slot-read`).
- `raw-bits`, `public-value`, `window-read`, `vectorcall-thunk`: enforce
  sections 1.3, 1.5 and 4.
- `borrow-field`, `slot-write`, `pair-table`, `compat-body`, `compat-capture`,
  `test-site`, `boundary-site`, and non-failing `home-copy` / `deferred`.

## 9. Known gaps

Run `python3 Tools/build/check_value_api.py --cdb compile_commands.json` (and
`Tools/build/check_r27.py` on a `Py_STATS` build) to inspect live debt rather
than relying on static counts:

- **Unmarked object families.** Call helpers (`PyObject_Call*`,
  `PyObject_Vectorcall*`), `PyObject_IsInstance`/`IsSubclass`,
  `PyIter_Next`/`Send`, optional/string attribute helpers
  (`PyObject_GetOptionalAttr`, `PyObject_HasAttr*`, `PyObject_*AttrString`),
  `PyMapping_GetOptionalItem`, and bulk container ops (`PyDict_Update`,
  `PyDict_Keys`, etc.) are not yet marked `Py_VALUE_COMPAT`.
- **Construction.** Only `int` and `float` define `new_` (and `object`/Python
  classes `init_`); other builtin constructors still go through `tp_new`, and
  `type_call_value` builds an args tuple (and kwargs dict) before calling.
- **Object-only slots & hand-written tables.** Slots omitted from
  `_Py_VALUE_SLOT_TABLE` (`sq_repeat`, `mp_length`, `sq_length`, `tp_iter`,
  `am_await`/`aiter`/`anext`) remain object-form; `send` and `new_` have no
  descriptor wrapper. Hand-written method tables outside Clinic-converted files
  still contain `METH_O`/`METH_NOARGS`/`METH_VARARGS`/`METH_FASTCALL` entries.
- **Stored slot pointers & extensions.** `check_value_api.py` flags direct reads
  as `slot-read`, while indirect calls through stored slot pointers need manual
  audit. No public opaque-handle extension API exists yet
  ([extension API](extension-api.md), [STATUS](../STATUS.md)).
