#ifndef Py_CPYTHON_DESCROBJECT_H
#  error "this header file must not be included directly"
#endif

typedef PyObject *(*wrapperfunc)(PyObject *self, PyObject *args,
                                 void *wrapped);

typedef PyObject *(*wrapperfunc_kwds)(PyObject *self, PyObject *args,
                                      void *wrapped, PyObject *kwds);

struct wrapperbase {
    const char *name;
    int offset;
    void *function;
    wrapperfunc wrapper;
    const char *doc;
    int flags;
    PyObject *name_strobj;
};

/* Flags for above struct */
#define PyWrapperFlag_KEYWORDS 1 /* wrapper function takes keyword args */

/* Various kinds of descriptor objects */

typedef struct {
    PyObject_HEAD
    PyTypeObject *d_type;
    PyObject *d_name;
    PyObject *d_qualname;
} PyDescrObject;

#define PyDescr_COMMON PyDescrObject d_common

#define PyDescr_TYPE(x) (((PyDescrObject *)(x))->d_type)
#define PyDescr_NAME(x) (((PyDescrObject *)(x))->d_name)

typedef struct {
    PyDescr_COMMON;
    /* Note: d_method may point to an internal METH_VALUE PyMethodDef whose
       ml_meth uses the PyValue ABI. External callers MUST inspect flags via
       PyMethodDescr_GetFlags() rather than reading d_method->ml_flags
       directly. */
    PyMethodDef *d_method;
    vectorcallfunc vectorcall;
    /* The value vectorcall of a METH_VALUE method (opaque storage), else
       NULL. */
    _Py_valuefunc d_value_vectorcall;
} PyMethodDescrObject;

typedef struct {
    PyDescr_COMMON;
    PyMemberDef *d_member;
} PyMemberDescrObject;

typedef struct {
    PyDescr_COMMON;
    PyGetSetDef *d_getset;
    /* The const _PyValueGetSet * record of d_getset, or NULL. Internal to
       the VM; set once by PyDescr_NewGetSet. */
    void *d_value;
} PyGetSetDescrObject;

typedef struct {
    PyDescr_COMMON;
    struct wrapperbase *d_base;
    void *d_wrapped; /* This can be any function pointer */
    /* The value-slot function paired with d_wrapped, or NULL. Internal to
       the VM; set only for the slot wrappers that PyType_Ready adds. */
    void *d_wrapped_value;
} PyWrapperDescrObject;

PyAPI_FUNC(PyObject *) PyDescr_NewWrapper(PyTypeObject *,
                                                struct wrapperbase *, void *);
PyAPI_FUNC(int) PyDescr_IsData(PyObject *);

/* Return public-safe ml_flags for a PyMethodDescr_Type or
   PyClassMethodDescr_Type descriptor.  When internal METH_VALUE is set,
   all calling-convention bits are masked out (matching PyCFunction_GetFlags)
   so external callers fall back to vectorcall / PyObject_Call rather than
   invoking a PyValue-ABI ml_meth directly. */
PyAPI_FUNC(int) PyMethodDescr_GetFlags(PyObject *);
