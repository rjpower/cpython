# Extension API

Extensions are rebuilt and ported against the runtime's private ABI. The
project does not keep source or binary compatibility with other CPython
builds, and a port may change an extension's source. Extension ports wait
until the API settles; this page states the contract that holds now and the
state of each bundled module.

Related: [value API](value-api.md), [PyValue](pyvalue.md),
[native boundary](native-boundary.md),
[lifetimes](lifetimes-and-language-semantics.md).

## What an extension sees

A rebuilt extension includes `Python.h` and gets the object API, a
compatibility layer of thunks over the value API ([value API](value-api.md)
section 5). An object-form entry point boxes an inline scalar when it must
return or accept a `PyObject *`. A value-native entry point keeps `PyValue`
words and does not box. The ABI is private and carries the fork's identity;
an extension built for another runtime does not load.

- Object arguments to a native call are borrowed for the call. Scalar getters
  return owned boxes; no borrowed box cache exists.
- Borrowed results from container storage live in a borrow scope that the
  runtime opens around each native entry ([native boundary](native-boundary.md)).
- An object-form bridge owns what it boxes until the caller publishes the
  result, then releases it.
- Deallocators keep the entry exception and report their own failures as
  unraisable.

## Opaque handle API

An opaque, HPy-compatible API is the intended public direction. No backend
exists in the tree. The design constraints are:

| Reference | Lifetime |
| --- | --- |
| Borrowed input handle | The caller owns its root through the call; duplicate before keeping it |
| Owned local handle | Closed explicitly or transferred as the result; never stored in a persistent field |
| Field | An owned, traversed payload edge; publish the new owner before releasing the old |
| Global | Registered per interpreter, kept until replaced, cleared or teardown |
| Buffer lease | Exporter plus export record; the pointer ends at release |

A handle is a context-resolved reference, not `PyValue` bits and not a
borrowed scalar `PyObject *`. Inputs are borrowed, results are owned, `Dup`
adds an owner, `Close` releases one. The backend implements Field traversal
and clear, and Global isolation, in the reference-counted runtime. HPy's own
CPython backend casts pointer arrays and cannot hold this runtime's value
storage. HPy upstream is no longer maintained, so adoption needs a maintained
fork with a pinned source.

## Bundled modules

State of the value-native ports at the golden tree:

| Module | State | Gap |
| --- | --- | --- |
| `_struct` | `formatdef.pack` takes a `PyValueBorrow`; native and endian tables share the signature | `unpack` returns objects; 32-bit and opposite-endian hosts are not run |
| `_decimal` | 134 `@value_function` Clinic entries; value rich comparison for Decimal and SignalDict; Context getters and setters are value slots (`_Py_VALUE_GETSET`); Decimal and Context stay heap objects | `dec_new`, `context_new` and `context_init` are object-form slots |
| `_functools` (`lru_cache`) | link nodes own `PyValue` key and result; `partial` uses value access | key building, lookup, eviction and the `OOpO` constructor parser still use `PyObject *` |
| `_ctypes` | `Py_VALUE_CORE`; some value access | `GETFUNC` and `SETFUNC` are object-form (`Modules/_ctypes/ctypes.h`); composite copies, `b_objects` and `py_object` storage are not ported |
| numeric formatting | `_PyLong_FormatAdvancedWriterValue` and `_PyFloat_FormatAdvancedWriterValue` take borrowed values (`Objects/unicode_formatter.c`) | complex and Decimal formatting are object-form |

Rules for these ports:

- Hold owners across callbacks. A borrowed `Context`, argument window or
  destination buffer that a callback can replace needs a reference first.
- Keep the observable order of conversion, callbacks, partial writes and error
  messages. `pack_into` can leave partial writes on failure.
- Read `tp_name` at the point of the error: a heap type's name can change
  during a callback.
- A mutable subclass keeps ordinary type dispatch; a value constructor or
  initializer applies to the exact base only.

## Known gaps

- No opaque handle backend or loader.
- Third-party extensions need a port.
- `PySequence_Fast_ITEMS` and `PySequence_Fast_GET_ITEM` remain defined in
  `Include/cpython/abstract.h` although no C file uses them.
- The table above lists each module's remaining object-form paths.
