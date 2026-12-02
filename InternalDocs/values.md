# Values and ownership (PyValue)

A `PyValue` is one 64-bit word that holds a language value: a frame slot,
a container item, a cell, an attribute, a dict key or value. The runtime
requires a 64-bit build with the GIL. `Include/internal/pycore_value.h`
documents the layout and the API; this page summarizes both.

## Encoding

| Word | Meaning |
|---|---|
| 0 | NULL, an empty slot |
| pointer, bit 0 clear | owner of one reference to a mortal object |
| pointer, bit 0 set | an immortal object; no count |
| `Py_INDEX_BASE` + n | an index: a virtual iterator's position or a saved `lasti` |
| `Py_DOUBLE_OFFSET` + the bits of a double | an inline float |
| top 13 bits set | an inline int of 51 bits (`Py_INT_MIN` to `Py_INT_MAX`) |

Pointers are below 2**48 (`Py_PTR_LIMIT`). Exact ints in the int51 range
and exact floats other than NaN are held inline in every home. Bool, None,
subclasses of int and float, wider ints and NaNs are objects. A computed
NaN is one of two immortal floats, chosen by its sign. Indices and inline
values own nothing, so `PyValue_DUP` and `PyValue_CLOSE` leave them alone.
An index never reaches Python code and never becomes a `PyObject *`.

Each value has one encoding. `_PyValue_IsHome()` states the form a home
may hold; debug builds assert it at every store (`_PyValue_CheckHome()`).

## Identity

An inline value is its own identity. A box of the same value, which only C
code holds, has the same identity. `is` and `id()` compare identities, so
the program cannot tell a box from an inline value. `0.0 is -0.0` is false
because their bits differ. `Py_Is()` stays pointer equality, and C code that
tests identity for Python uses `_PyObject_IsSame()`.

Freeing the box of an int or float never runs Python and never changes the
current exception. Allocator hooks and reference tracers never run Python.

## Ownership

- `PyValue` is an owner. `PyValueBorrow` has the same bits and owns
  nothing; it lives in C locals and parameters.
- `PyValue_DUP` (`PyValue_XDUP` if the value may be NULL) makes an owner of
  a borrow. `PyValue_CLOSE` (`PyValue_XCLOSE`) consumes an owner.
- A raw bit copy does not make an owner.
- `PyValue_FromObjectBorrow` reads an object's canonical form without
  allocating. The object's owner must stay live while the borrow is used.
- `PyValue_FromObjectSteal` consumes an object reference and returns the
  canonical value. An exact int or float that fits inline is freed at once.
  `PyValue_PrepareOwned` does the same and accepts NULL.
- `PyValue_AsObject` returns a new reference and may fail. It boxes an
  inline value and caches nothing.

## Boxes in handlers

A handler that passes an inline input to C code taking objects boxes it
into a `_PyValueTemps` record and closes the record before it decodes the
next word. Closing a box runs no Python, so the handler needs no exception
save and restore around it. Variable-size call windows own every input
before the first conversion. Builds with `Py_STATS` count boxes by site and
kind.
