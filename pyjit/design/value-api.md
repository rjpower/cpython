# Value API

This page specifies the internal value-form API of the runtime: the `PyValue` and `PyValueBorrow`
types and their conventions, the value slots of a type, the dispatchers, the value call convention,
the compatibility layer that keeps the `PyObject *` API, the checks that enforce the split, and what
is not yet value-native. Paths are relative to the runtime tree. The word's encoding is in
[PyValue representation](pyvalue.md); borrow scopes are in [native boundary](native-boundary.md);
the extension direction is in [extension API](extension-api.md); the consumer of these forms is the
[register IR](register-ir.md).

## 1. Two forms and one boundary

The core works on values. The `PyObject *` API keeps its names and is a layer of thunks over the
value form. An object becomes a value once, where it enters the core. A value becomes an object only
where it leaves for code that needs one.

```mermaid
flowchart LR
    X["Extensions and object-form callers<br/>(PyObject *)"] -->|"entry: PyValue_FromObjectBorrow / Steal / _PyValue_FromObjectKnown"| T["Thunks with the object API names"]
    T --> V["Value core: _PyValue_Op, Py&lt;Type&gt;_OpValue,<br/>value slots, value vectorcall"]
    V -->|"exit: PyValue_AsObject"| T
    I["Interpreter and JIT"] --> V
    V -->|"slot adapter (value slot 0):<br/>box inline operands, call object slot"| E["Object slots of extension types"]
    V -->|"call adapter: object vector"| N["Object-form natives"]
```

- **Value-native unit.** A unit built with `PY_CORE_CFLAGS`, or one that defines `Py_VALUE_CORE`
  (section 8).
- **Thunk.** An object API function that has a value form. It converts its operands with an entry
  primitive, calls the value form and boxes the result. It calls no other thunk.
- **Two adapters.** The slot adapter calls an object slot of a type that has no value slot. The call
  adapter calls an object-form native with an object vector. They are the only places where the core
  calls object-form code it does not own.
- **No box inside the core.** A box is made only at the compatibility boundary: a thunk called from
  outside the core, and the two adapters. Core code, every in-tree module included, passes values to
  value forms. A heap int beyond the inline range, or any other object, is allocated when it is
  created; that is not a box.

### 1.1 Positions

Generic means a value; concrete means a typed pointer.

| Position | Type | Example |
|---|---|---|
| Every Python operand of a generic operation: operands, receivers, keys, items, callables, call arguments | `PyValueBorrow` | `_PyValue_GetAttr(PyValueBorrow v, PyObject *name)` |
| A result that can be any object | `PyValue` (owned) | `_PyValue_GetAttr(...) -> PyValue` |
| A result of a known type | typed pointer | `_PyValue_Repr(PyValueBorrow) -> PyObject *` (a str) |
| Names, `kwnames`, `PyTypeObject *`, code, frames, modules | typed pointer | unchanged |
| Receiver of a slot that `int` and `float` lack (`subscript`, `item`, `ass_*`, `contains`, `iternext`, `send`) | `PyObject *` | the operation tests the tag first |

An inline value in a generic position needs no box. The operation reads its type with
`PyValue_TYPE` and raises the upstream `TypeError` itself (`len(5)`, `5()`, `iter(2.5)`, `5[0]`).

### 1.2 Conversions

Header: `Include/internal/pycore_value.h` (`_PyValue_FromObjectKnown`: `pycore_value_api.h`).

| Direction | Primitive | Contract |
|---|---|---|
| Entry, borrowed | `PyValue_FromObjectBorrow(o)` | Returns a `PyValueBorrow`. An exact int in the inline range or an exact float becomes inline; any other object becomes its pointer, tagged no-count if immortal. NULL gives `PyValue_NULL` |
| Entry, typed | `_PyValue_FromObjectKnown(o)` | For a pointer that cannot be an exact int or float. No type load; debug builds assert the precondition |
| Entry, owned | `PyValue_FromObjectSteal(o)` | Consumes `o` and returns the canonical owner; a box that becomes inline is released at once |
| Exit, owned | `PyValue_AsObject(v)` | New reference. Boxes an inline value (`_PyValue_BoxInlineValue`); NULL with `MemoryError` if the box fails |
| Known object | `PyValue_AsKnownObjectBorrow(v)`, `PyValue_AsKnownObjectSteal(v)` | Mask the tag. The value must hold an object or be `PyValue_NULL`; every build checks and calls the cold `_PyValue_FatalNotObject` otherwise |
| Exit, borrowed | `_PyBorrow_ValueVector`, `_PyBorrow_TupleItems`, `_PyBorrow_Keep` | Valid until the native scope exits |

A public entry keeps its own NULL check, pending-error handling and validation order before it calls
a provider that needs a language value; `PyValue_FromObjectBorrow(NULL)` only yields `PyValue_NULL`.

**Identity across the boundary.** An inline int or float that crosses to the object form gets a
fresh box each time, except an int in the small-int cache, which boxes to the cached immortal. So
`PyObject_SetAttr(o, n, x)` then `PyObject_GetAttr(o, n)` returns `x'` with `x' != x` for an exact
float or an int beyond the cache, where upstream returned the stored object. Python code uses value
identity ([PyValue representation](pyvalue.md)); Python promises no identity for ints or floats.

### 1.3 Conventions

- **Ownership.** Arguments are borrowed: a value function takes a `PyValueBorrow`, and the caller
  holds an owner for the whole call, Python code that the callee runs included. Results are owned. A
  caller that read an operand from a container takes its own owner first. A function that consumes
  an argument says so with `Take` or `Steal` in its name. `PyValue_DUP` and `PyValue_XDUP` make an
  owner of a borrow; `PyValue_CLOSE` and `PyValue_XCLOSE` release one. HPy uses the same rules.
- **Error.** A `PyValue` result signals an error with `PyValue_NULL` (bits 0) and an exception set.
  As an argument, `PyValue_NULL` means "not given" where the object form uses NULL (`setattr` deletes).
- **Absence and exhaustion.** `_PyStatusValue {int status; PyValue value;}`, returned in two
  registers, with the statuses of `PySendResult`: `PYGEN_NEXT` (1) found, `value` owned;
  `PYGEN_RETURN` (0) absent or exhausted, `value` the return value or `PyValue_NULL`; `PYGEN_ERROR`
  (-1) error. A NULL result never means "absent", and no value function takes an out-parameter for
  a result.
- **`NotImplemented`.** `PyValue_NotImplemented` wraps the immortal `_Py_NotImplementedStruct`.
  Slots return it; dispatchers compare it with `PyValue_Is`.
- **Call windows.** A window is a `const PyValue *` that the caller keeps valid. A callee reads
  `args[i]` only through `PyValue_Borrow`, `PyValue_DUP` or a `_PyValue_Window*` primitive. Arity and
  keyword checks live in the call trampolines.

### 1.4 Naming

- Generic operations are `_PyValue_<Op>`, with `<Op>` the object name after `PyObject_`,
  `PyNumber_`, `PySequence_`, `PyMapping_` or `PyIter_` (`_PyValue_Add`, `_PyValue_RichCompare`). On a
  clash the `PyObject_` form takes the bare name (`_PyValue_GetItem`) and the other its family
  (`_PyValue_SequenceGetItem`).
- Concrete types replace `Item`, `ItemRef` or `EntryRef` with `Value`, else append `Value`
  (`PyList_GetItemRef` becomes `PyList_GetValue`, `PySet_Add` becomes `PySet_AddValue`). `Take`
  consumes one argument; `StealOnSuccess` consumes an array. A function that returns a borrowed view
  returns a `PyValueBorrow`; unchecked inline accessors are upper case (`PyTuple_GET_VALUE`).

### 1.5 The representation boundary

Few files know the word's encoding, so the encoding can change by editing them.
`Tools/build/check_value_api.py` enforces three rules.

1. **Who may know it.** Reading or writing `.bits`, building a word from bits or a pointer, and
   naming the encoding constants (`Py_INT_BASE`, `Py_TAG_*`) are allowed only in the value headers
   (`pycore_pyvalue.h`, `pycore_value.h`, `pycore_value_api.h`), `Python/pyvalue.c`, the JIT
   emitters, the out-of-process readers and the encoding's own tests (`ENCODING_FILES`).
2. **Public headers carry the word opaquely.** `Include/pytypedefs.h` declares `PyValue` and
   `PyValueBorrow` outside the limited API. In `Include/` outside `internal/`, no inline function
   takes or decodes a word, and no macro body names a value type. Five public fields hold a word:
   `PyListObject.ob_item`, `PyTupleObject.ob_item`, `PyCellObject.ob_ref`, `setentry.key` and
   `_PyValueIndexPair.value` (`PUBLIC_WORD_FIELDS`). Value slots are opaque `_Py_valuefunc` storage.
3. **No encoding in an extension ABI.** A value API for third-party extensions would use exported
   functions or handles, never the bit layout.

## 2. Value slots

### 2.1 The table

`PyTypeObject` ends with `_PyValueSlots tp_value`, `Py_ssize_t tp_value_vectorcall_offset` and
`_Py_valuefunc tp_value_vectorcall` (`Include/cpython/object.h`). `_PyValueSlots` has 55 fields of
opaque `_Py_valuefunc` storage, 16 hot then 39 cold. A field is 0 when the type has no value form of
that slot; the dispatchers then call the object slot through the slot adapter.

`_Py_VALUE_SLOT_TABLE` in `Include/internal/pycore_value_slots.h` is the one source. Each row is
`X(field, object slot, kind, wrapper)`. It drives the field order, the typed signatures, the
inheritance pass, the invariant check, the slotdef pairs, and the internal spec slot ids in
`Python/slots.toml` (`_Py_value_<field>`, which let a `PyType_Spec` type set a value slot). The
fields are the number slots (`nb_add` through `nb_matrix_multiply`, the `nb_inplace_*` forms,
`nb_power`, the unary slots, `nb_index`, `nb_bool`), `richcompare`, `hash`, `repr`, `str`, `getattro`,
`setattro`, `descr_get`, `descr_set`, `subscript`, `ass_subscript`, `item`, `ass_item`, `contains`,
`sq_concat`, `sq_inplace_concat`, `iternext`, `send`, `call`, `new_` (beside `tp_new`) and `init_`
(beside `tp_init`). `sq_length`, `mp_length`, `tp_iter`, `sq_repeat`, `sq_inplace_repeat`,
`am_await`, `am_aiter` and `am_anext` have no row.

Typed signatures (`_Py_unaryvaluefunc` and the rest) take `PyValueBorrow` operands; a receiver is a
value only when `int` or `float` has the slot. `repr` and `str` return a str `PyObject *`; `iternext`
and `send` return `_PyStatusValue`; `new_` and `init_` take a `const PyValue *` window, a count and
`kwnames`.

Read a slot with `_PyType_VALUE_SLOT(type, field)`. Store one with `_Py_VALUE_SLOT_INIT(field, fn)`,
a constant expression that checks the signature (`.tp_value = {.nb_add = _Py_VALUE_SLOT_INIT(nb_add,
fn)}`), or with `_PyType_SET_VALUE_SLOT`. A positional static initialiser leaves every slot 0.

### 2.2 Who defines which side

| Type | Value side | Object side |
|---|---|---|
| Core static type | Defined in the type's file | A per-type thunk made by `_Py_VALUE_THUNK_<kind>(name, valuefn)`, one macro per kind of slot in `pycore_value_slots.h`. Generic functions are left 0 and filled by `PyType_Ready` from the pair table |
| Extension type | 0, except fields inherited under 2.3 | As the extension wrote it |
| Python class | `slot_*_value` functions | `slot_*` thunks made by the same macros |

The pair table `_PyValueSlot_Pairs` (`Objects/value_pairs.c`) lists object functions that many types
share, with their value sides. The object pointer keeps its identity, so
`tp_getattro == PyObject_GenericGetAttr` stays true. The unit holds only the table, and
`Py_VALUE_COMPAT` is off there so that it may take the address of a marked function. The pairs:

| Row | Object side | Value side |
|---|---|---|
| `getattro` | `PyObject_GenericGetAttr`, `_Py_slot_tp_getattro` | `_PyObject_GenericGetAttrValue`, `_Py_slot_tp_getattro_value` |
| `setattro` | `PyObject_GenericSetAttr` | `_PyObject_GenericSetAttrValue` |
| `hash` | `PyObject_HashNotImplemented`, `PyObject_GenericHash` | `_PyValue_HashNotImplemented`, `_PyValue_GenericHash` |
| `iternext` | `_PyObject_NextNotImplemented` | `_PyValue_NextNotImplemented` |
| `call` | `_Py_type_call`, `PyVectorcall_Call` | `_Py_type_call_value`, `_PyValue_InstanceVectorcall` |
| `new_`, `init_` | `_Py_slot_tp_new`, `_Py_object_init`, `_Py_slot_tp_init` | `_Py_slot_tp_new_value`, `_Py_object_init_value`, `_Py_slot_tp_init_value` |

### 2.3 Inheritance

One invariant holds for every type; `PyType_Ready` asserts it in debug builds
(`_PyType_CheckValueInvariant`):

> A value slot is non-zero only beside the object function paired with it: a core type's per-type
> thunk, a `slot_*` thunk, or a pair-table entry.

`inherit_slots` keeps its rules for the object side. The value pass
(`type_ready_inherit_value`) runs once per type, after `type_ready_inherit`, when the object slots
are final. For each row whose value field is 0 and whose object slot is set, it takes the pair
table's value side for that object function; if the table has none, it takes the value field of the
first MRO base whose object slot is the same function (which may be 0). Equal object functions have
the same paired value function, so base order does not matter. A value field that the type set
stays.

So an extension subtype of `int` that sets `nb_add` gets value slot 0 for it: the adapter runs its
`nb_add`, and the slots it did not set keep `int`'s value slots. `tp_value.call` and `tp_value_vectorcall_offset` follow `tp_call` and
`tp_vectorcall_offset`, including the `Py_TPFLAGS_HAVE_VECTORCALL` rule. `tp_value_vectorcall` is not
inherited, as `tp_vectorcall` is not.

### 2.4 Python classes and slot updates

- `slotdefs` entries name both offsets (object slot, value field) and both wrappers
  (`slotdef_values`). `d_wrapped` keeps its meaning, the object function (it is a public field).
  `PyWrapperDescrObject.d_wrapped_value` holds the value function, and the wrapper calls it when set,
  so `int.__add__(5, 3)` boxes nothing.
- `update_one_slot` writes the pair. Where the class's dunder is the base's wrapper descriptor for
  the slot, it installs `d_wrapped` and `d_wrapped_value`, so `class MyInt(int): pass` keeps `int`'s
  value slot. A descriptor from an extension type installs its object function and leaves the value
  slot 0. A generic dunder installs `slot_*_value` and its thunk `slot_*`. `__hash__ = None` and
  `__next__ = None` install the not-implemented pairs. A Python `__call__` clears
  `Py_TPFLAGS_HAVE_VECTORCALL`. `update_slot` and `fixup_slot_dispatchers` go through it. After
  `PyType_Ready`, `_PyType_WriteSlotPair` stores an object slot and its value field together.
- `slot_*_value` functions call the dunder with the value vectorcall, so a Python `__add__` that
  receives an inline int gets it in a frame slot with no box.
- `type_call_value` (`Objects/typeobject.c`) uses the type's `new_` when set, else calls `tp_new` and
  converts the result. It initializes only a result whose type is the requested type or a subtype,
  with that type's `init_` when set and `tp_init` otherwise.

## 3. Dispatchers

Each dispatcher in `Include/internal/pycore_value_ops.h` ports the upstream protocol function, which
is now its thunk. `Py_TYPE(x)` becomes `PyValue_TYPE(x)`, and each slot read becomes "the value slot
if non-zero, else the object slot through the adapter". The adapter boxes inline operands into owned
C locals (`_PyValue_AdapterBox`), calls the object slot, releases the boxes
(`_PyValue_AdapterRelease`) and converts the result with `PyValue_FromObjectSteal`. Where upstream
compares slot pointers, the port compares object slots, so two extension types never merge.

| Operation | Function | Behaviour kept |
|---|---|---|
| Binary and ternary number ops | `binary_op1`, `binary_op`, `ternary_op` (`Objects/abstract.c`) | Right slot dropped when it equals the left; a right operand of a proper subtype goes first; `NotImplemented` moves on |
| `+`, `*` | `_PyValue_Add`, `_PyValue_Multiply` | After `NotImplemented`, the left `sq_concat`; for `*`, `sq_repeat` of either operand, with upstream's index check and message |
| Compare | `do_richcompare` (`Objects/object.c`) | Reflected slot of a subtype first, then the left, then the right unless tried, then identity for `==` and `!=`, then `TypeError` |
| Truth | `_PyValue_IsTrue`, `_PyValue_IsTrueSlow` (`Objects/object.c`) | `True`, `False`, `None` by identity; `nb_bool`; else `mp_length`, then `sq_length`; else true |
| `__index__` | `_PyValue_Index` | Any int, subclasses included, returns itself; otherwise the slot result must be an int |
| Hash | `_PyValue_Hash` (`Objects/value_ops.c`) | The address hash and the int hash run inline; other types use the `hash` slot |
| `len`, `iter`, `getitem`, `setitem`, `contains`, call on an inline value | `_PyValue_Size`, `_PyValue_GetIter`, `_PyValue_GetItem`, `_PyValue_SetItem`, `_PyValue_Contains` | `TypeError` with the upstream message; no box |

Files that read slot fields to implement dispatch define `Py_VALUE_ADAPTER`, which exempts them from
the `slot-call` rule.
### 3.1 Iteration and send

`iternext` and `send` follow the `am_send` contract. `PYGEN_RETURN` means the iterator ended without
raising. A `StopIteration` that a slot raises is `PYGEN_ERROR`, left as raised.

- **Adapter for an extension `tp_iternext` or a Python `__next__`.** An item is NEXT. NULL with no
  exception is RETURN with `PyValue_NULL`. NULL with any exception, `StopIteration` included, is
  ERROR with the exception untouched.
- **`_PyValue_IterNext`, `FOR_ITER`, `list()`, unpacking.** RETURN is the end and drops the value.
  ERROR with `StopIteration` pending is also the end and clears it. `_PyValue_IterStep` returns the
  raw result.
- **`next()`.** ERROR passes through, so a subclass, its arguments and its traceback reach the
  caller. RETURN raises a fresh `StopIteration(v)` or returns the default. `_PyValue_Send` and
  `PyIter_Send` turn ERROR with `StopIteration` into RETURN with its value.
- **Object thunk of a core `tp_iternext`** (`_PyValue_IterNextThunkExit`). RETURN raises
  `StopIteration(v)` only for a non-NULL `v`.

`map`, `filter`, `zip` and `enumerate` pass an inner RETURN through.

### 3.2 Calling a specific base slot

Generic dispatch can select a subtype's slot. Code that must run one base implementation uses a
helper that takes the exact object slot and the `PyValue` operands: `_PyValue_CallRepr`,
`_PyValue_CallRichCompare`, `_PyValue_CallSetAttrBase` or `_PyValue_CallPowerBase`. It uses that
base's paired value slot when there is one; otherwise it adapts the supplied object slot. It neither
validates arguments again nor redispatches.

## 4. Calls

- **Value vectorcall.** `_Py_vectorcallvaluefunc` is `PyValue (*)(PyThreadState *tstate, PyObject
  *callable, const PyValue *args, size_t nargsf, PyObject *kwnames)` (`pycore_value_slots.h`). The
  callable is a pointer because the caller has tested the tag. The callee borrows each word of the
  window and takes a count (`PyValue_DUP`) for what it keeps. A type with
  `tp_value_vectorcall_offset` stores the function in each instance, as PEP 590 does with
  `tp_vectorcall_offset`; `tp_value.call` is the type-level fallback. Python functions
  (`func_value_vectorcall`, set to `_PyEval_VectorValue`), bound methods, builtin functions and
  method descriptors set the per-instance field. `type` sets `tp_value_vectorcall_offset` to
  `offsetof(PyTypeObject, tp_value_vectorcall)`, so each type object holds its own constructor
  there.
- **Dispatch.** `_PyValue_VectorcallTstate` (`pycore_value_call.h`) raises "not callable" for an
  inline value. If the type has `Py_TPFLAGS_HAVE_VECTORCALL`, it calls the instance's value
  vectorcall, else the object vectorcall through `_PyValue_CallAdapter`. Otherwise it calls
  `tp_value.call`, else `tp_call` through `_PyValue_TpCallAdapter`, inside upstream's recursion
  guard. It never calls a thunk. Wrappers: `_PyValue_Vectorcall`, `_PyValue_Call` (tuple and dict),
  `_PyValue_CallNoArgs`, `_PyValue_CallOneArg`, `_PyValue_VectorcallMethod`.
- **Object vectorcall thunk.** A core callable with a value vectorcall keeps an object vectorcall
  field, because `PyVectorcall_Function` exposes it and Cython calls it. `_PyValue_VectorcallThunk`
  serves every such callable except a Python function, and only the creators in `THUNK_FILES`
  (`check_value_api.py`) name it. A Python function's object vectorcall is `_PyFunction_Vectorcall`
  if and only if its value field is set; `PyFunction_SetVectorcall` keeps the pair and clears the
  value field for any other function.
- **Bound calls.** `PY_VECTORCALL_ARGUMENTS_OFFSET` keeps its meaning: `args[-1]` exists and the
  callee may overwrite it temporarily. `im_self`, `m_self` and the method-wrapper `self` are `PyValue`
  homes; `PyMethod_GetSelfRef` and `PyCFunction_GetSelfRef` replace the borrowed getters.
  `_PyValue_VectorcallPrepend` calls `callable(self, *args)`: with the offset flag, `args[-1]`
  holds `PyValue_DUP(self)` for the call; without it, the words are copied into a scratch array.
- **`METH_VALUE`.** Flag `0x0400` in `pycore_value_call.h`, disjoint from the object conventions.
  `ml_meth` is `PyValue (*)(PyValueBorrow self, const PyValue *args, Py_ssize_t nargs, PyObject
  *kwnames)`; with `METH_METHOD` it also takes a `defining_class`. `METH_VALUE` alone takes
  positional arguments, and the vectorcall rejects keywords with upstream's message.
  `METH_VALUE | METH_KEYWORDS` passes `kwnames` to `ml_meth`. `METH_VALUE | METH_NOARGS` and
  `METH_VALUE | METH_O` are fixed-arity forms; the vectorcall checks keywords and arity first. All
  combine with `METH_CLASS`, `METH_STATIC` and `METH_COEXIST`. `self` is a value because methods of
  `int` and `float` receive inline receivers.
- **Object-form natives.** A builtin without `METH_VALUE`, an extension `tp_call` and an extension
  vectorcall are reached through the call adapter, which builds the object vector in a native scope
  (`_PyBorrow_ValueVector`), boxing inline words.
- **Argument Clinic.** The `value_emission` directive (`Tools/clinic/libclinic/`) makes every function
  of a file `METH_VALUE`. `object` parameters become borrowed values; `int`, `Py_ssize_t`, `double`
  and `bool` converters read the inline word; `__new__` and `__init__` keep their slot signatures and
  share a body with their value vectorcall.

## 5. Compatibility layer and extensions

The object API keeps its names and signatures. A function with a value form is marked
`Py_VALUE_ENTRY` (a compatibility entry) or `Py_VALUE_COMPAT(replacement)` (an entry that
value-native units may not call). In stats builds an entry is never inlined or merged, and the THUNK
macros (`_PyValue_THUNK_EXIT`, `_PyValue_THUNK_EXIT_STATUS`, `_PyValue_THUNK_NEW`) capture its
caller, so a box is attributed to the code that called the entry. `Py_VALUE_COMPAT` marks 154
declarations in `Include/`: the `PyNumber_*` and `PySequence_*` families, most of `PyMapping_*`, the
text, compare, hash, truth, attribute and item functions of `PyObject_*`, the accessors of list,
tuple, dict, set, cell and struct sequence, and the `PyLong_As*` and `PyFloat_AsDouble` extractors.

Extensions keep the object API; no public value API exists. A rebuilt extension pays a box at each
exit and at each slot-adapter call with an inline operand. An opaque-handle API is the way to avoid
that box ([extension API](extension-api.md)).

## 6. Scope

`Objects/`, `Python/` and `Parser/` are value-native. In `Modules/`, 137 `.c` files define
`Py_VALUE_CORE`; the 15 that include `Python.h` and do not are test modules, Windows modules and the
`xx*` examples. Hot fields that hold an exact int or float are `PyValue` homes (`m_self`,
`im_self`).

## 7. Measurement

Stats builds (`Py_STATS`) count boxes in `ObjectStats` (`box[site]`, `box_kind[kind]`,
`box_cached`, `entry_unbox`). A box primitive takes a site class (`BOX_SITE_*` in
`Include/cpython/pystats.h`) and a kind (`BOX_KIND_CORE`, `_THUNK`, `_SLOT_ADAPTER`,
`_CALL_ADAPTER`) through `_PyBox_AT`. `Tools/build/check_r27.py` attributes each box of a stats run
to the code it serves. Its gate fails on boxes in the classes `core`, `core-pending` and
`unresolved` over the suite and the kernels. Tests it cannot count are in
`Tools/build/r27_uncounted.txt`.

## 8. Enforcement

`Include/pyport.h` defines `Py_VALUE_CORE` for every unit built with `PY_CORE_CFLAGS`; a module
defines it before `Python.h`. In such a unit, `Py_VALUE_COMPAT(REPLACEMENT)` is `Py_VALUE_ENTRY` plus
`__attribute__((unavailable("compatibility API; use REPLACEMENT")))`. There is no fallback: a
compiler without `unavailable` (not Clang, and GCC before 12) fails with `#error`. External
extensions never define `Py_VALUE_CORE`. `Objects/value_pairs.c` defines `Py_VALUE_PAIR_TABLE` and
sees no mark.

`make check-value-api` runs `Tools/build/check_value_api.py`. It reads `compile_commands.json`, runs
`clang-query` over every value-native unit and applies text rules over the tree, after self-tests
(units that must trip each rule, and a call to the marked probe `_PyValue_CompatProbe`, which must
fail to compile). Exit status 1 means a self-test or a rule failed. The rules:

- `variadic`: a `PyValue` or `PyValueBorrow`, or a pointer to one, passed to a variadic argument
  (`%R` with a value; a `PyValue *` where `PyArg_ParseTuple` writes a `PyObject *`). The exception is
  a value conversion `%vR`, `%vS`, `%vA`, `%vT` or `%vN` with a literal format, which takes a
  `PyValueBorrow`.
- `slot-call`: a direct call through an object slot field that has a value form, in a family of
  `MARKED_SLOT_FAMILIES`. Reads, comparisons and copies are listed as non-failing `slot-read`
  findings. Units that define `Py_VALUE_ADAPTER` are skipped.
- `raw-bits`, `public-value`, `window-read`, `vectorcall-thunk`: sections 1.3, 1.5 and 4.
- `borrow-field`: a field, global, static or array of type `PyValueBorrow`. `slot-write`: a direct
  write to a paired object slot field outside type construction. `pair-table`: a function body in
  `Objects/value_pairs.c`. `compat-body`, `compat-capture`: box primitives and caller capture in the
  bodies of marked functions. `home-copy` (reported, not failing): a `PyValue` local initialised from
  a home that should be a borrow.

## 9. Known gaps

Counts are `rg` matching lines at the golden tree, in `Objects/`, `Python/` and `Parser/` unless
stated, excluding generated files, `Python-ast.c` and Clinic output.

- **Unmarked object families.** These carry no mark, so core code can still call them:
  `PyObject_Call*`, `PyObject_Vectorcall*`, `PyObject_CallMethod*` and `PyObject_CallFunction*` (270
  lines, counting `_PyObject_Call*` too); `PyObject_IsInstance` and `PyObject_IsSubclass` (18);
  `PyIter_Next` and `PyIter_Send` (23); `PyObject_GetOptionalAttr`, `PyObject_HasAttr*`,
  `PyObject_GetAttrString`, `PyObject_SetAttrString` and `PyObject_DelAttr*` (131);
  `PyMapping_GetOptionalItem` (21). The list, tuple, dict and set accessors are marked, but their
  sizing, slicing and bulk functions (`PyList_Size`, `PyDict_Update`, `PyDict_Keys` and the like)
  are not.
- **Construction.** Only `int` and `float` set `new_`; `object` and Python classes set `init_`.
  Every other builtin constructor goes through `tp_new`, and `type_call_value` always builds an
  argument tuple (and a dict for keywords) before it calls either form.
- **Slot coverage.** 68 of the 126 static type definitions in `Objects/`, `Python/` and `Parser/`
  set a `.tp_value` initializer; the rest rely on the pair table or inheritance. `send` and `new_`
  have no descriptor wrapper (`NONE` in `_Py_VALUE_SLOT_TABLE`). Slots without a value row (section
  2.1) run as object slots: `seq * n` runs `sq_repeat`; truth runs `mp_length` and `sq_length`.
- **Method tables.** 254 lines in `Objects/`, `Python/` and `Parser/`, and 231 in `Modules/` (test
  modules excluded), still use `METH_O`, `METH_NOARGS`, `METH_VARARGS` or `METH_FASTCALL` in
  hand-written method tables. Every core Clinic file but one (a header that a value-emission file
  includes) uses `value_emission`; so do 100 of 121 `Modules/` Clinic files (the rest are test
  modules, Windows modules and `_decimal`'s selective constructor).
- **Direct slot calls.** Value-native units still call some object slots directly where no marked
  family covers the slot. `check_value_api.py` lists them as `slot-read` findings; stored slot
  pointers that are called later need a manual audit.
- **Boxes at core sites.** The `check_r27.py` gate tests "no box inside the core". This page records
  no gate result; run it on a stats build to measure the current debt.
- **Extensions.** No public value or opaque-handle API exists. Extension ports wait for the API to
  settle ([extension API](extension-api.md), [STATUS](../STATUS.md)).
