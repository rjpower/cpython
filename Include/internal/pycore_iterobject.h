#ifndef Py_INTERNAL_ITEROBJECT_H
#define Py_INTERNAL_ITEROBJECT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

// Like PyCallIter_New(), but the iteration also stops when *callable* raises
// an exception matching *stop_exc* (an exception class or a tuple of exception
// classes).  *sentinel* can be NULL; NULL *stop_exc* means StopIteration.
extern PyObject *_PyCallIter_NewEx(PyObject *callable, PyObject *sentinel,
                                   PyObject *stop_exc);

// Populate a freshly-created 2-arg zip object's recycled result tuple so
// materialized virtual zip iterators retain the current yielded pair until
// the next zip_next() or zip_dealloc().
extern PyObject *_PyZip_RestoreResult(PyObject *zip_obj,
                                      PyValueBorrow v0, PyValueBorrow v1);

// Install an existing 2-tuple directly as a freshly-created 2-arg zip
// object's recycled result tuple, preserving refcount/identity parity when
// materializing a non-unpacked virtual adjacent-zip iterator.
extern void _PyZip_SetResult(PyObject *zip_obj, PyObject *result);

#ifdef __cplusplus
}
#endif
#endif   /* !Py_INTERNAL_ITEROBJECT_H */
