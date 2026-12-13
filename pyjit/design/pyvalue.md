# PyValue: representation and ownership

`PyValue` is the canonical eight-byte word in interpreter frames, core
containers, cells, instance fields and value-native C APIs. This page defines
the representation and its ownership rules. [Status](../STATUS.md) owns
measurements.

Related: [value API](value-api.md) (the C interface over this word),
[call and frame lifetimes](call-and-frame-lifetimes.md),
[native boundary](native-boundary.md), [extension API](extension-api.md),
[register IR](register-ir.md), [lifetimes](lifetimes-and-language-semantics.md).
Source paths are in the golden runtime tree.

## Types and supported profile

`Include/pytypedefs.h` defines two distinct one-word structs:

```c
typedef struct { uintptr_t bits; } PyValue;
typedef struct { uintptr_t bits; } PyValueBorrow;
```

`PyValue` is an owner: a home or an owning C local. `PyValueBorrow` is a
C-local view of that owner's exact bits and owns no reference. The distinct C
types stop implicit conversion from borrow to owner; they do not prove the
lifetime of derived `PyObject *` pointers.

Cache metadata that outlives a call uses `_PyValueGuarded` (`pycore_value.h`),
which owns no reference. A reader validates the cache version and live-owner
proof, calls `_PyValueGuarded_Load` for a transient `PyValueBorrow`, and
duplicates it into an owner before any callback can retire the protecting owner.
The type cache and attribute feedback share it.

`Include/internal/pycore_pyvalue.h` requires the 64-bit GIL private runtime
(qualified on Linux x86-64 with GCC or Clang). Object pointers must fit below
2^48 (enforced by `_PyValue_InPointerSpace` in allocator checks and constructor
assertions). The header rejects 32-bit and free-threaded builds. There is one
encoding and no boxed mode. Only the representation readers listed in
[value API](value-api.md) may interpret these bits.

## Encoding

| Constant | Value | Defined in |
|---|---|---|
| `Py_TAG_REFCNT` | `1` (bit 0: immortal object; owns no count) | `pycore_value.h` |
| `Py_TAG_INVALID` | `2` (bit 1: debug `PyValue_Wrap`) | `pycore_value.h` |
| `Py_TAG_BITS` | `3` | `pycore_value.h` |
| `Py_PTR_LIMIT` | `1 << 48` | `pycore_pyvalue.h` |
| `Py_INDEX_BASE` | `1 << 48` | `pycore_pyvalue.h` |
| `Py_DOUBLE_OFFSET` | `1 << 49` | `pycore_pyvalue.h` |
| `Py_INT_BASE` | `~0 << 51` (`0xFFF8 << 48`) | `pycore_pyvalue.h` |
| `Py_INT_SHIFT` | `13` (64 - 51) | `pycore_pyvalue.h` |
| `Py_INT_MIN`, `Py_INT_MAX` | `-(1 << 50)`, `(1 << 50) - 1` | `pycore_pyvalue.h` |
| `Py_OWNED_MASK` | `(0xFFFF << 48) \| Py_TAG_BITS` | `pycore_value.h` |
| `PyValue_NULL_BITS` | `0` | `pycore_value.h` |

`pycore_pyvalue.h` is `Include/internal/pycore_pyvalue.h` (there is no public
pyvalue header under `Include/`). The C type, not these bits, distinguishes an
owner from a borrow.

| Top 16 bits | Low 48 bits | Region | Meaning |
|---|---|---|---|
| `0x0000` | `0` | sentinel | `PyValue_NULL`: absent, empty slot, end of iteration. Zero-filled memory is a valid empty slot |
| `0x0000` | address, bits 1..0 = `00` | pointer | Counted object representation; an owner holds the count and a borrow views it |
| `0x0000` | address, bits 1..0 = `01` | pointer | Immortal object; no count owned. A borrow carries its owner's exact bits |
| `0x0000` | address, bits 1..0 = `10` | pointer | Debug builds only: `PyValue_Wrap()` of a non-object pointer |
| `0x0000` | `0x1`, `0x2`, `0x3` | none | Never produced: tag bits without an address |
| `0x0001` | int48, two's complement | index | Interpreter-internal index, -1 to 2^47-1 |
| `0x0002` to `0x7FF2` | | inline float | IEEE bits + 2^49: +0.0 (`0x0002_0000_0000_0000`) to +inf (`0x7FF2_0000_0000_0000`) |
| `0x7FF2_..._0001` to `0x8001` | | unused | Images of positive NaNs |
| `0x8002` to `0xFFF2` | | inline float | -0.0 (`0x8002_0000_0000_0000`) to -inf (`0xFFF2_0000_0000_0000`) |
| `0xFFF2_..._0001` to `0xFFF7` | | unused | Images of negative NaNs |
| `0xFFF8` to `0xFFFF` | | inline int | int51: `Py_INT_BASE \| (v & (2^51 - 1))`, -2^50 <= v < 2^50. Every word in the region is an int |

Negative NaN images, after `+2^49`, wrap modulo 2^64 through the int, pointer
and index regions, so no NaN is ever inline.

```mermaid
flowchart TD
    B[64-bit word] --> P{"bits < 2^48 ?"}
    P -- yes --> S{"bits == 0 ?"}
    S -- yes --> NULL[PyValue_NULL]
    S -- no --> W{"bit 1 set ?"}
    W -- yes --> WR[debug Wrap: not an object]
    W -- no --> O{"bit 0 set ?"}
    O -- no --> OWN[counted object pointer]
    O -- yes --> NC[immortal object: no count]
    P -- no --> I{"bits < 2^49 ?"}
    I -- yes --> IDX[internal index]
    I -- no --> N{"bits >= 0xFFF8 << 48 ?"}
    N -- yes --> INT[inline int51]
    N -- no --> FL["inline float: bits - 2^49"]
```

## Predicates and constructors

| Operation | Definition | Where |
|---|---|---|
| `PyValue_IsPointerSpace` | `bits < Py_PTR_LIMIT` | `pycore_value.h` |
| `PyValue_IsNull` | `bits == PyValue_NULL_BITS` | `pycore_value.h` |
| `PyValue_IsObject` | `bits > 2 && bits < 2^48 && (bits & 2) == 0` | `pycore_pyvalue.h` |
| `PyValue_IsTaggedIndex` | `bits - Py_INDEX_BASE < Py_DOUBLE_OFFSET - Py_INDEX_BASE` | `pycore_value.h` |
| `PyValue_IsInline` | `bits >= 2^49` | `pycore_value.h` |
| `PyValue_IsInlineInt` | `bits >= Py_INT_BASE` | `pycore_value.h` |
| `PyValue_IsInlineFloat` | `bits - 2^49 < Py_INT_BASE - 2^49` | `pycore_value.h` |
| `PyValue_BothInlineInt(a, b)` | `(a & b) >= Py_INT_BASE` | `pycore_value.h` |
| `PyValue_IsInlineAt(p)` | Top 16 bits from memory (`cmpw $imm, 6(p)`) | `pycore_value.h:_PyValue_TopBitsAt` |
| `PyValue_IsLanguageValue` | Object, `bits >= Py_INT_BASE`, or non-NaN decoded double | `pycore_pyvalue.h` |
| `PyValue_RefcountOnObject` | `!IsNull && (bits & Py_OWNED_MASK) == 0`; `_PyValue_OwnsCountNotNull` drops NULL test | `pycore_value.h` |
| `PyValue_IsNone/IsTrue/IsFalse` | Exact compare with `&singleton \| 1` | `pycore_value.h` |
| `PyValue_TYPE` | Inline int → `&PyLong_Type`, inline float → `&PyFloat_Type`, else `Py_TYPE` | `pycore_value.h` |
| `PyValue_InlineInt64` | `(int64_t)(bits << Py_INT_SHIFT) >> Py_INT_SHIFT` | `pycore_value.h` |
| `_PyValue_IntScaled` / `_PyValue_FromIntScaled` | `(int64_t)(bits << 13)` (value * 2^13) and inverse; scaled add/sub/mul-by-unscaled overflows int64 iff result leaves int51 | `pycore_value.h` |
| `PyValue_FloatOperandsCheck` / `FloatOperandValues` | Two inline floats, or inline float + inline int; boxes and NaNs exit | `pycore_value.h` |

Constructors: `PyValue_FromInlineInt(int64_t)` (asserts range, infallible),
`PyValue_FromInt64` (inline if `_PyValue_IntFitsInline`, else allocates a
`PyLong`), `PyValue_FromDoubleNotNaN`, and `PyValue_FromDouble`. For a computed
NaN, `PyValue_FromDouble` returns the static immortal `_PyFloat_NaN[signbit(value) != 0]` (`Objects/floatobject.c`, tagged with `Py_TAG_REFCNT`), so turning a
computed `double` into a `PyValue` never allocates or fails (including on trace
exits). Stored NaNs read back from marshal, pickle, `array`, or `memoryview`
use `PyValue_FromStoredDouble`, which boxes NaNs through `_PyValue_BoxDouble`
to preserve payload bits and distinct object identity. `PyValue_TagIndex`,
`PyValue_UntagIndex`, and `PyValue_IncrementTaggedIndexNoOverflow` handle
internal indices.

## Canonical homes

A home holds the single canonical representation of its language value. Locals
and heap fields hold owners, never borrows; internal scratch may additionally
hold NULL or a tagged index where an operation permits it.

| Python value | Canonical form |
|---|---|
| Exact `int` with -2^50 <= v < 2^50 | Inline int51 |
| Exact `int` outside int51 | `PyLongObject` pointer |
| `int` subclass, `bool` | Boxed (`True`/`False` are immortal singletons with bit 0 set: `PyValue_True`, `PyValue_False`) |
| Exact `float`, not NaN (includes -0.0, ±inf, subnormals) | Inline float |
| Computed NaN | Immortal `_PyFloat_NaN[signbit(v) != 0]` pointer (bit 0 set) |
| Stored/explicit NaN (`float('nan')`, marshal, etc.) | Boxed `PyFloatObject`; keeps payload bits and object identity |
| `float` subclass | Boxed |
| `None` | Immortal singleton pointer with bit 0 set (`PyValue_None`) |
| Every other object | Pointer |
| NULL, index | Never a language value |

`PyValue_FromObjectSteal` consumes a `PyObject *` and canonicalizes exact
inline-capable numbers, freeing their boxes immediately under the release
contract (freeing an exact `int`/`float` box runs no Python and leaves the
current exception unchanged; allocator hooks and reftracers must honor this).
`PyValue_FromObjectBorrow` returns a canonical `PyValueBorrow` without taking a
count; `PyValue_PrepareOwned` also accepts NULL. Generic publication uses
`_PyValue_Publish` / `_PyValue_Canonicalize`; generated stores skip conversion
only with a live canonical-representation fact. `_PyValue_CheckHome` enforces
canonical homes in debug/assert builds.

Representation, ownership, non-NULL and home readability are independent facts:
a fact surviving a branch join may permit publication, but never makes a private
native result canonical or authorizes a stale home read.

## Ownership and publication

| Operation | Contract |
| --- | --- |
| `PyValue_Borrow(v)` | Return `PyValueBorrow` with identical bits; no tag or count change |
| `PyValue_FromObjectBorrow(obj)` | Canonical typed view (including NULL); source object owner must stay alive |
| `PyValue_DUP` / `PyValue_XDUP` | Make an owner from either typed form; increments mortal object count (`XDUP` accepts NULL) |
| `PyValue_CLOSE` / `PyValue_XCLOSE` | Consume an owner and decrement only a count-owning object (`XCLOSE` accepts NULL); rejects borrows |
| `PyValue_FromObjectSteal` / `PyValue_PrepareOwned` | Consume an owned `PyObject *` and canonicalize exact numbers (`PrepareOwned` accepts NULL) |
| `PyValue_AsKnownObjectBorrow` | Read an existing `PyObject *` without boxing (accepts NULL); an inline value calls `_PyValue_FatalNotObject` in every build |
| `PyValue_AsKnownObjectSteal` | Transfer an object owner, acquiring a reference for an immortal if needed |
| `PyValue_AsObject` | Produce an owned `PyObject *`, boxing inline scalars; may fail |
| `PyValue_CLEAR` / `PyValue_XSETREF` | Detach or replace the home before closing the displaced owner |

Bit 0 (`Py_TAG_REFCNT`) means immortal, not mortal borrow; borrowing changes no
bits. A copied C word is not a second owner (`TAKE` moves, `DUP` acquires).

Store and callback order: (1) prepare the new owner and do fallible work before
mutation; (2) capture displaced owners and install output homes without
callbacks; (3) publish complete frame and continuation state; (4) close detached
owners while preserving any active error; (5) revalidate callback-sensitive
state without overwriting a newer redirect.

**Dictionary readers.** Internal dict value readers pin the dict and query
across callback-capable lookups and acquire the found value before dropping the
pins. A cached exact-string hash avoids hashing callbacks, but only a
Unicode-only table under the GIL avoids key `__eq__` callbacks.

## Storage and collection

| Home | Representation |
| --- | --- |
| Frame | `slots[]` (locals, cells, free vars, constants, discard, temporaries) hold `PyValue`s. `f_executable` and `f_funcobj` are typed object pointers; `f_globals`/`f_builtins` are read via `f_funcobj` and `f_locals` lives on `PyFrameObject` |
| Tuple, list, struct sequence | Element arrays hold `PyValue`s |
| Dict | Generic keys and values hold `PyValue`s; split/inline-instance values hold `PyValue`s; specialized unicode keys stay `PyObject *` |
| Set/frozenset | Keys hold `PyValue`s; empty entries use `PyValue_NULL` |
| Cell and managed slots | `ob_ref` and value-aware member fields hold `PyValue`s |
| Caches | Non-owning `_PyValueGuarded` metadata protected by version and live-owner proofs |

`_Py_VISIT_VALUE` visits only object values, skipping inline numbers, indices
and NULL. `_PyGC_VisitValue` excludes immortal/no-count words during cyclic
subtraction (`_PyGC_VisitDecref`). Clearing writes `PyValue_NULL` before closing
the displaced owner. Container allocators and frame pushes explicitly initialize
newly exposed storage before use.

## Identity, comparison and hashing

Inline int51s and exact non-NaN floats have value identity equal to their
encoding (`_PyValue_IntBits` / `_PyValue_DoubleBits`), whether inline or
temporarily boxed; other objects keep pointer identity. `PyValue_Is`,
`_PyObject_IsSame`, and `id()` (`builtin_id_impl` via `PyValue_FromUInt64`) use
this identity so `x is y` iff `id(x) == id(y)` across boxing boundaries. `+0.0`
and `-0.0` differ in bits (`0.0 is -0.0` is `False`). Computed NaNs of each sign
share immortal `_PyFloat_NaN[signbit]`; stored NaNs keep object identity. Equal
int/float values hash alike; int51 fits exactly in an IEEE `double` significand.
Internal indices are never Python ints and must stay inside their physical-slot
contracts.

## Native boundaries and reader limits

Value-native methods and slots take `PyValueBorrow`/`PyValue` without boxing;
rebuilt object-form entries bridge through fallible owning conversions or borrow
scopes ([native boundary](native-boundary.md), [extension API](extension-api.md)).
Call-scratch windows (`_PyValue_Window*`) are the sole non-home arrays of
borrowed words and are not GC-traversed.

Inline scalars have no heap object for GC referent lists or raw-address
introspection (`id()` is not a pointer for them), and `marshal` may omit
back-references for repeated inline scalars. `pycore_debug_offsets.h` exports
the value encoding and frame layout with cookie/schema checks for in-tree remote
readers; external readers must port to it.
