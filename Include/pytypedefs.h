// Forward declarations of types of the Python C API.
// Declare them at the same place since redefining typedef is a C11 feature.
// Only use a forward declaration if there is an interdependency between two
// header files.

#ifndef Py_PYTYPEDEFS_H
#define Py_PYTYPEDEFS_H
#ifdef __cplusplus
extern "C" {
#endif

typedef struct PyModuleDef PyModuleDef;
typedef struct PyModuleDef_Slot PyModuleDef_Slot;
typedef struct PyMethodDef PyMethodDef;
typedef struct PyGetSetDef PyGetSetDef;
typedef struct PyMemberDef PyMemberDef;
typedef struct PySlot PySlot;

#ifndef Py_LIMITED_API
/* An owner: a home (frame slot or heap field) or an owning C local. */
typedef struct { uintptr_t bits; } PyValue;
/* A borrow of a value that an owner keeps alive: the owner's exact bits. It
   lives only in C locals; reading it never takes a count, and only
   PyValue_DUP() and PyValue_XDUP() make an owner of it
   (pyjit/design/pyvalue.md D4). */
typedef struct { uintptr_t bits; } PyValueBorrow;

/* Single source of truth for canonical PyValue bit regions on the 64-bit GIL
   private ABI; shared by internal runtime headers and public extension-safe
   inline helpers. */
#if defined(SIZEOF_VOID_P) && SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
#  define _PyValue_PTR_LIMIT     ((uintptr_t)1 << 48)
#  define _PyValue_INDEX_BASE    ((uintptr_t)1 << 48)
#  define _PyValue_DOUBLE_OFFSET ((uintptr_t)1 << 49)
#  define _PyValue_INT_SHIFT     13
#  define _PyValue_INT_BASE      (~(uintptr_t)0 << (64 - _PyValue_INT_SHIFT))
#  define _PyValue_TAG_REFCNT    ((uintptr_t)1)
#  define _PyValue_TAG_INVALID   ((uintptr_t)2)
#  define _PyValue_TAG_BITS      ((uintptr_t)3)
#endif
#endif

typedef struct _object PyObject;
typedef struct _longobject PyLongObject;
typedef struct _typeobject PyTypeObject;
typedef struct PyCodeObject PyCodeObject;
typedef struct _frame PyFrameObject;

typedef struct _ts PyThreadState;
typedef struct _is PyInterpreterState;

#ifdef __cplusplus
}
#endif
#endif   // !Py_PYTYPEDEFS_H
