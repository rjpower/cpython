#ifndef Py_TESTINTERNALCAPI_PARTS_H
#define Py_TESTINTERNALCAPI_PARTS_H

// Always enable assertions
/* The runtime's honesty scopes (pycore_honesty.h) exist when it is built with
   assertions, whatever NDEBUG the test module sets for its own asserts */
#ifdef NDEBUG
#  define Py_NO_HONESTY_SCOPES 1
#endif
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
int _PyTestInternalCapi_Init_TraceOpt(PyObject *module);
int _PyTestInternalCapi_Init_TraceCompile(PyObject *module);

/* The trace builder of the backend's hooks (trace_backend.c), which the
   optimizer's hooks share: a _PyTraceIR from lists of dicts */
struct _PyTraceIR;
struct _PyTraceOptStats;
struct _PyTraceZone;
PyObject *_PyTestCapi_TraceOptStats(const struct _PyTraceOptStats *s);
struct _PyTraceIR *_PyTestCapi_TraceBuild(struct _PyTraceZone *zone, PyObject *instructions,
                                          PyObject *snapshots, int kernel);
extern const char *const _PyTestCapi_TraceReps[];
extern const char *const _PyTestCapi_TraceOwns[];
extern const char *const _PyTestCapi_TraceSnaps[];
extern const char *const _PyTestCapi_TraceRestores[];

/* The traces that trace_install() gave the manager and it has freed */
Py_ssize_t _PyTestInternalCapi_TraceFreed(void);

#endif // Py_TESTINTERNALCAPI_PARTS_H
