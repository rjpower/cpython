/*
 * Canonical _PyValueSlot_Pairs[] table mapping shared CPython object slot
 * functions to their tp_value counterparts for type inheritance in
 * Objects/typeobject.c.
 *
 * Contains only the typed pair table and _PyValueSlot_PairCount with zero
 * function bodies (enforced by Tools/build/check_value_api.py, pair-table).
 * Defines Py_VALUE_PAIR_TABLE so Py_VALUE_COMPAT (Include/pyport.h) leaves
 * declarations unmarked here, allowing this unit to take the address of
 * compatibility-marked functions through their type-checked headers.
 */

#define Py_VALUE_PAIR_TABLE 1

#include "Python.h"
#include "pycore_typeobject.h"    // _Py_slot_tp_getattro()
#include "pycore_value_ops.h"     // _PyObject_GenericGetAttrValue()
#include "pycore_value_call.h"    // _PyValue_InstanceVectorcall()
#include "pycore_value_slots.h"   // _PyValueSlotPair

const _PyValueSlotPair _PyValueSlot_Pairs[] = {
    {_Py_VALUE_SLOT_INDEX_call, (void *)_Py_type_call,
     _Py_VALUE_SLOT_INIT(call, _Py_type_call_value)},
    {_Py_VALUE_SLOT_INDEX_init_, (void *)_Py_object_init,
     _Py_VALUE_SLOT_INIT(init_, _Py_object_init_value)},
    {_Py_VALUE_SLOT_INDEX_init_, (void *)_Py_slot_tp_init,
     _Py_VALUE_SLOT_INIT(init_, _Py_slot_tp_init_value)},
    {_Py_VALUE_SLOT_INDEX_new_, (void *)_Py_slot_tp_new,
     _Py_VALUE_SLOT_INIT(new_, _Py_slot_tp_new_value)},
    {_Py_VALUE_SLOT_INDEX_hash, (void *)PyObject_HashNotImplemented,
     _Py_VALUE_SLOT_INIT(hash, _PyValue_HashNotImplemented)},
    {_Py_VALUE_SLOT_INDEX_hash, (void *)PyObject_GenericHash,
     _Py_VALUE_SLOT_INIT(hash, _PyValue_GenericHash)},
    {_Py_VALUE_SLOT_INDEX_getattro, (void *)PyObject_GenericGetAttr,
     _Py_VALUE_SLOT_INIT(getattro, _PyObject_GenericGetAttrValue)},
    {_Py_VALUE_SLOT_INDEX_setattro, (void *)PyObject_GenericSetAttr,
     _Py_VALUE_SLOT_INIT(setattro, _PyObject_GenericSetAttrValue)},
    /* The getattr hook of a Python class (Objects/typeobject.c) installs
       this pair in place of itself. */
    {_Py_VALUE_SLOT_INDEX_getattro, (void *)_Py_slot_tp_getattro,
     _Py_VALUE_SLOT_INIT(getattro, _Py_slot_tp_getattro_value)},
    {_Py_VALUE_SLOT_INDEX_iternext, (void *)_PyObject_NextNotImplemented,
     _Py_VALUE_SLOT_INIT(iternext, _PyValue_NextNotImplemented)},
    {_Py_VALUE_SLOT_INDEX_call, (void *)PyVectorcall_Call,
     _Py_VALUE_SLOT_INIT(call, _PyValue_InstanceVectorcall)},
};

const size_t _PyValueSlot_PairCount = Py_ARRAY_LENGTH(_PyValueSlot_Pairs);
