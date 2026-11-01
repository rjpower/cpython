#ifndef Py_INTERNAL_GC_SPAN_H
#define Py_INTERNAL_GC_SPAN_H
#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

/* Storage ownership does not depend on object publication, the current
   allocator wrapper, or whether further span allocations are admitted. */
typedef struct {
    PyInterpreterState *interp;
    void *raw;
    PyObject *object;
    size_t size;
} _PyGCSpanInfo;

/* Raw extent, client offset, and legacy allocator-class accounting are
   deliberately separate; changing backing does not retune the GC trigger. */
typedef int (*_PyGCSpanVisit)(void *, size_t, size_t, size_t, void *);
#define _PyGC_SPAN_STATS_COUNT 26
#define _PyGC_SPAN_REDZONE 16

/* 0: outside spans; -1: owned padding/free slot; 1: allocated raw extent.
   This is headerless and accepts interior addresses. */
PyAPI_FUNC(int) _PyGC_SpanLookup(uintptr_t, _PyGCSpanInfo *);
PyAPI_FUNC(int) _PyGC_SpanKnownAllocator(void);
extern void *_PyGC_SpanAlloc(size_t, size_t);
extern int _PyGC_SpanFree(void *);
extern size_t _PyGC_SpanRawSize(void *);
extern void _PyGC_SpanQuarantined(void *);
extern int _PyGC_SpanVisit(PyInterpreterState *, _PyGCSpanVisit, void *);
extern void _PyGC_SpanClose(PyInterpreterState *);
PyAPI_FUNC(void) _PyGC_SpanStats(PyInterpreterState *,
                                uint64_t out[_PyGC_SPAN_STATS_COUNT]);
/* One-shot internal debug fault controls, never a storage policy switch. */
PyAPI_FUNC(int) _PyGC_SpanSetFault(PyInterpreterState *, int);
PyAPI_FUNC(void) _PyGC_SpanFailure(PyInterpreterState *, uint64_t out[7]);
extern int _PyGC_SpanFault(PyInterpreterState *, int);
extern void _PyGC_SpanClearMarks(PyInterpreterState *);
PyAPI_FUNC(int) _PyGC_SpanTestStorage(void);
PyAPI_FUNC(int) _PyGC_SpanTestRealloc(void);
/* Cold public-allocator witnesses; encoded keys are not payload roots. */
#define _PyGC_SPAN_TEST_ADDRESS_MASK ((uintptr_t)0x9e3779b97f4a7c15ULL)
extern int _PyGC_SpanTestSameBacking(void *, void *);
PyAPI_FUNC(int) _PyGC_SpanTestPublicFree(void);
PyAPI_FUNC(PyObject *) _PyGC_SpanTestCallWithAllocator(
    PyObject *, int, uintptr_t, size_t *);
PyAPI_FUNC(int) _PyGC_SpanTestCollectWithRoute(void);
PyAPI_FUNC(int) _PyGC_SpanTestPartialFailure(void);
PyAPI_FUNC(int) _PyGC_SpanTestQuarantine(int, uintptr_t *);
PyAPI_FUNC(int) _PyGC_SpanAddressState(uintptr_t);
PyAPI_FUNC(int) _PyGC_SpanTestInvalid(PyObject *, int);

#endif
