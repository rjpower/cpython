#ifndef PYJIT_PORT_COMPAT_H
#define PYJIT_PORT_COMPAT_H

/* Shared C/C++ compatibility helpers for native extension ports building
 * against PyJIT (`Py_VALUE_COMPAT`, `SOABI=boilvalrc3-316-x86_64-linux-gnu`).
 *
 * Include via `-include /ports/compat/pyjit_port_compat.h` or from a recipe's
 * prelude header.  Prefer keeping PyJIT shims centralized here rather than
 * scattering ad-hoc `#ifdef Py_VALUE_COMPAT` blocks across upstream code.
 */

#include <Python.h>

#ifdef Py_VALUE_COMPAT
#  include <cpython/pyvalue_borrow_compat.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Unified owned-reference container accessors that work on both PyJIT
 * (`Py_VALUE_COMPAT`) and stock CPython without relying on borrow scopes. */
static inline PyObject *
pyjit_port_list_get_item_ref(PyObject *list, Py_ssize_t index)
{
#ifdef Py_VALUE_COMPAT
    return PyList_GetItemRef(list, index);
#else
    PyObject *item = PyList_GetItem(list, index);
    Py_XINCREF(item);
    return item;
#endif
}

static inline PyObject *
pyjit_port_tuple_get_item_ref(PyObject *tuple, Py_ssize_t index)
{
#ifdef Py_VALUE_COMPAT
    return PyTuple_GetItemRef(tuple, index);
#else
    PyObject *item = PyTuple_GetItem(tuple, index);
    Py_XINCREF(item);
    return item;
#endif
}

static inline PyObject *
pyjit_port_seq_fast_get_item_ref(PyObject *seq, Py_ssize_t index)
{
#ifdef Py_VALUE_COMPAT
    return PyList_Check(seq) ? PyList_GetItemRef(seq, index)
                             : PyTuple_GetItemRef(seq, index);
#else
    PyObject *item = PySequence_Fast_GET_ITEM(seq, index);
    Py_XINCREF(item);
    return item;
#endif
}

static inline int
pyjit_port_dict_next_ref(PyObject *dict, Py_ssize_t *ppos,
                         PyObject **pkey, PyObject **pvalue)
{
#ifdef Py_VALUE_COMPAT
    return PyDict_NextEntryRef(dict, ppos, pkey, pvalue);
#else
    PyObject *k = NULL, *v = NULL;
    int rc = PyDict_Next(dict, ppos, pkey ? &k : NULL, pvalue ? &v : NULL);
    if (rc == 1) {
        if (pkey) {
            Py_XINCREF(k);
            *pkey = k;
        }
        if (pvalue) {
            Py_XINCREF(v);
            *pvalue = v;
        }
    }
    return rc;
#endif
}

static inline PyObject *
pyjit_port_sys_get_object_ref(const char *name)
{
#if defined(Py_VALUE_COMPAT) || PY_VERSION_HEX >= 0x030D0000
    PyObject *val = NULL;
    int rc = PySys_GetOptionalAttrString(name, &val);
    if (rc < 0) {
        PyErr_Clear();
        return NULL;
    }
    return val;
#else
    PyObject *val = PySys_GetObject(name);
    Py_XINCREF(val);
    return val;
#endif
}

static inline PyObject *
pyjit_port_weakref_get_borrowed(PyObject *ref)
{
#if PY_VERSION_HEX >= 0x030D0000
    PyObject *obj = NULL;
    int rc = PyWeakref_GetRef(ref, &obj);
    if (rc <= 0 || obj == NULL) {
        if (rc < 0) {
            PyErr_Clear();
        }
        return Py_None;
    }
#ifdef Py_VALUE_COMPAT
    return _PyBorrow_Keep(obj);
#else
    Py_DECREF(obj);
    return obj;
#endif
#else
    return PyWeakref_GET_OBJECT(ref);
#endif
}

#ifdef __cplusplus
}
#endif

#endif /* PYJIT_PORT_COMPAT_H */
