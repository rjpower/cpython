#ifndef Py_TESTINTERNALCAPI_PARTS_H
#define Py_TESTINTERNALCAPI_PARTS_H

// Always enable assertions
#undef NDEBUG

#ifndef Py_BUILD_CORE_BUILTIN
#  define Py_BUILD_CORE_MODULE 1
#endif

#include "Python.h"

int _PyTestInternalCapi_Init_Lock(PyObject *module);
int _PyTestInternalCapi_Init_PyTime(PyObject *module);
int _PyTestInternalCapi_Init_Set(PyObject *module);
int _PyTestInternalCapi_Init_Slots(PyObject *module);
int _PyTestInternalCapi_Init_Complex(PyObject *module);
int _PyTestInternalCapi_Init_CriticalSection(PyObject *module);
int _PyTestInternalCapi_Init_Tokenizer(PyObject *module);
int _PyTestInternalCapi_Init_Tuple(PyObject *module);
int _PyTestInternalCapi_Init_List(PyObject *module);
int _PyTestInternalCapi_Init_TypeCache(PyObject *module);
int _PyTestInternalCapi_Init_NativeScope(PyObject *module);
int _PyTestInternalCapi_Init_Dict(PyObject *module);
int _PyTestInternalCapi_Init_BorrowScope(PyObject *module);
int _PyTestInternalCapi_Init_ValueSlots(PyObject *module);
int _PyTestInternalCapi_Init_ValueCall(PyObject *module);
int _PyTestInternalCapi_Init_RopEval(PyObject *module);
int _PyTestInternalCapi_Init_JitMemory(PyObject *module);
int _PyTestInternalCapi_Init_TraceBackend(PyObject *module);
int _PyTestInternalCapi_Init_TraceRecord(PyObject *module);
int _PyTestInternalCapi_Init_TraceCompile(PyObject *module);
/* The traces that trace_install() gave the manager and it has freed */
Py_ssize_t _PyTestInternalCapi_TraceFreed(void);

#endif // Py_TESTINTERNALCAPI_PARTS_H
