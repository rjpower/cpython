#ifndef Py_INTERNAL_CELL_H
#define Py_INTERNAL_CELL_H

#include "pycore_critical_section.h" // Py_BEGIN_CRITICAL_SECTION()
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_STORE_UINTPTR_RELEASE()
#include "pycore_value.h"
#include "pycore_value_ops.h"     // _Py_TryIncrefCompareValue()

#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

static inline PyValueBorrow
PyCell_GET_VALUE(PyObject *op)
{
    assert(PyCell_Check(op));
    return PyValue_Borrow(_Py_CAST(PyCellObject *, op)->ob_ref);
}
#define PyCell_GET_VALUE(op) PyCell_GET_VALUE(_PyObject_CAST(op))

/* Move/promote value without releasing anything. Detach the moved source
   before closing the returned previous owner.  As upstream's
   PyCell_SwapTakeRef: under the cell's critical section, with a release
   store for the readers that take no lock (_PyCell_GetValue()). */
static inline PyValue
_PyCell_SwapValue(PyCellObject *cell, PyValue value)
{
    assert(PyValue_IsLanguageValue(value) || PyValue_IsNull(value));
    PyValue previous;
    Py_BEGIN_CRITICAL_SECTION(cell);
    previous = cell->ob_ref;  // a move: replaced below
    FT_ATOMIC_STORE_UINTPTR_RELEASE(cell->ob_ref.bits, value.bits);
    Py_END_CRITICAL_SECTION();
    _PyValue_CheckHome(value);
    return previous;
}

/* Consumes value; its source must already be detached from any live home. */
static inline void
_PyCell_SetValue(PyCellObject *cell, PyValue value)
{
    PyValue previous = _PyCell_SwapValue(cell, value);
    PyValue_XCLOSE(previous);
}

/* The value forms of PyCell_New() and PyCell_Set(): they borrow their input
   (PyValue_NULL for an empty cell) and take a count of their own. Each has a
   reader macro, so the core passes owners and borrows alike. */
PyAPI_FUNC(PyObject *) PyCell_NewValue(PyValueBorrow);
#define PyCell_NewValue(V) (PyCell_NewValue)(PyValue_Borrow(V))
PyAPI_FUNC(int) PyCell_SetValue(PyObject *, PyValueBorrow);
#define PyCell_SetValue(OP, V) (PyCell_SetValue)(OP, PyValue_Borrow(V))

/* An independent owner, or NULL for an empty cell without an exception.
   As upstream's _PyCell_GetStackRef: a load and a count that another
   thread's store did not race, else the read under the cell's critical
   section (PyCell_GetRef). */
static inline PyValue
_PyCell_GetValue(PyCellObject *cell)
{
#ifdef Py_GIL_DISABLED
    PyValueBorrow value = {_Py_atomic_load_uintptr(&cell->ob_ref.bits)};
    if (PyValue_IsNull(value)) {
        return PyValue_NULL;
    }
    PyValue ref;
    if (_Py_TryIncrefCompareValue(&cell->ob_ref, value, &ref)) {
        return ref;
    }
    Py_BEGIN_CRITICAL_SECTION(cell);
    ref = PyValue_XDUP(cell->ob_ref);
    Py_END_CRITICAL_SECTION();
    return ref;
#else
    _PyValue_RecheckHome(cell->ob_ref);
    return PyValue_XDUP(cell->ob_ref);
#endif
}

#ifdef __cplusplus
}
#endif
#endif   /* !Py_INTERNAL_CELL_H */
