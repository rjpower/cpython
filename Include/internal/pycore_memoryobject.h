#ifndef Py_INTERNAL_MEMORYOBJECT_H
#define Py_INTERNAL_MEMORYOBJECT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

extern PyTypeObject _PyManagedBuffer_Type;

/* PyBuffer_Release() for a deallocator.  Python never runs inside a release
 * (pycore_finalizer_queue.h): when the exporter's release runs Python
 * (__release_buffer__), a managed buffer takes the view over and a queued
 * call releases it.  Without memory for that, the exporter stays exported
 * and the next drain reports a MemoryError. */
PyAPI_FUNC(void) _PyBuffer_ReleaseInDealloc(Py_buffer *view);

PyObject *
_PyMemoryView_FromBufferProc(PyObject *v, int flags,
                             getbufferproc bufferproc);


#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_MEMORYOBJECT_H */
