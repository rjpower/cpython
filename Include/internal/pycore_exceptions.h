#ifndef Py_INTERNAL_EXCEPTIONS_H
#define Py_INTERNAL_EXCEPTIONS_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif


/* runtime lifecycle */

extern PyStatus _PyExc_InitState(PyInterpreterState *);
extern PyStatus _PyExc_InitGlobalObjects(PyInterpreterState *);
extern int _PyExc_InitTypes(PyInterpreterState *);
extern void _PyExc_AfterForkChild(PyInterpreterState *);
extern void _PyExc_Fini(PyInterpreterState *);


/* other API */

struct _PyInterpreterFrame;

#define _PY_ATTR_ERR_LAZY_MASK     ((uintptr_t)3)
#define _PY_ATTR_ERR_LAZY_INSTANCE ((uintptr_t)1)

#ifndef Py_GIL_DISABLED
#define _PY_LAZY_TB_SLOTS 16

struct _Py_lazy_tb_entry {
    struct _PyInterpreterFrame *frame;
    PyBaseExceptionObject *exc;
};
#endif

struct _Py_exc_state {
    // The dict mapping from errno codes to OSError subclasses
    PyObject *errnomap;
    PyBaseExceptionObject *memerrors_freelist;
    int memerrors_numfree;
#ifdef Py_GIL_DISABLED
    PyMutex memerrors_lock;
#endif
    // The ExceptionGroup type
    PyObject *PyExc_ExceptionGroup;
    // Cached 1-tuples for hot IndexError messages
    PyObject *list_index_error_args;
    PyObject *tuple_index_error_args;
#ifndef Py_GIL_DISABLED
    struct _Py_lazy_tb_entry lazy_tb[_PY_LAZY_TB_SLOTS];
    uint16_t lazy_tb_mask;
    uint8_t lazy_tb_evict_cursor;
#endif
};

extern void _PyExc_ClearExceptionGroupType(PyInterpreterState *);

extern void _PyErr_SetInstance(PyThreadState *tstate, PyObject *value);
extern void _PyErr_SetAttributeErrorInstance(
    PyThreadState *tstate, PyTypeObject *tp, PyObject *obj, PyObject *name);
extern PyObject *_PyErr_NewBaseExceptionWithArgs(
    PyTypeObject *type, PyObject *args_tuple);
extern PyObject *_PyErr_NewKeyErrorBits(uint64_t key_bits);
extern int _PyException_MaterializeLazy(PyObject *exc);
extern int _PyException_MaterializeAllLazyTBs(PyInterpreterState *interp);

#ifndef Py_GIL_DISABLED
extern PyObject *_PyTraceBack_FromFrameAndLasti(
    PyObject *tb_next, PyFrameObject *frame, int lasti);
extern int _PyException_AttachLazyTB(
    PyThreadState *tstate, PyBaseExceptionObject *bexc,
    struct _PyInterpreterFrame *frame);
extern int _PyException_MaterializeLazyTB(PyBaseExceptionObject *bexc);
extern void _PyException_DetachLazyTB(PyBaseExceptionObject *bexc);
#endif


#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_EXCEPTIONS_H */
